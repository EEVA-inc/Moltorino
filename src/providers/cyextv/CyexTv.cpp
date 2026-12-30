#include "providers/cyextv/CyexTv.hpp"

#include "Application.hpp"
#include "common/Channel.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "common/QLogging.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "debug/AssertInGuiThread.hpp"
#include "messages/MessageBuilder.hpp"
#include "providers/kick/KickAccount.hpp"
#include "providers/kick/KickChannel.hpp"
#include "providers/seventv/paints/Paint.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "singletons/Settings.hpp"
#include "singletons/WindowManager.hpp"
#include "util/Helpers.hpp"
#include "util/PostToThread.hpp"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QUrl>

#include <algorithm>
#include <chrono>
#include <iterator>
#include <mutex>
#include <ranges>

namespace chatterino {

using namespace std::chrono_literals;
using namespace Qt::Literals::StringLiterals;
using namespace cyextv;

namespace {

constexpr auto REQUEST_SPACING = 100ms;
constexpr auto CATALOG_LIFETIME = 30min;
constexpr auto FIRST_RETRY = 30s;
/// Emotes are often changed in a row, and the API's cache needs a moment
constexpr auto CHANGE_DELAY = 3s;
constexpr int NOT_FOUND = 404;
constexpr size_t MAX_WATCHED_USERS = 200;
/// The server allows 500. Channels are more important than watched users.
constexpr qsizetype MAX_TOPICS = 450;

/// The names in `a` that aren't in `b`
QStringList missingNames(const EmoteMap &a, const EmoteMap &b)
{
    QStringList names;
    for (const auto &[name, emote] : a)
    {
        if (!b.contains(name))
        {
            names.append(name.string);
        }
    }
    names.sort(Qt::CaseInsensitive);
    return names;
}

/// Whether a request that failed with this status could work later
bool isTemporary(std::optional<int> status)
{
    return !status || *status >= 500 || *status == 408 || *status == 429;
}

/// How long the server wants us to wait, or 0 if it doesn't say
std::chrono::seconds retryAfter(const NetworkResult &result)
{
    const auto status = result.status();
    return status == 429 || status == 503 ? parseRetryAfter(result.retryAfter())
                                          : 0s;
}

/// 30 s, 1 min, 2 min, ... up to 16 min
std::chrono::seconds retryDelay(int failures)
{
    return FIRST_RETRY * (1 << std::min(failures, 5));
}

/// The name of a channel's file in the cache
QString cacheId(const PlatformId &channel)
{
    return platformName(channel.platform) + u'-' + channel.id;
}

EmotePtr findEmote(const std::shared_ptr<const EmoteMap> &emotes,
                   const EmoteName &name)
{
    const auto it = emotes->find(name);
    return it == emotes->end() ? nullptr : it->second;
}

std::vector<LookupUser> ownUsers()
{
    std::vector<LookupUser> users;
    auto *accounts = getApp()->getAccounts();
    if (const auto user = accounts->twitch.getCurrent();
        user && !user->isAnon())
    {
        users.push_back({
            .key = {Platform::Twitch, user->getUserId()},
            .login = user->getUserName(),
        });
    }
    if (accounts->kick.isLoggedIn())
    {
        const auto user = accounts->kick.current();
        users.push_back({
            .key = {Platform::Kick, QString::number(user->userID())},
            .login = user->username(),
        });
    }
    return users;
}

/// The user or channel in a topic such as `channel:twitch:1234`
std::optional<PlatformId> parseTopic(const QString &topic, QStringView kind)
{
    const auto parts = topic.split(u':');
    if (parts.size() != 3 || parts[0] != kind)
    {
        return std::nullopt;
    }
    for (const auto platform : {Platform::Twitch, Platform::Kick})
    {
        if (parts[1] == platformName(platform))
        {
            return PlatformId{platform, parts[2]};
        }
    }
    return std::nullopt;
}

QString makeTopic(QStringView kind, const PlatformId &id)
{
    return kind.toString() + u':' + platformName(id.platform) + u':' + id.id;
}

}  // namespace

CyexTv::CyexTv()
    : CyexTv(Endpoints{})
{
}

CyexTv::CyexTv(Endpoints endpoints)
    : endpoints_(std::move(endpoints))
    , personalQueue_(
          [this](auto users, auto done) {
              this->requestPersonalEmotes(std::move(users), std::move(done));
          },
          this,
          [this] {
              return this->followFirst();
          })
    , cosmeticsQueue_(
          [this](auto users, auto done) {
              this->requestUserCosmetics(std::move(users), std::move(done));
          },
          this,
          [this] {
              return this->followFirst();
          })
    , nameFonts_(
          [this] {
              this->scheduleRelayout();
              this->cosmeticsChanged.invoke();
          },
          this)
    , events_(this->endpoints_.events,
              {
                  .event =
                      [this](const auto &type, const auto &data) {
                          this->handleEvent(type, data);
                      },
                  .missedEvents =
                      [this] {
                          this->reloadEverything();
                      },
              },
              this)
{
    this->requestTimer_.setInterval(REQUEST_SPACING);
    QObject::connect(&this->requestTimer_, &QTimer::timeout, this, [this] {
        if (this->queuedChannels_.empty())
        {
            this->requestTimer_.stop();
            return;
        }
        const auto id = std::move(this->queuedChannels_.front());
        this->queuedChannels_.pop_front();
        this->requestChannel(id, false);
    });

    this->changedTimer_.setSingleShot(true);
    this->changedTimer_.setInterval(CHANGE_DELAY);
    QObject::connect(&this->changedTimer_, &QTimer::timeout, this, [this] {
        for (const auto &[id, announce] :
             std::exchange(this->changedChannels_, {}))
        {
            this->requestChannel(id, announce);
        }
    });

    this->catalogTimer_.setSingleShot(true);
    QObject::connect(&this->catalogTimer_, &QTimer::timeout, this,
                     &CyexTv::requestCatalog);

    this->globalTimer_.setSingleShot(true);
    QObject::connect(&this->globalTimer_, &QTimer::timeout, this,
                     &CyexTv::reloadGlobalEmotes);

    this->relayoutTimer_.setSingleShot(true);
    this->relayoutTimer_.setInterval(1s);
    QObject::connect(&this->relayoutTimer_, &QTimer::timeout, this, [] {
        getApp()->getWindows()->forceLayoutChannelViews();
    });

    // Busy chats have new chatters all the time
    this->topicsTimer_.setSingleShot(true);
    this->topicsTimer_.setInterval(2s);
    QObject::connect(&this->topicsTimer_, &QTimer::timeout, this,
                     &CyexTv::updateTopics);
}

CyexTv::~CyexTv() = default;

void CyexTv::initialize()
{
    this->followSettings();
    this->followAccounts();
    this->loadCachedGlobalEmotes();

    this->reloadGlobalEmotes();
    this->requestCatalog();
    this->refreshOwnUsers();
    this->updateTopics();
}

void CyexTv::followSettings()
{
    auto *settings = getSettings();

    const auto onChange = [this](auto &setting, auto callback) {
        setting.connect(
            [callback] {
                callback();
            },
            this->signalHolder_, false);
    };

    onChange(settings->enableCyexTvGlobalEmotes, [this] {
        this->reloadGlobalEmotes();
        this->updateTopics();
    });
    for (auto *setting : {&settings->enableCyexTvChannelEmotes,
                          &settings->enableCyexTvPersonalEmotes,
                          &settings->enableCyexTvModifiers})
    {
        onChange(*setting, [this, settings] {
            if (!settings->enableCyexTvPersonalEmotes)
            {
                this->personalQueue_.clear();
            }
            this->reloadChannels();
            this->refreshOwnUsers();
            this->updateTopics();
        });
    }
    for (auto *setting :
         {&settings->showBadgesCyexTv, &settings->animateCyexTvBadges,
          &settings->displayCyexTvPaints, &settings->displayCyexTvNameFonts})
    {
        onChange(*setting, [this] {
            if (!wantsCosmetics())
            {
                this->cosmeticsQueue_.clear();
            }
            this->requestCatalog();
            this->refreshOwnUsers();
            this->updateTopics();
            this->cosmeticsChanged.invoke();
        });
    }
    onChange(settings->enableCyexTvLiveUpdates, [this] {
        // Changes may have been missed while it was off
        this->reloadEverything();
        this->updateTopics();
    });
}

void CyexTv::followAccounts()
{
    const auto onUserChanged = [this] {
        this->refreshOwnUsers();
        this->updateTopics();
    };
    auto *accounts = getApp()->getAccounts();
    this->signalHolder_.managedConnect(accounts->twitch.currentUserChanged,
                                       onUserChanged);
    this->signalHolder_.managedConnect(accounts->kick.currentUserChanged,
                                       onUserChanged);
}

void CyexTv::loadCachedGlobalEmotes()
{
    if (!getSettings()->enableCyexTvGlobalEmotes ||
        this->endpoints_.cache.isEmpty())
    {
        return;
    }
    readProviderEmotesCache(
        u"global"_s, this->endpoints_.cache, [this](const auto &json) {
            this->setGlobalEmotes(parseEmoteSet(json.object(), u"Global"_s));
        });
}

bool CyexTv::wantsChannels()
{
    const auto *settings = getSettings();
    return settings->enableCyexTvChannelEmotes ||
           settings->enableCyexTvPersonalEmotes ||
           settings->enableCyexTvModifiers;
}

bool CyexTv::wantsCosmetics()
{
    const auto *settings = getSettings();
    return settings->showBadgesCyexTv || settings->displayCyexTvPaints ||
           settings->displayCyexTvNameFonts;
}

std::shared_ptr<const EmoteMap> CyexTv::globalEmotes() const
{
    if (!getSettings()->enableCyexTvGlobalEmotes)
    {
        return EMPTY_EMOTE_MAP;
    }
    std::shared_lock lock(this->mutex_);
    return this->global_.emotes;
}

std::shared_ptr<const EmoteMap> CyexTv::channelEmotes(
    const PlatformId &channel) const
{
    if (!getSettings()->enableCyexTvChannelEmotes)
    {
        return EMPTY_EMOTE_MAP;
    }
    std::shared_lock lock(this->mutex_);
    const auto it = this->channels_.find(channel);
    return it == this->channels_.end() ? EMPTY_EMOTE_MAP
                                       : it->second.set.emotes;
}

std::shared_ptr<const EmoteMap> CyexTv::personalEmotes(
    const PlatformId &user) const
{
    if (!getSettings()->enableCyexTvPersonalEmotes)
    {
        return EMPTY_EMOTE_MAP;
    }
    std::shared_lock lock(this->mutex_);
    const auto it = this->personalEmotes_.find(user);
    return it == this->personalEmotes_.end() ? EMPTY_EMOTE_MAP : it->second;
}

bool CyexTv::allowsPersonalEmotes(const PlatformId &channel) const
{
    std::shared_lock lock(this->mutex_);
    const auto it = this->channels_.find(channel);
    return it != this->channels_.end() && it->second.loaded &&
           it->second.info.allowPersonalEmotes;
}

EmotePtr CyexTv::globalEmote(const EmoteName &name) const
{
    return findEmote(this->globalEmotes(), name);
}

EmotePtr CyexTv::channelEmote(const PlatformId &channel,
                              const EmoteName &name) const
{
    return findEmote(this->channelEmotes(channel), name);
}

EmotePtr CyexTv::personalEmote(const PlatformId &channel,
                               const PlatformId &user,
                               const EmoteName &name) const
{
    auto emote = findEmote(this->personalEmotes(user), name);
    return emote && this->allowsPersonalEmotes(channel) ? emote : nullptr;
}

std::optional<ModifiedName> CyexTv::parseModifiedName(const PlatformId &channel,
                                                      const QString &word) const
{
    if (!word.contains(u'+') || !getSettings()->enableCyexTvModifiers)
    {
        return std::nullopt;
    }

    auto mode = ModifierMode::All;
    {
        std::shared_lock lock(this->mutex_);
        const auto it = this->channels_.find(channel);
        if (it != this->channels_.end())
        {
            mode = it->second.info.modifiers;
        }
    }
    if (mode == ModifierMode::Off)
    {
        return std::nullopt;
    }

    auto parsed = cyextv::parseModifiedName(word);
    if (parsed)
    {
        parsed->modifiers = allowedModifiers(parsed->modifiers, mode);
    }
    return parsed;
}

std::optional<PlatformId> CyexTv::channelId(const Channel *channel)
{
    if (const auto *twitch = dynamic_cast<const TwitchChannel *>(channel))
    {
        return PlatformId{Platform::Twitch, twitch->roomId()};
    }
    if (const auto *kick = dynamic_cast<const KickChannel *>(channel))
    {
        return PlatformId{Platform::Kick, QString::number(kick->userID())};
    }
    return std::nullopt;
}

CyexTv::UsableEmotes CyexTv::usableEmotes(const Channel *channel)
{
    UsableEmotes emotes;
    const auto *cyexTv = getApp()->getCyexTv();
    if (!cyexTv || !channel || !channel->isTwitchOrKickChannel())
    {
        return emotes;
    }
    emotes.global = cyexTv->globalEmotes();
    const auto id = channelId(channel);
    if (!id)
    {
        return emotes;
    }
    emotes.channel = cyexTv->channelEmotes(*id);
    if (cyexTv->allowsPersonalEmotes(*id))
    {
        for (const auto &user : ownUsers())
        {
            if (user.key.platform == id->platform)
            {
                emotes.personal = cyexTv->personalEmotes(user.key);
            }
        }
    }
    return emotes;
}

void CyexTv::joinChannel(const PlatformId &id, std::weak_ptr<Channel> channel)
{
    assertInGuiThread();
    if (id.id.isEmpty())
    {
        return;
    }
    bool first = false;
    {
        std::unique_lock lock(this->mutex_);
        auto &state = this->channels_[id];
        first = state.joins++ == 0;
        state.channel = std::move(channel);
    }
    if (first)
    {
        this->loadCachedChannel(id);
        this->enqueueChannel(id);
        this->updateTopics();
    }
}

void CyexTv::leaveChannel(const PlatformId &id)
{
    assertInGuiThread();
    {
        std::unique_lock lock(this->mutex_);
        const auto it = this->channels_.find(id);
        if (it == this->channels_.end() || --it->second.joins > 0)
        {
            return;
        }
        this->channels_.erase(it);
    }
    this->updateTopics();
}

void CyexTv::loadCachedChannel(const PlatformId &id)
{
    if (this->endpoints_.cache.isEmpty() || !wantsChannels())
    {
        return;
    }
    readProviderEmotesCache(
        cacheId(id), this->endpoints_.cache, [&](const auto &document) {
            const auto json = document.object();
            this->setChannel(
                id, parseChannel(json["channel"_L1].toObject()),
                parseEmoteSet(json["set"_L1].toObject(), u"Channel"_s), false);
        });
}

void CyexTv::reloadChannel(const PlatformId &id)
{
    if (getSettings()->enableCyexTvChannelEmotes)
    {
        std::unique_lock lock(this->mutex_);
        const auto it = this->channels_.find(id);
        if (it != this->channels_.end())
        {
            it->second.reloading = true;
        }
    }
    this->requestChannel(id, false);
}

void CyexTv::reloadGlobalEmotes()
{
    if (!getSettings()->enableCyexTvGlobalEmotes)
    {
        return;
    }
    this->globalTimer_.stop();
    const auto request = ++this->globalRequest_;
    this->get(
        u"/sets/global"_s,
        [this, request](const auto &json) {
            if (request != this->globalRequest_)
            {
                return;
            }
            this->globalFailures_ = 0;
            if (!this->endpoints_.cache.isEmpty())
            {
                writeProviderEmotesCache(
                    u"global"_s, this->endpoints_.cache,
                    QJsonDocument(json).toJson(QJsonDocument::Compact));
            }
            this->setGlobalEmotes(parseEmoteSet(json, u"Global"_s));
        },
        [this, request](const auto & /*failure*/) {
            if (request == this->globalRequest_)
            {
                this->globalTimer_.start(retryDelay(this->globalFailures_++));
            }
        });
}

void CyexTv::userSeen(const PlatformId &channel, const PlatformId &user,
                      const QString &login)
{
    this->watchUser({user, login});
    if (wantsCosmetics())
    {
        this->cosmeticsQueue_.add({user, login});
    }
    if (!getSettings()->enableCyexTvPersonalEmotes)
    {
        return;
    }
    {
        std::shared_lock lock(this->mutex_);
        const auto it = this->channels_.find(channel);
        if (it != this->channels_.end() && it->second.loaded &&
            !it->second.info.allowPersonalEmotes)
        {
            return;
        }
    }
    this->personalQueue_.add({user, login});
}

EmotePtr CyexTv::badge(const PlatformId &user) const
{
    if (!getSettings()->showBadgesCyexTv)
    {
        return nullptr;
    }
    std::shared_lock lock(this->mutex_);
    const auto shown = this->userCosmetics_.find(user);
    if (shown == this->userCosmetics_.end())
    {
        return nullptr;
    }
    const auto it = this->catalog_.badges.find(shown->second.badgeId);
    return it == this->catalog_.badges.end() ? nullptr : it->second;
}

const UserCosmetics *CyexTv::findCosmetics(Platform platform,
                                           const QString &login) const
{
    const auto it = this->loginCosmetics_.find({platform, login.toLower()});
    return it == this->loginCosmetics_.end() ? nullptr : &it->second;
}

std::shared_ptr<Paint> CyexTv::paint(Platform platform,
                                     const QString &login) const
{
    if (!getSettings()->displayCyexTvPaints)
    {
        return nullptr;
    }
    std::shared_lock lock(this->mutex_);
    const auto *shown = this->findCosmetics(platform, login);
    if (!shown)
    {
        return nullptr;
    }
    const auto it = this->catalog_.paints.find(shown->paintId);
    return it == this->catalog_.paints.end() ? nullptr : it->second;
}

std::optional<QFont> CyexTv::nameFont(Platform platform, const QString &login,
                                      const QString &text, const QFont &base)
{
    if (!getSettings()->displayCyexTvNameFonts || !supportsNameFont(text))
    {
        return std::nullopt;
    }
    NameFont font;
    {
        std::shared_lock lock(this->mutex_);
        const auto *shown = this->findCosmetics(platform, login);
        if (!shown)
        {
            return std::nullopt;
        }
        const auto it = this->catalog_.fonts.find(shown->fontId);
        if (it == this->catalog_.fonts.end())
        {
            return std::nullopt;
        }
        font = it->second;
    }
    return this->nameFonts_.get(font, base);
}

void CyexTv::loadAvatar(const PlatformId &user,
                        std::function<void(const QString &url)> done)
{
    if (!getSettings()->displayCyexTvAvatars)
    {
        done({});
        return;
    }
    const auto wait = std::chrono::ceil<std::chrono::milliseconds>(
        this->avatarsNotBefore_ - std::chrono::steady_clock::now());
    if (wait <= 0ms)
    {
        this->requestAvatar(user, std::move(done), true);
        return;
    }
    // Another avatar can be shown until then
    done({});
    QTimer::singleShot(wait, this, [this, user, done = std::move(done)] {
        this->requestAvatar(user, done, false);
    });
}

void CyexTv::requestAvatar(const PlatformId &user,
                           std::function<void(const QString &url)> done,
                           bool retry)
{
    if (!getSettings()->displayCyexTvAvatars)
    {
        return;
    }
    this->get(
        u"/avatars/users?platform=" + platformName(user.platform) + u"&ids=" +
            QString::fromLatin1(QUrl::toPercentEncoding(user.id)),
        [id = user.id, done](const auto &json) {
            done(parseAvatar(json, id));
        },
        [this, user, done, retry](const auto &failure) {
            done({});
            if (failure.retryAfter == 0s)
            {
                return;
            }
            const auto wait = spreadOut(failure.retryAfter);
            this->avatarsNotBefore_ = std::chrono::steady_clock::now() + wait;
            if (retry)
            {
                QTimer::singleShot(wait, this, [this, user, done] {
                    this->requestAvatar(user, done, false);
                });
            }
        });
}

void CyexTv::setGlobalEmotes(EmoteSet set)
{
    {
        std::unique_lock lock(this->mutex_);
        this->global_ = std::move(set);
    }
    this->updateTopics();
}

void CyexTv::setChannel(const PlatformId &id, const ChannelInfo &info,
                        const EmoteSet &set, bool announce)
{
    std::shared_ptr<Channel> channel;
    EmoteSet old;
    bool reloaded = false;
    {
        std::unique_lock lock(this->mutex_);
        const auto it = this->channels_.find(id);
        if (it == this->channels_.end())
        {
            return;
        }
        auto &state = it->second;
        announce = announce && state.loaded;
        old = std::exchange(state.set, set);
        state.info = info;
        state.loaded = true;
        state.failures = 0;
        reloaded = std::exchange(state.reloading, false);
        channel = state.channel.lock();
    }

    if (reloaded && channel)
    {
        channel->addSystemMessage(
            set.emotes->empty()
                ? u"This channel has no cyex.tv channel emotes."_s
                : u"cyex.tv channel emotes reloaded."_s);
    }
    if (!announce || !channel)
    {
        return;
    }
    if (old.id != set.id)
    {
        if (!set.id.isEmpty())
        {
            channel->addSystemMessage(
                u"The active cyex.tv emote set is now \"" + set.name + u"\".");
        }
        return;
    }

    const auto now = QDateTime::currentDateTime();
    const auto removed = missingNames(*old.emotes, *set.emotes);
    if (!removed.isEmpty())
    {
        channel->addMessage(
            MessageBuilder(liveUpdatesRemoveEmoteMessage, u"cyex.tv"_s,
                           QString{}, {removed.begin(), removed.end()}, now)
                .release(),
            MessageContext::Original);
    }
    const auto added = missingNames(*set.emotes, *old.emotes);
    if (!added.isEmpty())
    {
        channel->addMessage(
            MessageBuilder(liveUpdatesAddEmoteMessage, u"cyex.tv"_s, QString{},
                           {added.begin(), added.end()}, now)
                .release(),
            MessageContext::Original);
    }
}

void CyexTv::setPersonalEmotes(
    std::span<const LookupUser> users,
    const std::unordered_map<QString, std::shared_ptr<const EmoteMap>> &emotes)
{
    for (const auto &user : users)
    {
        const auto it = emotes.find(user.key.id);
        std::vector<std::shared_ptr<Channel>> channels;
        {
            std::unique_lock lock(this->mutex_);
            if (it == emotes.end() || it->second->empty())
            {
                this->personalEmotes_.erase(user.key);
                continue;
            }
            const bool added =
                this->personalEmotes_.insert_or_assign(user.key, it->second)
                    .second;
            if (!added)
            {
                continue;
            }
            for (const auto &[id, state] : this->channels_)
            {
                if (id.platform != user.key.platform || !state.loaded ||
                    !state.info.allowPersonalEmotes)
                {
                    continue;
                }
                if (auto channel = state.channel.lock())
                {
                    channels.push_back(std::move(channel));
                }
            }
        }
        // The message that caused the lookup was shown without the emotes
        for (const auto &channel : channels)
        {
            channel->upsertPersonalSeventvEmotes(user.login, it->second);
        }
    }
}

void CyexTv::setCatalog(Catalog catalog)
{
    this->nameFonts_.keepOnly(catalog.fonts);
    {
        std::unique_lock lock(this->mutex_);
        this->catalog_ = std::move(catalog);
        if (this->userCosmetics_.empty())
        {
            return;
        }
    }
    this->scheduleRelayout();
    this->cosmeticsChanged.invoke();
}

void CyexTv::setUserCosmetics(
    std::span<const LookupUser> users,
    const std::unordered_map<QString, UserCosmetics> &cosmetics)
{
    bool changed = false;
    {
        std::unique_lock lock(this->mutex_);
        for (const auto &user : users)
        {
            const PlatformId login{user.key.platform, user.login.toLower()};
            const auto it = cosmetics.find(user.key.id);
            if (it == cosmetics.end())
            {
                changed |= this->userCosmetics_.erase(user.key) > 0;
                this->loginCosmetics_.erase(login);
                continue;
            }
            auto &current = this->userCosmetics_[user.key];
            changed |= current != it->second;
            current = it->second;
            this->loginCosmetics_[login] = it->second;
        }
    }
    if (changed)
    {
        this->scheduleRelayout();
        this->cosmeticsChanged.invoke();
    }
}

void CyexTv::get(const QString &path, OnSuccess onSuccess, OnError onError)
{
    NetworkRequest(QUrl(this->endpoints_.api + path))
        .caller(this)
        .timeout(20'000)
        .maximumResponseSize(16 * 1024 * 1024)
        .onSuccess([path, onSuccess = std::move(onSuccess),
                    onError](const auto &result) {
            const auto json = result.parseJson();
            if (json.isEmpty())
            {
                // E.g. the login page of a public Wi-Fi. This must not replace
                // what is already loaded.
                qCWarning(chatterinoCyextv) << "Invalid response:" << path;
                onError({});
                return;
            }
            onSuccess(json);
        })
        .onError([path, onError = std::move(onError)](const auto &result) {
            if (result.status() != NOT_FOUND)
            {
                qCWarning(chatterinoCyextv)
                    << "Request failed:" << path << result.formatError();
            }
            onError({result.status(), retryAfter(result)});
        })
        .execute();
}

void CyexTv::enqueueChannel(const PlatformId &id)
{
    if (std::ranges::find(this->queuedChannels_, id) ==
        this->queuedChannels_.end())
    {
        this->queuedChannels_.push_back(id);
    }
    if (!this->requestTimer_.isActive())
    {
        this->requestTimer_.start();
    }
}

void CyexTv::requestChannel(const PlatformId &id, bool announce)
{
    if (!wantsChannels())
    {
        return;
    }

    int request = 0;
    {
        std::unique_lock lock(this->mutex_);
        const auto it = this->channels_.find(id);
        if (it == this->channels_.end())
        {
            return;
        }
        request = ++this->lastChannelRequest_;
        it->second.request = request;
    }

    this->get(
        u"/channels/" + platformName(id.platform) + u'/' +
            QString::fromLatin1(QUrl::toPercentEncoding(id.id)),
        [this, id, request, announce](const auto &json) {
            this->requestChannelSet(id, request, json, announce);
        },
        [this, id, request, announce](const auto &failure) {
            if (failure.status == NOT_FOUND)
            {
                // The channel doesn't use cyex.tv, so the defaults apply
                this->requestChannelSet(id, request, {}, announce);
                return;
            }
            this->retryChannel(id, request);
        });
}

void CyexTv::requestChannelSet(const PlatformId &id, int request,
                               const QJsonObject &channel, bool announce)
{
    if (!this->isLatestRequest(id, request))
    {
        return;
    }
    const auto setId = parseChannel(channel).setId;
    if (setId.isEmpty() || !getSettings()->enableCyexTvChannelEmotes)
    {
        this->channelLoaded(id, channel, {}, announce);
        return;
    }

    this->get(
        u"/sets/" + QString::fromLatin1(QUrl::toPercentEncoding(setId)),
        [this, id, request, channel, announce](const auto &json) {
            if (this->isLatestRequest(id, request))
            {
                this->channelLoaded(id, channel, json, announce);
            }
        },
        [this, id, request, channel, announce](const auto &failure) {
            if (failure.status == NOT_FOUND &&
                this->isLatestRequest(id, request))
            {
                this->channelLoaded(id, channel, {}, announce);
                return;
            }
            this->retryChannel(id, request);
        });
}

void CyexTv::channelLoaded(const PlatformId &id, const QJsonObject &channel,
                           const QJsonObject &set, bool announce)
{
    // Without channel emotes the set wasn't loaded, so the cached one stays
    if (!this->endpoints_.cache.isEmpty() &&
        getSettings()->enableCyexTvChannelEmotes)
    {
        const QJsonObject json{{u"channel"_s, channel}, {u"set"_s, set}};
        writeProviderEmotesCache(
            cacheId(id), this->endpoints_.cache,
            QJsonDocument(json).toJson(QJsonDocument::Compact));
    }
    this->setChannel(id, parseChannel(channel),
                     parseEmoteSet(set, u"Channel"_s), announce);
}

void CyexTv::retryChannel(const PlatformId &id, int request)
{
    if (!this->isLatestRequest(id, request))
    {
        return;
    }
    std::chrono::seconds delay{};
    {
        std::unique_lock lock(this->mutex_);
        delay = retryDelay(this->channels_[id].failures++);
    }
    QTimer::singleShot(delay, this, [this, id, request] {
        if (this->isLatestRequest(id, request))
        {
            this->requestChannel(id, false);
        }
    });
}

bool CyexTv::isLatestRequest(const PlatformId &id, int request) const
{
    std::shared_lock lock(this->mutex_);
    const auto it = this->channels_.find(id);
    return it != this->channels_.end() && it->second.request == request;
}

void CyexTv::requestCatalog()
{
    if (!wantsCosmetics())
    {
        this->catalogTimer_.stop();
        return;
    }
    this->catalogTimer_.start(CATALOG_LIFETIME);
    const auto request = ++this->catalogRequest_;
    this->get(
        u"/cosmetics"_s,
        [this, request](const auto &json) {
            if (request == this->catalogRequest_)
            {
                this->catalogFailures_ = 0;
                this->setCatalog(
                    parseCatalog(json, getSettings()->animateCyexTvBadges));
            }
        },
        [this, request](const auto & /*failure*/) {
            if (request == this->catalogRequest_)
            {
                this->catalogTimer_.start(retryDelay(this->catalogFailures_++));
            }
        });
}

void CyexTv::requestPersonalEmotes(std::vector<LookupUser> users,
                                   LookupQueue::Done done)
{
    QJsonArray ids;
    for (const auto &user : users)
    {
        ids.append(user.key.id);
    }
    const QJsonObject body{
        {u"platform"_s, platformName(users.front().key.platform)},
        {u"user_ids"_s, ids},
    };
    NetworkRequest(QUrl(this->endpoints_.api + u"/personal-sets/lookup"),
                   NetworkRequestType::Post)
        .caller(this)
        .timeout(20'000)
        .maximumResponseSize(16 * 1024 * 1024)
        .json(body)
        .onSuccess([this, users, done](const auto &result) {
            const auto json = result.parseJson();
            if (json.isEmpty())
            {
                done(true, 0s);
                return;
            }
            // It could have been turned off in the meantime
            if (getSettings()->enableCyexTvPersonalEmotes)
            {
                this->setPersonalEmotes(users, parsePersonalEmotes(json));
            }
            done(false, 0s);
        })
        .onError([done](const auto &result) {
            qCWarning(chatterinoCyextv)
                << "Personal emote lookup failed:" << result.formatError();
            done(isTemporary(result.status()), retryAfter(result));
        })
        .execute();
}

void CyexTv::requestUserCosmetics(std::vector<LookupUser> users,
                                  LookupQueue::Done done)
{
    this->changedUsers_.clear();
    QStringList ids;
    for (const auto &user : users)
    {
        ids.append(QString::fromLatin1(QUrl::toPercentEncoding(user.key.id)));
    }
    this->get(
        u"/cosmetics/users?platform=" +
            platformName(users.front().key.platform) + u"&ids=" +
            ids.join(u','),
        [this, users, done](const auto &json) {
            auto asked = users;
            std::erase_if(asked, [this](const auto &user) {
                return this->changedUsers_.contains(user.key);
            });
            this->setUserCosmetics(asked, parseUserCosmetics(json));
            done(false, 0s);
        },
        [done](const auto &failure) {
            done(isTemporary(failure.status), failure.retryAfter);
        });
}

void CyexTv::reloadChannels()
{
    std::vector<PlatformId> ids;
    {
        std::shared_lock lock(this->mutex_);
        for (const auto &[id, state] : this->channels_)
        {
            ids.push_back(id);
        }
    }
    for (const auto &id : ids)
    {
        this->enqueueChannel(id);
    }
}

void CyexTv::reloadEverything()
{
    this->reloadGlobalEmotes();
    this->reloadChannels();
    this->requestCatalog();
    this->refreshOwnUsers();
    for (const auto &user : this->watchedUsers())
    {
        this->refreshUser(user);
    }
}

void CyexTv::refreshUser(const LookupUser &user)
{
    if (wantsCosmetics())
    {
        this->cosmeticsQueue_.refresh(user);
    }
    if (getSettings()->enableCyexTvPersonalEmotes)
    {
        this->personalQueue_.refresh(user);
    }
}

void CyexTv::refreshOwnUsers()
{
    for (const auto &user : ownUsers())
    {
        this->refreshUser(user);
    }
}

void CyexTv::watchUser(const LookupUser &user)
{
    if (user.key.id.isEmpty() || !getSettings()->enableCyexTvLiveUpdates)
    {
        return;
    }
    {
        std::unique_lock lock(this->mutex_);
        auto &watched = this->watchedUsers_;
        const auto it = std::ranges::find(watched, user.key, &LookupUser::key);
        if (it != watched.end())
        {
            it->login = user.login;
            std::rotate(it, it + 1, watched.end());
            return;
        }
        if (watched.size() >= MAX_WATCHED_USERS)
        {
            watched.erase(watched.begin());
        }
        watched.push_back(user);
    }
    postToThread(
        [this] {
            if (!this->topicsTimer_.isActive())
            {
                this->topicsTimer_.start();
            }
        },
        this);
}

std::vector<LookupUser> CyexTv::watchedUsers() const
{
    std::shared_lock lock(this->mutex_);
    return this->watchedUsers_;
}

void CyexTv::channelChanged(const PlatformId &id)
{
    this->changedChannels_[id] = true;
    if (!this->changedTimer_.isActive())
    {
        this->changedTimer_.start();
    }
}

void CyexTv::handleEvent(const QString &type, const QJsonObject &data)
{
    // An event is only sent once, even if it's about several of our topics
    const auto topic = data["topic"_L1].toString();
    const auto setId = data["set_id"_L1].toString();
    if (!setId.isEmpty())
    {
        std::shared_lock lock(this->mutex_);
        for (const auto &[id, state] : this->channels_)
        {
            if (state.set.id == setId)
            {
                this->channelChanged(id);
            }
        }
        if (this->global_.id == setId)
        {
            this->globalTimer_.start(CHANGE_DELAY);
        }
    }

    if (const auto channel = parseTopic(topic, u"channel"))
    {
        this->channelChanged(*channel);
    }
    else if (topic == u"global" || topic.startsWith(u"set:"))
    {
        this->globalTimer_.start(CHANGE_DELAY);
    }
    else if (type.startsWith(u"cosmetic."))
    {
        // Several cosmetics are usually changed in a row
        this->catalogTimer_.start(1s);
    }
    else if (const auto id = parseTopic(topic, u"user"))
    {
        const auto own = ownUsers();
        if (std::ranges::find(own, *id, &LookupUser::key) != own.end())
        {
            // The Twitch and Kick accounts could belong together
            this->refreshOwnUsers();
            return;
        }
        const auto users = this->watchedUsers();
        const auto user = std::ranges::find(users, *id, &LookupUser::key);
        if (user == users.end())
        {
            return;
        }
        const auto cosmetics = type == u"user.cosmetics_updated"
                                   ? parseChangedCosmetics(data)
                                   : std::nullopt;
        if (cosmetics)
        {
            this->changeCosmetics(*user, *cosmetics);
        }
        else
        {
            this->refreshUser(*user);
        }
    }
}

void CyexTv::changeCosmetics(const LookupUser &user,
                             const UserCosmetics &cosmetics)
{
    if (!wantsCosmetics())
    {
        return;
    }
    this->changedUsers_[user.key] = true;
    std::unordered_map<QString, UserCosmetics> changed;
    if (cosmetics != UserCosmetics{})
    {
        changed.emplace(user.key.id, cosmetics);
    }
    this->setUserCosmetics(std::span(&user, 1), changed);
    this->findInCatalog(cosmetics);
}

void CyexTv::findInCatalog(const UserCosmetics &cosmetics)
{
    if (this->catalogFailures_ > 0)
    {
        // It's loaded again anyway
        return;
    }
    bool isMissing = false;
    {
        std::shared_lock lock(this->mutex_);
        const auto check = [&](const auto &known, const QString &id) {
            if (!id.isEmpty() && !known.contains(id) &&
                !this->missingCosmetics_.contains(id))
            {
                this->missingCosmetics_.insert(id);
                isMissing = true;
            }
        };
        check(this->catalog_.badges, cosmetics.badgeId);
        check(this->catalog_.paints, cosmetics.paintId);
        check(this->catalog_.fonts, cosmetics.fontId);
    }
    if (isMissing)
    {
        this->catalogTimer_.start(CHANGE_DELAY);
    }
}

std::chrono::milliseconds CyexTv::followFirst()
{
    this->updateTopics();
    return this->events_.flush();
}

void CyexTv::updateTopics()
{
    QSet<QString> topics;
    const auto *settings = getSettings();
    if (settings->enableCyexTvLiveUpdates)
    {
        {
            std::shared_lock lock(this->mutex_);
            if (settings->enableCyexTvGlobalEmotes)
            {
                topics.insert(u"global"_s);
                if (!this->global_.id.isEmpty())
                {
                    topics.insert(u"set:" + this->global_.id);
                }
            }
            if (wantsChannels())
            {
                for (const auto &[id, state] : this->channels_)
                {
                    topics.insert(makeTopic(u"channel", id));
                }
            }
        }
        if (wantsCosmetics())
        {
            topics.insert(u"cosmetics"_s);
        }
        if (wantsCosmetics() || settings->enableCyexTvPersonalEmotes)
        {
            for (const auto &user : ownUsers())
            {
                topics.insert(makeTopic(u"user", user.key));
            }
            for (const auto &user : this->watchedUsers() | std::views::reverse)
            {
                if (topics.size() >= MAX_TOPICS)
                {
                    break;
                }
                topics.insert(makeTopic(u"user", user.key));
            }
        }
    }
    this->events_.setTopics(std::move(topics));
}

void CyexTv::scheduleRelayout()
{
    if (!this->relayoutTimer_.isActive())
    {
        this->relayoutTimer_.start();
    }
}

}  // namespace chatterino
