#include "providers/kick/KickChannel.hpp"

#include "Application.hpp"
#include "common/network/NetworkResult.hpp"
#include "common/QLogging.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/emotes/EmoteController.hpp"
#include "messages/Emote.hpp"
#include "messages/Link.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "messages/MessageElement.hpp"
#include "messages/MessageFlag.hpp"
#include "messages/MessageThread.hpp"
#include "providers/cyextv/CyexTv.hpp"
#include "providers/emoji/Emojis.hpp"
#include "providers/kick/KickAccount.hpp"
#include "providers/kick/KickApi.hpp"
#include "providers/kick/KickChatServer.hpp"
#include "providers/kick/KickLiveUpdates.hpp"
#include "providers/kick/KickMessageBuilder.hpp"
#include "providers/seventv/eventapi/Dispatch.hpp"
#include "providers/seventv/SeventvAPI.hpp"
#include "providers/seventv/SeventvEmotes.hpp"
#include "providers/seventv/SeventvEventAPI.hpp"
#include "providers/twitch/api/Helix.hpp"
#include "providers/twitch/TwitchIrcServer.hpp"
#include "singletons/Settings.hpp"
#include "util/BoostJsonWrap.hpp"
#include "util/FormatTime.hpp"
#include "util/Helpers.hpp"
#include "util/PostToThread.hpp"

#include <algorithm>

using namespace Qt::Literals::StringLiterals;
using namespace std::chrono_literals;

namespace chatterino {

KickChannel::KickChannel(const QString &name)
    : Channel(name.toLower(), Type::Kick)
    , ChannelChatters(static_cast<Channel &>(*this))
    , displayName_(name)
    , slug_(this->getName())
    , channelAvatar_(std::make_shared<ChannelAvatarSource>())
    , seventvEmotes_(std::make_shared<const EmoteMap>())
{
    this->setMentionFlag(MessageElementFlag::KickUsername);

    this->sendWaitTimer_.setInterval(1s);
    this->sendWaitTimer_.setSingleShot(false);
    QObject::connect(&this->sendWaitTimer_, &QTimer::timeout, [this] {
        this->emitSendWait();
    });
}

KickChannel::~KickChannel()
{
    auto *app = tryGetApp();
    if (!app || isAppAboutToQuit())
    {
        return;
    }

    if (auto *kick = app->getKickChatServer())
    {
        if (this->roomID() != 0 && this->channelID() != 0)
        {
            kick->liveUpdates().leaveRoom(this->roomID(), this->channelID());
        }
        kick->unregisterChannel(*this);
    }

    if (auto *cyexTv = app->getCyexTv(); cyexTv && this->userID() != 0)
    {
        cyexTv->leaveChannel(
            {cyextv::Platform::Kick, QString::number(this->userID())});
    }

    if (auto *eventApi = app->getSeventvEventAPI())
    {
        if (this->userID() != 0)
        {
            eventApi->unsubscribeKickChannel(QString::number(this->userID()));
        }
        if (auto *twitch = app->getTwitch())
        {
            twitch->dropSeventvChannel(this->seventvUserID_,
                                       this->seventvEmoteSetID_);
        }
    }
}

void KickChannel::initialize(const UserInit &init)
{
    this->setUserInfo(init);
    this->resolveChannelInfo();
}

std::shared_ptr<KickChannel> KickChannel::sharedFromThis()
{
    return std::static_pointer_cast<KickChannel>(this->shared_from_this());
}

std::weak_ptr<KickChannel> KickChannel::weakFromThis()
{
    return this->sharedFromThis();
}

std::pair<std::shared_ptr<MessageThread>, MessagePtr>
    KickChannel::getOrCreateThread(const QString &messageID)
{
    auto existingIt = this->threads_.find(messageID);
    if (existingIt != this->threads_.end())
    {
        auto existing = existingIt->second.lock();
        if (existing)
        {
            return {existing, existing->root()};
        }
        this->threads_.erase(existingIt);
    }

    auto msg = this->findMessageByID(messageID);
    if (!msg)
    {
        return {nullptr, nullptr};
    }

    if (msg->replyThread)
    {
        return {msg->replyThread, msg};
    }

    auto thread = std::make_shared<MessageThread>(msg);
    this->threads_[messageID] = thread;

    constexpr size_t THREAD_SWEEP_MIN_SIZE = 512;
    constexpr size_t THREAD_SWEEP_INTERVAL = 256;
    if (this->threads_.size() >= THREAD_SWEEP_MIN_SIZE &&
        this->threads_.size() % THREAD_SWEEP_INTERVAL == 0)
    {
        std::erase_if(this->threads_, [](const auto &entry) {
            return entry.second.expired();
        });
    }
    return {thread, msg};
}

void KickChannel::reloadSeventvEmotes(bool manualRefresh)
{
    CancellationToken token(false);
    this->seventvEmoteRequest_ = token;
    if (!getSettings()->enableSevenTVChannelEmotes || this->userID() == 0)
    {
        this->seventvEmotes_.set(EMPTY_EMOTE_MAP);
        this->updateSeventvData({}, {});
        return;
    }

    const bool cacheHit =
        this->seventvUserID_.isEmpty() && this->seventvEmoteSetID_.isEmpty() &&
        this->seventvEmotes()->empty() &&
        readProviderEmotesCache(
            u"kick." % QString::number(this->userID()), "seventv",
            [this](const auto &jsonDoc) {
                const auto json = jsonDoc.object();
                const auto emoteSet = json["emote_set"].toObject();
                const auto parsedEmotes = emoteSet["emotes"].toArray();
                auto emoteMap = seventv::detail::parseEmotes(
                    parsedEmotes, SeventvEmoteSetKind::Channel);
                this->seventvEmotes_.set(
                    std::make_shared<const EmoteMap>(std::move(emoteMap)));
            });

    SeventvEmotes::loadKickChannelEmotes(
        this->weakFromThis(), this->userID(),
        [weak = this->weakFromThis()](EmoteMap &&emotes,
                                      const SeventvEmotes::ChannelInfo &info) {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }

            self->seventvEmotes_.set(
                std::make_shared<const EmoteMap>(std::move(emotes)));
            self->seventvKickConnectionIndex_ = info.twitchConnectionIndex;
            self->updateSeventvData(info.userID, info.emoteSetID);
        },
        manualRefresh, cacheHit, token);
}

std::shared_ptr<const EmoteMap> KickChannel::seventvEmotes() const
{
    return this->seventvEmotes_.get();
}

EmotePtr KickChannel::seventvEmote(const EmoteName &name) const
{
    auto emotes = this->seventvEmotes_.get();

    auto it = emotes->find(name);
    if (it != emotes->end())
    {
        return it->second;
    }
    return nullptr;
}

void KickChannel::addSeventvEmote(
    const seventv::eventapi::EmoteAddDispatch &dispatch)
{
    if (!SeventvEmotes::addEmote(this->seventvEmotes_, dispatch))
    {
        return;
    }

    this->addOrReplaceSeventvAddRemove(true, dispatch.actorName,
                                       dispatch.emoteJson["name"].toString());
}

void KickChannel::updateSeventvEmote(
    const seventv::eventapi::EmoteUpdateDispatch &dispatch)
{
    if (!SeventvEmotes::updateEmote(this->seventvEmotes_, dispatch))
    {
        return;
    }

    auto builder =
        MessageBuilder(liveUpdatesUpdateEmoteMessage, "7TV", dispatch.actorName,
                       dispatch.emoteName, dispatch.oldEmoteName);
    this->addMessage(builder.release(), MessageContext::Original);
}

void KickChannel::removeSeventvEmote(
    const seventv::eventapi::EmoteRemoveDispatch &dispatch)
{
    auto removed = SeventvEmotes::removeEmote(this->seventvEmotes_, dispatch);
    if (!removed)
    {
        return;
    }

    this->addOrReplaceSeventvAddRemove(false, dispatch.actorName,
                                       (*removed)->name.string);
}

void KickChannel::updateSeventvUser(
    const seventv::eventapi::UserConnectionUpdateDispatch &dispatch)
{
    if (dispatch.connectionIndex != this->seventvKickConnectionIndex_)
    {

        return;
    }

    CancellationToken token(false);
    this->seventvEmoteRequest_ = token;
    this->updateSeventvData(this->seventvUserID_, dispatch.emoteSetID);
    SeventvEmotes::getEmoteSet(
        dispatch.emoteSetID,
        [weak = this->weakFromThis(), dispatch, token](EmoteMap &&emotes,
                                                       QString name) {
            postToThread([weak, dispatch, token, emotes = std::move(emotes),
                          name = std::move(name)]() mutable {
                if (auto shared = weak.lock();
                    shared && !token.isCancelled() &&
                    shared->seventvEmoteSetID_ == dispatch.emoteSetID)
                {
                    shared->seventvEmotes_.set(
                        std::make_shared<EmoteMap>(std::move(emotes)));
                    auto builder =
                        MessageBuilder(liveUpdatesUpdateEmoteSetMessage, "7TV",
                                       dispatch.actorName, name);
                    shared->addMessage(builder.release(),
                                       MessageContext::Original);
                }
            });
        },
        [weak = this->weakFromThis(), token,
         emoteSetID = dispatch.emoteSetID](const auto &reason) {
            postToThread([weak, token, emoteSetID, reason]() {
                if (auto shared = weak.lock();
                    shared && !token.isCancelled() &&
                    shared->seventvEmoteSetID_ == emoteSetID)
                {
                    shared->seventvEmotes_.set(EMPTY_EMOTE_MAP);
                    shared->addSystemMessage(
                        QString("Failed updating 7TV emote set (%1).")
                            .arg(reason));
                }
            });
        });
}

const QString &KickChannel::seventvUserID() const
{
    return this->seventvUserID_;
}

const QString &KickChannel::seventvEmoteSetID() const
{
    return this->seventvEmoteSetID_;
}

bool KickChannel::canSendMessage() const
{
    return getApp()->getAccounts()->kick.isLoggedIn();
}

void KickChannel::sendMessage(const QString &message)
{
    this->sendReply(message, {});
}

void KickChannel::sendReply(const QString &message, const QString &replyToId)
{
    if (!getApp()->getAccounts()->kick.isLoggedIn())
    {
        this->addLoginMessage();
        return;
    }

    auto prepared = this->prepareMessage(message);
    if (prepared.isEmpty())
    {
        return;
    }

    if (!this->checkMessageRatelimit())
    {
        return;
    }

    this->updateSevenTVActivity();
    getKickApi()->sendMessage(
        this->userID(), prepared, replyToId,
        [weak = this->weakFromThis()](const auto &res) {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }
            if (res)
            {
                if (self->roomModes_.slowModeDuration)
                {
                    self->setSendWait(*self->roomModes_.slowModeDuration);
                }
                return;
            }
            if (self)
            {
                self->addSystemMessage(u"Failed to send message: " %
                                       res.error());
            }
        });
}

void KickChannel::deleteMessage(const QString &messageID)
{
    getKickApi()->deleteChatMessage(
        messageID, [weak = this->weakFromThis()](const auto &res) {
            auto self = weak.lock();
            if (!self || res)
            {
                return;
            }
            self->addSystemMessage(u"Failed to delete message: " % res.error());
        });
}

bool KickChannel::isMod() const
{
    return this->isMod_;
}

void KickChannel::setMod(bool mod)
{
    if (this->isMod_ == mod)
    {
        return;
    }
    this->isMod_ = mod;
    this->userStateChanged.invoke();
}

bool KickChannel::isVip() const
{
    return this->isVip_;
}

void KickChannel::setVip(bool vip)
{
    if (this->isVip_ == vip)
    {
        return;
    }
    this->isVip_ = vip;
    this->userStateChanged.invoke();
}

bool KickChannel::isBroadcaster() const
{
    return this->userID() == getApp()->getAccounts()->kick.current()->userID();
}

bool KickChannel::hasModRights() const
{
    return this->isMod() || this->isBroadcaster();
}

bool KickChannel::hasHighRateLimit() const
{
    return this->hasModRights() || this->isVip();
}

bool KickChannel::isLive() const
{
    return this->streamData_.isLive;
}

bool KickChannel::updateLiveStatus(bool live, const QString &title)
{
    const bool titleChanged = this->streamData_.title != title;
    const bool liveChanged = this->streamData_.isLive != live;
    this->streamData_.title = title;
    if (liveChanged)
    {
        this->streamData_.isLive = live;

        if (this->streamData_.isLive)
        {
            this->addMessage(
                MessageBuilder::makeLiveMessage(
                    HelixMinimalUser{
                        .id = QString::number(this->userID()),
                        .login = this->getName(),
                        .displayName = this->getDisplayName(),
                    },
                    title,
                    {MessageFlag::System,
                     MessageFlag::DoNotTriggerNotification}),
                MessageContext::Original);
        }
        else
        {
            this->addMessage(
                MessageBuilder::makeOfflineSystemMessage(HelixMinimalUser{
                    .id = QString::number(this->userID()),
                    .login = this->getName(),
                    .displayName = this->getDisplayName(),
                }),
                MessageContext::Original);
        }
        this->liveStatusChanged.invoke();
    }
    if (titleChanged || liveChanged)
    {
        this->streamDataChanged.invoke();
    }
    return liveChanged;
}

void KickChannel::updateStreamData(const KickChannelInfo &info)
{
    assert(info.userID == this->userID());
    bool changed = this->updateLiveStatus(info.stream.isLive, info.streamTitle);
    if (this->streamData_.category != info.category.name)
    {
        changed = true;
        this->streamData_.category = info.category.name;
    }

    if (this->streamData_.isLive)
    {
        changed = true;
        this->streamData_.thumbnailUrl = info.stream.thumbnailUrl;
        this->streamData_.viewerCount = info.stream.viewerCount;
        auto uptimeMinutes =
            info.stream.startTime.secsTo(QDateTime::currentDateTime()) / 60;
        this->streamData_.uptime = QString::number(uptimeMinutes / 60) % u"h " %
                                   QString::number(uptimeMinutes % 60) % u"m";
    }

    if (changed)
    {
        this->streamDataChanged.invoke();
    }
}

const KickChannel::StreamData &KickChannel::streamData() const
{
    return this->streamData_;
}

const KickChannel::RoomModes &KickChannel::roomModes() const
{
    return this->roomModes_;
}

void KickChannel::updateRoomModes(const RoomModes &modes)
{
    if (modes == this->roomModes_)
    {
        return;
    }

    this->roomModes_ = modes;
    this->roomModesChanged.invoke();

    if (!modes.slowModeDuration || *modes.slowModeDuration == 0s)
    {
        this->setSendWait(0s);
    }
}

void KickChannel::setSendWait(std::chrono::seconds waitTime)
{
    if (waitTime <= 0s)
    {
        if (this->sendWaitEnd_)
        {
            this->sendWaitEnd_ = std::nullopt;
            this->emitSendWait();
        }
        return;
    }

    this->sendWaitEnd_ = std::chrono::steady_clock::now() + waitTime;
    if (!this->sendWaitTimer_.isActive())
    {
        this->sendWaitTimer_.start();
        this->emitSendWait();
    }
}

EmotePtr KickChannel::getSubBadge(unsigned months)
{
    auto cIt = this->subBadges_.find(months);
    if (cIt != this->subBadges_.end())
    {
        return cIt->second;
    }
    auto baseIt = this->subBadgeImages_.upper_bound(months);
    if (baseIt == this->subBadgeImages_.begin())
    {
        return {};
    }
    --baseIt;

    const auto name = months == 1 ? u"Subscriber for 1 month"_s
                                 : u"Subscriber for %1 months"_s.arg(months);
    auto emote = std::make_shared<const Emote>(Emote{
        .name = {name},
        .images = ImageSet{baseIt->second},
        .tooltip = Tooltip{name},
    });
    if (this->subBadges_.size() >= 512)
    {
        this->subBadges_.clear();
    }
    this->subBadges_.emplace(months, emote);
    return emote;
}

void KickChannel::messageRemovedFromStart(const MessagePtr &msg)
{
    if (msg->replyThread)
    {
        if (msg->replyThread->liveCount(msg) == 0)
        {
            this->threads_.erase(msg->replyThread->rootId());
        }
    }
}

void KickChannel::resolveChannelInfo()
{
    auto weak = this->weakFromThis();
    KickApi::privateChannelInfo(
        this->getName(),
        [weak](const ExpectedStr<KickPrivateChannelInfo> &res) {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }

            if (!res)
            {
                qCWarning(chatterinoKick)
                    << *self
                    << "Failed to resolve channel info:" << res.error();
                self->addSystemMessage(u"Failed to resolve channel info: "_s %
                                       res.error());
                return;
            }

            self->initSubBadges(res->subBadges);
            self->slug_ = res->slug;
            self->channelAvatar_->setAvatarUrl(
                res->user.profilePictureURL.value_or(QString{}));
            self->setUserInfo(UserInit{
                .roomID = res->chatroom.roomID,
                .userID = res->user.userID,
                .channelID = res->channelID,
            });
            auto oldDisplayName =
                std::exchange(self->displayName_, res->user.username);
            if (oldDisplayName != self->displayName_)
            {
                self->displayNameChanged.invoke();
            }
            if (res->isLive)
            {
                self->updateLiveStatus(*res->isLive, res->streamTitle);
            }

            self->updateRoomModes(RoomModes{
                .subscribersMode = res->chatroom.subscribersMode,
                .emotesMode = res->chatroom.emotesMode,
                .slowModeDuration = res->chatroom.slowModeDuration,
                .followersModeDuration = res->chatroom.followersModeDuration,
            });
            self->loadChannelHistory();
        });
}

void KickChannel::setUserInfo(UserInit init)
{
    auto oldUserID = std::exchange(this->userID_, init.userID);
    auto oldChannelID = std::exchange(this->channelID_, init.channelID);
    auto oldRoomID = std::exchange(this->roomID_, init.roomID);

    if (auto *cyexTv = getApp()->getCyexTv();
        cyexTv && oldUserID != this->userID())
    {
        cyexTv->leaveChannel(
            {cyextv::Platform::Kick, QString::number(oldUserID)});
        if (this->userID() != 0)
        {
            cyexTv->joinChannel(
                {cyextv::Platform::Kick, QString::number(this->userID())},
                this->weak_from_this());
        }
    }

    if (oldChannelID != this->channelID() || oldRoomID != this->roomID())
    {
        if (oldChannelID != 0 || oldRoomID != 0)
        {
            qCWarning(chatterinoKick)
                << *this << "Unexpected room/channel ID change - oldChannelID:"
                << oldChannelID << "channelID:" << this->channelID()
                << "oldRoomID:" << oldRoomID << "roomID:" << this->roomID();
            return;
        }

        auto *srv = getApp()->getKickChatServer();
        srv->registerRoomID(this->roomID(), this->channelID(),
                            this->weakFromThis());
        srv->liveUpdates().joinRoom(this->roomID(), this->channelID());
    }

    if (oldUserID != this->userID())
    {
        this->reloadSeventvEmotes(false);
        this->userIDChanged.invoke();
    }
}

size_t KickChannel::maxBurstMessages() const
{

    if (this->hasHighRateLimit())
    {
        return 20;
    }
    return 5;
}

std::chrono::milliseconds KickChannel::minMessageOffset() const
{

    if (this->hasHighRateLimit())
    {
        return 50ms;
    }
    if (this->roomModes().slowModeDuration)
    {
        return 500ms;
    }
    return 100ms;
}

bool KickChannel::checkMessageRatelimit()
{
    auto now = std::chrono::steady_clock::now();
    auto &timestamps = this->lastMessageTimestamps_;

    const auto cooldown = 5s;

    if (!timestamps.empty() &&
        timestamps.back() + this->minMessageOffset() > now)
    {
        if (this->lastMessageSpeedErrorTs_ + 30s < now)
        {
            this->addSystemMessage(u"You are sending messages too quickly."_s);
            this->lastMessageSpeedErrorTs_ = now;
        }
        return false;
    }

    while (!timestamps.empty() && timestamps.front() + cooldown < now)
    {
        timestamps.pop();
    }

    if (timestamps.size() >= this->maxBurstMessages())
    {
        if (this->lastMessageAmountErrorTs_ + 30s < now)
        {
            this->addSystemMessage(u"You are sending too many messages."_s);

            this->lastMessageAmountErrorTs_ = now;
        }
        return false;
    }

    timestamps.push(now);
    return true;
}

QString KickChannel::prepareMessage(const QString &message) const
{
    const QString baseMessage = getApp()
                                    ->getEmotes()
                                    ->getEmojis()
                                    ->replaceShortCodes(message)
                                    .simplified();

    auto globalEmotes = getApp()->getKickChatServer()->globalEmotes();
    QString outMessage;
    const QChar *lastEnd = nullptr;
    for (QStringView word : baseMessage.tokenize(u' '))
    {
        EmoteName emote{word.toString()};
        auto it = globalEmotes->find(emote);
        if (it == globalEmotes->end())
        {
            continue;
        }

        if (lastEnd)
        {
            outMessage += QStringView(lastEnd, word.begin());
        }
        else if (word.begin() != baseMessage.begin())
        {
            outMessage += QStringView(baseMessage.begin(), word.begin());
        }

        lastEnd = word.end();
        outMessage += QStringLiteral("[emote:");
        outMessage += it->second->id.string;
        outMessage += ':';
        outMessage += it->second->name.string;
        outMessage += ']';
    }

    if (lastEnd)
    {
        outMessage += QStringView(lastEnd, baseMessage.end());
    }
    else
    {

        outMessage = baseMessage;
    }
    return outMessage;
}

void KickChannel::updateSevenTVActivity()
{
    const auto currentSeventvUserID =
        getApp()->getAccounts()->kick.current()->seventvUserID();
    if (currentSeventvUserID.isEmpty())
    {
        return;
    }

    if (!getSettings()->enableSevenTVEventAPI ||
        !getSettings()->sendSevenTVActivity)
    {
        return;
    }

    if (this->nextSeventvActivity_.isValid() &&
        QDateTime::currentDateTimeUtc() < this->nextSeventvActivity_)
    {
        return;
    }

    this->nextSeventvActivity_ = QDateTime::currentDateTimeUtc().addSecs(300);

    qCDebug(chatterinoSeventv) << "Sending activity in" << this->getName();

    getApp()->getSeventvAPI()->updateKickPresence(
        this->userID(), currentSeventvUserID,
        [weak = this->weakFromThis()]() {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }
            self->nextSeventvActivity_ =
                QDateTime::currentDateTimeUtc().addSecs(60);
        },
        [](const auto &result) {
            qCDebug(chatterinoSeventv)
                << "Failed to update 7TV activity:" << result.formatError();
        });
}

void KickChannel::addLoginMessage()
{
    auto builder = MessageBuilder();
    builder->flags.set(MessageFlag::System);
    builder->flags.set(MessageFlag::DoNotTriggerNotification);

    builder.emplace<TimestampElement>();
    builder.emplace<TextElement>(
        u"You need to log in to send messages. You can link your "_s
        "Kick account",
        MessageElementFlag::Text, MessageColor::System);
    builder
        .emplace<TextElement>(u"in the settings."_s, MessageElementFlag::Text,
                              MessageColor::Link)
        ->setLink({Link::OpenAccountsPage, {}});

    this->addMessage(builder.release(), MessageContext::Original);
}

void KickChannel::updateSeventvData(const QString &newUserID,
                                    const QString &newEmoteSetID)
{
    if (this->seventvUserID_ == newUserID &&
        this->seventvEmoteSetID_ == newEmoteSetID)
    {
        return;
    }

    const auto oldUserID = makeConditionedOptional(
        !this->seventvUserID_.isEmpty() && this->seventvUserID_ != newUserID,
        this->seventvUserID_);
    const auto oldEmoteSetID =
        makeConditionedOptional(!this->seventvEmoteSetID_.isEmpty() &&
                                    this->seventvEmoteSetID_ != newEmoteSetID,
                                this->seventvEmoteSetID_);

    this->seventvUserID_ = newUserID;
    this->seventvEmoteSetID_ = newEmoteSetID;
    runInGuiThread([weak = this->weakFromThis(), oldUserID, oldEmoteSetID]() {
        auto self = weak.lock();
        auto *app = tryGetApp();
        if (!self || !app || isAppAboutToQuit())
        {
            return;
        }
        if (auto *eventApi = app->getSeventvEventAPI())
        {
            eventApi->subscribeUser(self->seventvUserID_,
                                    self->seventvEmoteSetID_);

            if (oldUserID || oldEmoteSetID)
            {
                if (auto *twitch = app->getTwitch())
                {
                    twitch->dropSeventvChannel(
                        oldUserID.value_or(QString()),
                        oldEmoteSetID.value_or(QString()));
                }
            }
        }
    });
}

void KickChannel::addOrReplaceSeventvAddRemove(bool isEmoteAdd,
                                               const QString &actor,
                                               const QString &emoteName)
{
    if (this->tryReplaceLastSeventvAddOrRemove(
            isEmoteAdd ? MessageFlag::LiveUpdatesAdd
                       : MessageFlag::LiveUpdatesRemove,
            actor, emoteName))
    {
        return;
    }

    this->lastSeventvEmoteNames_ = {emoteName};

    MessagePtr msg;
    if (isEmoteAdd)
    {
        msg = MessageBuilder(liveUpdatesAddEmoteMessage, "7TV", actor,
                             this->lastSeventvEmoteNames_,
                             QDateTime::currentDateTime())
                  .release();
    }
    else
    {
        msg = MessageBuilder(liveUpdatesRemoveEmoteMessage, "7TV", actor,
                             this->lastSeventvEmoteNames_,
                             QDateTime::currentDateTime())
                  .release();
    }
    this->lastSeventvMessage_ = msg;
    this->lastSeventvEmoteActor_ = actor;
    this->addMessage(msg, MessageContext::Original);
}

bool KickChannel::tryReplaceLastSeventvAddOrRemove(MessageFlag op,
                                                   const QString &actor,
                                                   const QString &emoteName)
{
    auto now = QDateTime::currentDateTime();
    auto last = this->lastSeventvMessage_.lock();
    if (!last || !last->flags.has(op) ||
        last->serverReceivedTime < now.addSecs(-5) || last->loginName != actor)
    {
        return false;
    }

    this->lastSeventvEmoteNames_.push_back(emoteName);

    auto makeReplacement = [&](MessageFlag op) -> MessageBuilder {
        if (op == MessageFlag::LiveUpdatesAdd)
        {
            return {
                liveUpdatesAddEmoteMessage,
                "7TV",
                last->loginName,
                this->lastSeventvEmoteNames_,
                now,
            };
        }

        return {
            liveUpdatesRemoveEmoteMessage,
            "7TV",
            last->loginName,
            this->lastSeventvEmoteNames_,
            now,
        };
    };

    auto replacement = makeReplacement(op);

    replacement->flags = last->flags;

    auto msg = replacement.release();
    this->lastSeventvMessage_ = msg;
    this->replaceMessage(last, msg);

    return true;
}

void KickChannel::emitSendWait()
{
    auto now = std::chrono::steady_clock::now();
    std::chrono::seconds remaining = 0s;
    if (this->sendWaitEnd_)
    {
        remaining = std::chrono::duration_cast<std::chrono::seconds>(
            *this->sendWaitEnd_ - now);
    }
    if (remaining <= 0s)
    {
        this->sendWaitTimer_.stop();
        this->sendWaitUpdate.invoke({});
    }
    else
    {
        this->sendWaitUpdate.invoke(formatTime(remaining, 2));
    }
}

void KickChannel::initSubBadges(
    std::span<const KickPrivateChannelSubBadge> infos)
{
    this->subBadges_.clear();
    this->subBadgeImages_.clear();
    for (const auto &info : infos)
    {
        this->subBadgeImages_.emplace(
            info.months, Image::fromAutoscaledUrl({info.badgeImageUrl}, 18));
    }
}

void KickChannel::loadChannelHistory()
{
    if (!getSettings()->loadTwitchMessageHistoryOnConnect)
    {
        return;
    }
    KickApi::privateChannelHistory(
        this->channelID_, [weak = this->weakFromThis()](const auto &res) {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }
            if (!res)
            {
                qCWarning(chatterinoKick)
                    << *self << "Failed to load channel history" << res.error();
                return;
            }
            BoostJsonObject obj(*res);
            std::vector<MessagePtr> messages;
            auto arr = obj["data"]["messages"].toArray();
            if (arr.empty())
            {
                return;
            }
            for (auto i = static_cast<qsizetype>(arr.size() - 1); i >= 0; --i)
            {
                auto msg = arr.at(static_cast<size_t>(i));
                if (msg["type"].toStringView() != "message")
                {
                    continue;
                }
                auto [ptr, highlight] = KickMessageBuilder::makeChatMessage(
                    self.get(), msg.toObject());
                messages.emplace_back(std::move(ptr));
            }

            if (getSettings()->loadTwitchMessageHistoryOnConnect)
            {
                self->fillInMissingMessages(messages);
            }
        });
}

QDebug operator<<(QDebug dbg, const KickChannel &chan)
{
    QDebugStateSaver s(dbg);
    dbg.nospace().noquote() << "[KickChannel " << chan.getName() << ']';
    return dbg;
}

}
