#include "providers/twitch/ActivityChannel.hpp"

#include "Application.hpp"
#include "common/WindowDescriptors.hpp"
#include "controllers/ignores/HiddenUserController.hpp"
#include "messages/Message.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "providers/youtube/YouTubeChannel.hpp"
#include "singletons/Settings.hpp"
#include "singletons/WindowManager.hpp"
#include "util/QMagicEnum.hpp"
#include "widgets/Notebook.hpp"
#include "widgets/splits/Split.hpp"
#include "widgets/Window.hpp"

#include <QCoreApplication>
#include <QJsonArray>
#include <QRegularExpression>
#include <QTimer>

#include <algorithm>
#include <utility>

namespace chatterino::activityfeed {
namespace {

QList<std::weak_ptr<Feed>> feeds;

const std::array<QString, 4> minimumKeys{"bits", "kicks", "superChat",
                                         "tikTokGifts"};

void forEachOpenChannel(const auto &visit)
{
    for (auto *window : getApp()->getWindows()->windows())
    {
        window->getNotebook().forEachSplit([&](Split *split) {
            auto channel = split->getChannel();
            if (const auto *multi = dynamic_cast<MultiChannel *>(channel.get()))
            {
                for (const auto &child : multi->channels())
                {
                    visit(child.channel);
                }
            }
            else
            {
                visit(channel);
            }
        });
    }
}

}  // namespace

QList<std::shared_ptr<Feed>> Feed::liveFeeds()
{
    QList<std::shared_ptr<Feed>> result;
    for (const auto &weak : feeds)
    {
        if (auto feed = weak.lock())
        {
            result.append(std::move(feed));
        }
    }
    return result;
}

bool OpenChatFilter::empty() const
{
    return this->excludedPlatforms.isEmpty() && this->names.isEmpty();
}

bool Config::accepts(EventType type, MessagePlatform platform,
                     const QString &login, const QString &userID,
                     double amount) const
{
    if (std::ranges::any_of(this->hiddenAccounts, [&](const auto &user) {
            return user.matchesIdentity(hiddenUserPlatform(platform), userID,
                                        login);
        }))
    {
        return false;
    }
    return !this->disabled.contains(type) &&
           !this->hiddenUsers.contains(login, Qt::CaseInsensitive) &&
           (type != EventType::Paid || amount < 0 ||
            amount >= this->minimum.at(static_cast<size_t>(platform)));
}

QJsonObject Config::toJson() const
{
    QJsonArray channels;
    for (const auto &source : this->channels)
    {
        channels.append(source.descriptor().toJson());
    }
    QJsonArray disabled;
    for (auto type : magic_enum::enum_values<EventType>())
    {
        if (this->disabled.contains(type))
        {
            disabled.append(qmagicenum::enumNameString(type));
        }
    }
    QJsonObject amounts;
    for (size_t i = 0; i < this->minimum.size(); ++i)
    {
        amounts.insert(minimumKeys[i], this->minimum[i]);
    }
    QJsonObject result{
        {"allOpen", this->allOpen},
        {"channels", channels},
        {"disabled", disabled},
        {"minimum", amounts},
        {"hiddenUsers", QJsonArray::fromStringList(this->hiddenUsers)}};
    if (!this->hiddenAccounts.empty())
    {
        QJsonArray accounts;
        for (const auto &user : this->hiddenAccounts)
        {
            accounts.append(QJsonObject{
                {"platform", hiddenUserPlatformName(user.platform())},
                {"id", user.userID()},
                {"login", user.login()}});
        }
        result.insert("hiddenAccounts", accounts);
    }
    if (this->allOpen && !this->openChatFilter.empty())
    {
        result.insert("openChatFilter",
                      QJsonObject{{"excludedPlatforms",
                                   QJsonArray::fromStringList(
                                       this->openChatFilter.excludedPlatforms)},
                                  {"names", QJsonArray::fromStringList(
                                                this->openChatFilter.names)}});
    }
    return result;
}

Config Config::fromJson(const QJsonObject &obj)
{
    Config result;
    result.allOpen = obj.value("allOpen").toBool(true);
    if (result.allOpen)
    {
        const auto filter = obj.value("openChatFilter").toObject();
        result.openChatFilter.excludedPlatforms =
            filter.value("excludedPlatforms").toVariant().toStringList();
        result.openChatFilter.names =
            filter.value("names").toVariant().toStringList();
    }
    for (const auto &item : obj.value("channels").toArray())
    {
        auto spec = MultiChannel::Spec::fromDescriptor(
            ChildChannelDescriptor::fromJson(item.toObject()));
        if (spec && !spec->name.trimmed().isEmpty())
        {
            result.channels.append(*spec);
        }
    }
    if (obj.value("disabled").isArray())
    {
        result.disabled.clear();
        for (const auto &item : obj.value("disabled").toArray())
        {
            if (auto type = qmagicenum::enumCast<EventType>(item.toString()))
            {
                result.disabled.insert(*type);
            }
        }
    }
    auto amounts = obj.value("minimum").toObject();
    for (size_t i = 0; i < result.minimum.size(); ++i)
    {
        result.minimum[i] =
            std::clamp(amounts.value(minimumKeys[i]).toInt(), 0, 1000000);
    }
    for (const auto &item : obj.value("hiddenUsers").toArray())
    {
        if (auto login = item.toString().trimmed(); !login.isEmpty())
        {
            result.hiddenUsers.append(login);
        }
    }
    for (const auto &item : obj.value("hiddenAccounts").toArray())
    {
        const auto user = item.toObject();
        const auto platform = qmagicenum::enumCast<HiddenUserPlatform>(
            user.value("platform").toString());
        const auto login = user.value("login").toString().trimmed();
        if (platform && !login.isEmpty())
        {
            result.hiddenAccounts.emplaceBack(
                *platform, user.value("id").toString(), login, QString{});
        }
    }
    return result;
}

Feed::Feed()
    : Channel("/activity", Type::TwitchActivity)
{
    std::ignore = this->messageReplaced.connect(
        [this](size_t, const MessagePtr &old, const MessagePtr &replacement) {
            if (this->entries_.contains(old.get()))
            {
                auto entry = this->entries_.take(old.get());
                if (!entry.youtubeChatID.isEmpty() &&
                    !replacement->id.isEmpty() &&
                    !this->youtubeMessages_.contains(
                        {entry.youtubeChatID, replacement->id}))
                {
                    entry.youtubeMessageIDs.append(replacement->id);
                }
                for (const auto &id : entry.youtubeMessageIDs)
                {
                    this->youtubeMessages_.insert({entry.youtubeChatID, id},
                                                  replacement.get());
                }
                this->entries_.insert(replacement.get(), std::move(entry));
            }
        });
    std::ignore = this->messagesCleared.connect([this] {
        this->entries_.clear();
        this->youtubeMessages_.clear();
    });
}

std::shared_ptr<Feed> Feed::create(Config config)
{
    auto feed = std::shared_ptr<Feed>(new Feed);
    feeds.append(feed);
    feed->setConfig(std::move(config));
    return feed;
}

std::shared_ptr<Feed> Feed::restore(const QJsonObject &obj)
{
    if (!obj.isEmpty())
    {
        return create(Config::fromJson(obj));
    }

    const auto *s = getSettings();
    Config config;
    config.disabled.clear();
    const std::pair<EventType, bool> alerts[]{
        {EventType::Follow, s->activityFeedFollows},
        {EventType::Share, s->activityFeedShares},
        {EventType::Sub, s->activityFeedSubscriptions},
        {EventType::GiftSub, s->activityFeedGiftSubs},
        {EventType::Paid, s->activityFeedBits},
        {EventType::Raid, s->activityFeedRaids},
        {EventType::Redemption, s->activityFeedRedemptions},
        {EventType::Milestone, s->activityFeedWatchStreaks}};
    for (auto [type, enabled] : alerts)
    {
        if (!enabled)
        {
            config.disabled.insert(type);
        }
    }
    config.minimum = {s->activityFeedMinBits, s->activityFeedMinKicks,
                      s->activityFeedMinSuperChat,
                      s->activityFeedMinTikTokGifts};
    const QRegularExpression separators(R"([\s,#]+)");
    config.hiddenUsers = s->activityFeedHiddenUsers.getValue().split(
        separators, Qt::SkipEmptyParts);
    config.allOpen = true;
    config.openChatFilter.names = s->activityFeedChannels.getValue().split(
        separators, Qt::SkipEmptyParts);
    const std::array<bool, 4> platforms{
        s->activityFeedTwitch, s->activityFeedKick, s->activityFeedYouTube,
        s->activityFeedTikTok};
    for (auto platform : magic_enum::enum_values<MultiChannel::Platform>())
    {
        if (!platforms.at(static_cast<size_t>(platform)))
        {
            config.openChatFilter.excludedPlatforms.append(
                qmagicenum::enumNameString(platform));
        }
    }
    return create(std::move(config));
}

std::shared_ptr<Feed> Feed::duplicate() const
{
    auto feed = create(this->config_);
    for (const auto &message : this->getMessageSnapshot())
    {
        const auto it = this->entries_.constFind(message.get());
        if (it != this->entries_.cend())
        {
            feed->appendEntry(message, *it, MessageContext::Repost);
        }
        else
        {
            feed->addMessage(message, MessageContext::Repost);
        }
    }
    return feed;
}

Feed::~Feed()
{
    this->setSources({});
    feeds.removeIf([](const auto &weak) {
        return weak.expired();
    });
}

const Config &Feed::config() const
{
    return this->config_;
}

const QList<ChannelPtr> &Feed::sources() const
{
    return this->sources_;
}

std::optional<MultiChannel::Spec> Feed::sourceSpec(const ChannelPtr &channel)
{
    using Platform = MultiChannel::Platform;
    if (!channel || channel->isEmpty())
    {
        return {};
    }
    MultiChannel::Spec spec{.name = channel->getName()};
    switch (channel->getType())
    {
        case Type::Twitch:
            spec.platform = Platform::Twitch;
            if (auto twitch = dynamic_cast<TwitchChannel *>(channel.get()))
            {
                spec.anonymous = twitch->isAnonymous();
            }
            break;
        case Type::Kick:
            spec.platform = Platform::Kick;
            break;
        case Type::YouTube:
            spec.platform = Platform::YouTube;
            break;
        case Type::TikTok:
            spec.platform = Platform::TikTok;
            break;
        default:
            return {};
    }
    return spec;
}

QList<ChannelPtr> Feed::openChannels()
{
    QList<ChannelPtr> result;
    forEachOpenChannel([&](const ChannelPtr &channel) {
        if (sourceSpec(channel) && !result.contains(channel))
        {
            result.append(channel);
        }
    });
    return result;
}

ChannelPtr Feed::findOpen()
{
    ChannelPtr found;
    forEachOpenChannel([&](const ChannelPtr &channel) {
        if (!found && channel->getType() == Type::TwitchActivity)
        {
            found = channel;
        }
    });
    return found ? found : Channel::getEmpty();
}

void Feed::layoutChanged()
{
    static bool pending = false;
    if (pending || feeds.empty() || !qApp || isAppAboutToQuit())
    {
        return;
    }
    pending = true;
    QTimer::singleShot(0, qApp, [] {
        pending = false;
        if (!tryGetApp() || isAppAboutToQuit())
        {
            return;
        }
        std::optional<QList<ChannelPtr>> open;
        for (const auto &feed : liveFeeds())
        {
            if (feed->config_.allOpen)
            {
                if (!open)
                {
                    open = openChannels();
                }
                feed->setSources(*open);
            }
        }
    });
}

void Feed::setSources(QList<ChannelPtr> channels)
{
    const auto &filter = this->config_.openChatFilter;
    if (this->config_.allOpen && !filter.empty())
    {
        channels.removeIf([&](const auto &channel) {
            const auto spec = sourceSpec(channel);
            return !spec ||
                   filter.excludedPlatforms.contains(
                       qmagicenum::enumNameString(spec->platform)) ||
                   (!filter.names.empty() &&
                    !filter.names.contains(spec->name, Qt::CaseInsensitive));
        });
    }
    QSet<QString> signedInRooms;
    for (const auto &channel : channels)
    {
        if (auto *twitch = dynamic_cast<TwitchChannel *>(channel.get());
            twitch && !twitch->isAnonymous())
        {
            signedInRooms.insert(channel->getName());
        }
    }
    channels.removeIf([&](const auto &channel) {
        auto *twitch = dynamic_cast<TwitchChannel *>(channel.get());
        return twitch && twitch->isAnonymous() &&
               signedInRooms.contains(channel->getName());
    });
    QList<ChannelPtr> follows;
    if (!this->config_.disabled.contains(EventType::Follow))
    {
        for (const auto &source : channels)
        {
            if (auto *twitch = dynamic_cast<TwitchChannel *>(source.get());
                twitch && !twitch->isAnonymous())
            {
                follows.append(source);
                if (!this->followSources_.contains(source))
                {
                    twitch->watchActivityFollows(true);
                }
            }
        }
    }
    for (const auto &source : this->followSources_)
    {
        if (!follows.contains(source))
        {
            static_cast<TwitchChannel *>(source.get())
                ->watchActivityFollows(false);
        }
    }
    this->followSources_ = std::move(follows);
    if (!this->youtubeMessages_.empty() && channels != this->sources_)
    {
        for (auto &entry : this->entries_)
        {
            if (entry.youtubeChatID.isEmpty() ||
                channels.contains(entry.source.lock()))
            {
                continue;
            }
            auto alias =
                std::ranges::find_if(channels, [&](const auto &source) {
                    auto *youtube =
                        dynamic_cast<YouTubeChannel *>(source.get());
                    return youtube &&
                           (youtube->liveChatID() == entry.youtubeChatID ||
                            entry.youtubeAliases.contains(youtube->getName()));
                });
            if (alias != channels.end())
            {
                entry.source = *alias;
            }
        }
    }
    if (channels != this->sources_)
    {
        this->sourceConnections_.clear();
        for (const auto &channel : channels)
        {
            this->sourceConnections_.emplace_back(
                channel->messageReplaced.connect(
                    [this, weak = std::weak_ptr(channel)](
                        size_t, const MessagePtr &previous,
                        const MessagePtr &replacement) {
                        if (this->entries_.contains(previous.get()))
                        {
                            this->replaceMessage(previous, replacement);
                            return;
                        }
                        auto source = weak.lock();
                        auto *youtube =
                            dynamic_cast<YouTubeChannel *>(source.get());
                        if (!youtube)
                        {
                            return;
                        }
                        this->replaceYouTubeEvent(youtube->liveChatID(),
                                                  previous->id, replacement);
                    }));
        }
    }
    this->sources_ = std::move(channels);
}

void Feed::setConfig(Config config)
{
    this->config_ = std::move(config);
    QList<ChannelPtr> sources;
    if (this->config_.allOpen)
    {
        sources = openChannels();
        layoutChanged();
    }
    else
    {
        for (const auto &spec : this->config_.channels)
        {
            auto channel = spec.resolve();
            if (!channel->isEmpty() && !sources.contains(channel))
            {
                sources.append(std::move(channel));
            }
        }
    }
    this->setSources(std::move(sources));
    auto accepts = [&](const Message *message, const Entry &entry) {
        return (this->config_.allOpen ||
                this->sources_.contains(entry.source.lock())) &&
               this->config_.accepts(entry.type, message->platform,
                                     message->loginName, message->userID,
                                     entry.amount);
    };
    if (std::any_of(this->entries_.keyValueBegin(),
                    this->entries_.keyValueEnd(), [&](const auto &item) {
                        return !accepts(item.first, item.second);
                    }))
    {
        const auto snapshot = this->getMessageSnapshot();
        const auto entries = std::exchange(this->entries_, {});
        this->clearMessages();
        for (const auto &message : snapshot)
        {
            const auto it = entries.constFind(message.get());
            if (it == entries.cend())
            {
                this->addMessage(message, MessageContext::Repost);
            }
            else if (accepts(message.get(), *it))
            {
                this->appendEntry(message, *it, MessageContext::Repost);
            }
        }
    }
}

QList<std::shared_ptr<Feed>> Feed::recipients(Channel &source, EventType type,
                                              MessagePlatform platform,
                                              const QString &login,
                                              const QString &userID,
                                              double amount)
{
    auto result = liveFeeds();
    auto channel = source.weak_from_this().lock();
    result.removeIf([&](const auto &feed) {
        return !feed->sources_.contains(channel) ||
               !feed->config_.accepts(type, platform, login, userID, amount);
    });
    return result;
}

void Feed::appendEvent(Channel &source, const MessagePtr &message,
                       EventType type, double amount, MessageContext context)
{
    Entry entry{source.weak_from_this(), type, amount, {}, {}, {}};
    if (auto *youtube = dynamic_cast<YouTubeChannel *>(&source);
        youtube && !youtube->liveChatID().isEmpty() && !message->id.isEmpty())
    {
        entry.youtubeChatID = youtube->liveChatID();
        entry.youtubeMessageIDs.append(message->id);
        entry.youtubeAliases.append(youtube->getName());
    }
    this->appendEntry(message, entry, context);
}

void Feed::replaceYouTubeEvent(const QString &chatID, const QString &messageID,
                               const MessagePtr &replacement)
{
    if (chatID.isEmpty() || messageID.isEmpty())
    {
        return;
    }
    const auto *retained = this->youtubeMessages_.value({chatID, messageID});
    if (!retained || retained == replacement.get())
    {
        return;
    }
    for (const auto &message : this->getMessageSnapshot())
    {
        if (message.get() == retained)
        {
            this->replaceMessage(message, replacement);
            break;
        }
    }
}

void Feed::appendEntry(const MessagePtr &message, const Entry &entry,
                       MessageContext context)
{
    if (!entry.youtubeChatID.isEmpty())
    {
        if (const auto *existing = this->youtubeMessages_.value(
                {entry.youtubeChatID, entry.youtubeMessageIDs.front()}))
        {
            auto &aliases = this->entries_[existing].youtubeAliases;
            for (const auto &name : entry.youtubeAliases)
            {
                if (!aliases.contains(name))
                {
                    aliases.append(name);
                }
            }
            return;
        }
    }
    if (this->entries_.contains(message.get()))
    {
        return;
    }
    for (const auto &id : entry.youtubeMessageIDs)
    {
        this->youtubeMessages_.insert({entry.youtubeChatID, id}, message.get());
    }
    this->entries_.insert(message.get(), entry);
    this->addMessage(message, context);
}

std::optional<EventType> Feed::eventType(const MessagePtr &message) const
{
    const auto it = this->entries_.constFind(message.get());
    if (it == this->entries_.cend())
    {
        return {};
    }
    return it->type;
}

ChannelPtr Feed::sourceFor(const Message &message) const
{
    const auto it = this->entries_.constFind(&message);
    return it == this->entries_.cend() ? nullptr : it->source.lock();
}

void Feed::messageRemovedFromStart(const MessagePtr &message)
{
    auto it = this->entries_.find(message.get());
    if (it != this->entries_.end())
    {
        for (const auto &id : it->youtubeMessageIDs)
        {
            this->youtubeMessages_.remove({it->youtubeChatID, id});
        }
        this->entries_.erase(it);
    }
}

}  // namespace chatterino::activityfeed
