#include "providers/twitch/TwitchIrcServer.hpp"

#include "Application.hpp"
#include "common/Channel.hpp"
#include "common/Common.hpp"
#include "common/Env.hpp"
#include "common/Literals.hpp"
#include "common/QLogging.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "providers/bttv/BttvEmotes.hpp"
#include "providers/bttv/BttvLiveUpdates.hpp"
#include "providers/bttv/liveupdates/BttvLiveUpdateMessages.hpp"
#include "providers/ffz/FfzEmotes.hpp"
#include "providers/irc/IrcConnection2.hpp"
#include "providers/kick/KickChatServer.hpp"
#include "providers/moltorino/MoltorinoSupporterBadges.hpp"
#include "providers/seventv/eventapi/Dispatch.hpp"
#include "providers/seventv/SeventvEmotes.hpp"
#include "providers/seventv/SeventvEventAPI.hpp"
#include "providers/seventv/SeventvPersonalEmotes.hpp"
#include "providers/twitch/ActivityChannel.hpp"
#include "providers/twitch/api/Helix.hpp"
#include "providers/twitch/IrcMessageHandler.hpp"
#include "providers/twitch/PubSubManager.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "providers/twitch/TwitchCommon.hpp"
#include "providers/twitch/TwitchHelpers.hpp"
#include "singletons/Settings.hpp"
#include "singletons/WindowManager.hpp"
#include "util/PostToThread.hpp"
#include "util/RatelimitBucket.hpp"
#include "util/Twitch.hpp"

#include <IrcCommand>
#include <IrcMessage>
#include <pajlada/signals/signal.hpp>
#include <pajlada/signals/signalholder.hpp>
#include <QCoreApplication>
#include <QMetaEnum>
#include <QRandomGenerator>
#include <QSet>
#include <QTimer>

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>

using namespace std::chrono_literals;

namespace {

constexpr int JOIN_RATELIMIT_BUDGET = 18;
constexpr int JOIN_RATELIMIT_COOLDOWN = 12500;
constexpr int JOIN_CONFIRMATION_TIMEOUT = 15000;
constexpr int JOIN_MAX_ATTEMPTS = 3;

using namespace chatterino;

bool isWarningAcknowledgeNotice(const QString &text)
{
    return text.startsWith(
               "You received a Warning from a moderator in this channel.",
               Qt::CaseInsensitive) ||
           text.contains("Acknowledge the Warning at",
                         Qt::CaseInsensitive);
}

thread_local bool preferAnonymousTwitchChannels = false;
thread_local ChannelPtr receivingChannel;

class ScopedAnonymousTwitchLookup
{
public:
    explicit ScopedAnonymousTwitchLookup(bool enabled, ChannelPtr channel = {})
        : previous_(preferAnonymousTwitchChannels)
        , previousChannel_(std::move(receivingChannel))
    {
        preferAnonymousTwitchChannels = enabled;
        receivingChannel = std::move(channel);
    }

    ~ScopedAnonymousTwitchLookup()
    {
        preferAnonymousTwitchChannels = this->previous_;
        receivingChannel = std::move(this->previousChannel_);
    }

private:
    bool previous_;
    ChannelPtr previousChannel_;
};

QStringList makeIrcTags(QStringList tags = {})
{
    if (getSettings()->spoofIrcMessagesAsWeb)
    {
        tags.prepend(QStringLiteral("client-nonce=") + makeTwitchClientNonce());
    }

    return tags;
}

QString makePrivmsg(const QString &channelName, const QString &message,
                    QStringList tags = {})
{
    QString prefix;
    if (!tags.isEmpty())
    {
        prefix =
            QStringLiteral("@") + tags.join(QLatin1Char(';')) +
            QStringLiteral(" ");
    }

    return prefix + QStringLiteral("PRIVMSG #") + channelName +
           QStringLiteral(" :") + message;
}

void sendHelixMessage(const std::shared_ptr<TwitchChannel> &channel,
                      const QString &message, const QString &replyParentId = {})
{
    auto broadcasterID = channel->roomId();
    if (broadcasterID.isEmpty())
    {
        channel->addSystemMessage(
            "Sending messages in this channel isn't possible.");
        return;
    }

    getHelix()->sendChatMessage(
        {
            .broadcasterID = broadcasterID,
            .senderID =
                getApp()->getAccounts()->twitch.getCurrent()->getUserId(),
            .message = message,
            .replyParentMessageID = replyParentId,
        },
        [weak = std::weak_ptr(channel)](const auto &res) {
            auto chan = weak.lock();
            if (!chan)
            {
                return;
            }

            if (res.isSent)
            {
                return;
            }

            if (res.dropReason)
            {
                if (isWarningAcknowledgeNotice(res.dropReason->message))
                {
                    chan->handleChatWarningNotice();
                    return;
                }

                chan->addSystemMessage(res.dropReason->message);
            }
            else
            {
                chan->addSystemMessage("Your message was not sent.");
            }
        },
        [weak = std::weak_ptr(channel)](auto error, auto message) {
            auto chan = weak.lock();
            if (!chan)
            {
                return;
            }

            if (message.isEmpty())
            {
                message = "(empty message)";
            }

            using Error = decltype(error);

            auto errorMessage = [&]() -> QString {
                switch (error)
                {
                    case Error::MissingText:
                        return "You can't send an empty message.";
                    case Error::BadRequest:
                        return "Failed to send message: " + message;
                    case Error::Forbidden:
                        return "You are not allowed to send messages in this "
                               "channel.";
                    case Error::MessageTooLarge:
                        return "Your message was too long.";
                    case Error::UserMissingScope:
                        return "Missing required scope. Re-login with your "
                               "account and try again.";
                    case Error::Forwarded:
                        return message;
                    case Error::Unknown:
                    default:
                        return "Unknown error: " + message;
                }
            }();
            if (isWarningAcknowledgeNotice(errorMessage))
            {
                chan->handleChatWarningNotice();
                return;
            }

            chan->addSystemMessage(errorMessage);
        });
}

}

namespace chatterino {

using namespace literals;

TwitchIrcServer::TwitchIrcServer()
    : whispersChannel(new Channel("/whispers", Channel::Type::TwitchWhispers))
    , mentionsChannel(new Channel("/mentions", Channel::Type::TwitchMentions))
    , liveChannel(new Channel("/live", Channel::Type::TwitchLive))
    , automodChannel(new Channel("/automod", Channel::Type::TwitchAutomod))
    , watchingChannel(Channel::getEmpty(), Channel::Type::TwitchWatching)
    , readConnectionMode_(getSettings()->twitchReadConnectionMode.getEnum())
{

    this->writeConnection_.reset(new IrcConnection);
    this->writeConnection_->moveToThread(
        QCoreApplication::instance()->thread());

    auto actuallyJoin = [&](QString message) {
        const auto channel = std::dynamic_pointer_cast<TwitchChannel>(
            this->channels.value(message).lock());
        if (!channel || (this->usesAnonymousReads(*channel) &&
                         !this->accountReconnects_.contains(message)))
        {
            return;
        }
        this->readConnection_->sendRaw("JOIN #" + message);
        this->sentJoin(message, false);
    };
    this->joinBucket_.reset(new RatelimitBucket(
        JOIN_RATELIMIT_BUDGET, JOIN_RATELIMIT_COOLDOWN, actuallyJoin, this));

    this->joinRetryTimer_.setSingleShot(true);
    QObject::connect(&this->joinRetryTimer_, &QTimer::timeout, this, [this] {
        this->retryUnconfirmedJoins(false);
    });
    this->anonymousJoinRetryTimer_.setSingleShot(true);
    QObject::connect(&this->anonymousJoinRetryTimer_, &QTimer::timeout, this,
                     [this] {
                         this->retryUnconfirmedJoins(true);
                     });

    QObject::connect(this->writeConnection_.get(),
                     &Communi::IrcConnection::messageReceived, this,
                     [this](auto msg) {
                         this->writeConnectionMessageReceived(msg);
                     });
    QObject::connect(this->writeConnection_.get(),
                     &Communi::IrcConnection::connected, this, [this] {
                         this->onWriteConnected(this->writeConnection_.get());
                     });
    this->signalHolder.managedConnect(
        this->writeConnection_->connectionLost, [this](bool timeout) {
            qCDebug(chatterinoIrc)
                << "Write connection reconnect requested. Timeout:" << timeout;
            this->writeConnection_->smartReconnect();
        });

    this->readConnection_.reset(new IrcConnection);
    this->readConnection_->moveToThread(QCoreApplication::instance()->thread());

    QObject::connect(this->readConnection_.get(),
                     &Communi::IrcConnection::messageReceived, this,
                     [this](auto msg) {
                         this->readConnectionMessageReceived(msg);
                     });
    QObject::connect(this->readConnection_.get(),
                     &Communi::IrcConnection::privateMessageReceived, this,
                     [this](auto msg) {
                         this->privateMessageReceived(msg);
                     });
    QObject::connect(this->readConnection_.get(),
                     &Communi::IrcConnection::connected, this, [this] {
                         this->onReadConnected(this->readConnection_.get());
                     });
    QObject::connect(this->readConnection_.get(),
                     &Communi::IrcConnection::disconnected, this, [this] {
                         this->onDisconnected();
                     });
    this->signalHolder.managedConnect(
        this->readConnection_->connectionLost, [this](bool timeout) {
            qCDebug(chatterinoIrc)
                << "Read connection reconnect requested. Timeout:" << timeout;
            if (timeout)
            {

                this->addGlobalConnectionNotice(
                    "Server connection timed out, reconnecting");
            }
            this->readConnection_->smartReconnect();
        });
    this->signalHolder.managedConnect(this->readConnection_->heartbeat, [this] {
        this->markChannelsConnected();
    });

    this->anonymousReadConnection_.reset(new IrcConnection);
    this->configureAnonymousConnection(this->anonymousReadConnection_.get());

    getSettings()->connectAnonymouslyWhenBanned.connect(
        [this](bool enabled) {
            if (enabled)
            {
                return;
            }
            for (const auto &channel : this->readChannels(true))
            {
                auto twitchChannel =
                    std::static_pointer_cast<TwitchChannel>(channel);
                if (twitchChannel->anonymousFallback_)
                {
                    this->reconnectChannel(twitchChannel);
                }
            }
        },
        this->signalHolder, false);
}

void TwitchIrcServer::initialize()
{
    this->signalHolder.managedConnect(
        getApp()->getAccounts()->twitch.currentUserChanged, [this]() {
            this->moderatedChannels_.clear();
            this->moderatedChannelsToken_ = CancellationToken{};
            this->clearAnonymousFallbacks();
            postToThread([this] {
                if (this->readConnectionMode_ ==
                    TwitchReadConnectionMode::Authenticated)
                {
                    this->connect();
                }
                else
                {
                    this->writeConnection_->close();
                    this->initializeConnection(this->writeConnection_.get(),
                                               ConnectionType::Write);
                    this->refreshModeratedChannels();
                }
            });
        });

    this->signalHolder.managedConnect(
        getApp()->getTwitchPubSub()->pointReward.redeemed, [this](auto &data) {
            QString channelId = data.value("channel_id").toString();
            if (channelId.isEmpty())
            {
                qCDebug(chatterinoApp)
                    << "Couldn't find channel id of point reward";
                return;
            }

            auto chan = this->getChannelOrEmptyByID(channelId);

            auto reward = ChannelPointReward(data);

            postToThread([chan, reward] {
                if (isAppAboutToQuit())
                {
                    return;
                }

                if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
                {
                    channel->addChannelPointReward(reward);
                }
            });
        });

    this->signalHolder.managedConnect(
        getApp()->getTwitchPubSub()->pinnedChat.updated, [this](auto &data) {
            if (!getSettings()->enablePinnedMessages)
            {
                return;
            }
            QString topic = data.value("topic").toString();

            if (!topic.startsWith("pinned-chat-updates-v1.")) {
                return;
            }
            QString channelId = topic.mid(23);
            if (channelId.isEmpty()) {
                return;
            }

            auto chan = this->getChannelOrEmptyByID(channelId);

            postToThread([chan, data] {
                if (isAppAboutToQuit())
                {
                    return;
                }

                if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
                {
                    channel->handlePinnedChatUpdate(data);
                }
            });
        });

    this->signalHolder.managedConnect(
        getApp()->getTwitchPubSub()->prediction.updated,
        [this](const auto &data) {
            QString topic = data.value("topic").toString();

            if (!topic.startsWith("predictions-channel-v1."))
            {
                return;
            }
            QString channelId = topic.mid(23);
            if (channelId.isEmpty())
            {
                return;
            }

            auto chan = this->getChannelOrEmptyByID(channelId);

            postToThread([chan, data] {
                if (isAppAboutToQuit())
                {
                    return;
                }

                if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
                {
                    channel->handlePredictionUpdate(data);
                }
            });
        });

    this->signalHolder.managedConnect(
        getApp()->getTwitchPubSub()->chatWarning.updated,
        [this](const auto &payload) {
            const auto data = payload.value("data").toObject();
            const auto channelId = data.value("channel_id").toString();
            if (channelId.isEmpty())
            {
                qCDebug(chatterinoApp)
                    << "Couldn't find channel id of chat warning";
                return;
            }

            auto chan = this->getChannelOrEmptyByID(channelId);

            postToThread([chan, payload] {
                if (isAppAboutToQuit())
                {
                    return;
                }

                if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
                {
                    channel->handleChatWarningPubSub(payload);
                }
            });
        });

    getSettings()->enableBTTVChannelEmotes.connect(
        [this] {
            this->reloadAllBTTVChannelEmotes();
        },
        this->signalHolder, false);
    getSettings()->enableFFZChannelEmotes.connect(
        [this] {
            this->reloadAllFFZChannelEmotes();
        },
        this->signalHolder, false);
    getSettings()->enableSevenTVChannelEmotes.connect(
        [this] {
            this->reloadAllSevenTVChannelEmotes();
        },
        this->signalHolder, false);
}

void TwitchIrcServer::aboutToQuit()
{
    this->signalHolder.clear();

    this->clearJoinAttempts(false);
    this->clearJoinAttempts(true);

    this->channels.clear();
    this->anonymousChannels.clear();
}

void TwitchIrcServer::initializeConnection(IrcConnection *connection,
                                           ConnectionType type)
{
    std::shared_ptr<TwitchAccount> account =
        getApp()->getAccounts()->twitch.getCurrent();

    const bool anonymous = type == ConnectionType::AnonymousRead;

    qCDebug(chatterinoTwitch)
        << "logging in as"
        << (anonymous ? QStringLiteral("anonymous") : account->getUserName());

    QStringList caps{"twitch.tv/tags", "twitch.tv/commands"};
    if (type != ConnectionType::Write)
    {
        caps.push_back("twitch.tv/membership");
    }

    connection->network()->setSkipCapabilityValidation(true);
    connection->network()->setRequestedCapabilities(caps);

    QString username = account->getUserName();
    QString oauthToken = account->getOAuthToken();

    if (anonymous)
    {
        username = QStringLiteral("justinfan%1").arg(
            QRandomGenerator::global()->bounded(100000, 1000000));
    }

    if (!anonymous && !oauthToken.startsWith("oauth:"))
    {
        oauthToken.prepend("oauth:");
    }

    connection->setUserName(username);
    connection->setNickName(username);
    connection->setRealName(username);

    if (!anonymous && !account->isAnon())
    {
        connection->setPassword(oauthToken);
    }

    if (anonymous || account->isAnon())
    {
        connection->setPassword({});
    }

    connection->setHost(Env::get().twitchServerHost);
    connection->setPort(Env::get().twitchServerPort);
    connection->setSecure(Env::get().twitchServerSecure);

    connection->open();
}

std::shared_ptr<Channel> TwitchIrcServer::createChannel(
    const QString &channelName, bool anonymous)
{
    auto channel = std::make_shared<TwitchChannel>(channelName, anonymous);
    channel->initialize();

    std::ignore = channel->sendMessageSignal.connect(
        [this, channel = std::weak_ptr(channel)](auto &msg, bool &sent) {
            auto c = channel.lock();
            if (!c)
            {
                return;
            }
            this->onMessageSendRequested(c, msg, sent);
        });
    std::ignore = channel->sendReplySignal.connect(
        [this, channel = std::weak_ptr(channel)](auto &msg, auto &replyId,
                                                 bool &sent) {
            auto c = channel.lock();
            if (!c)
            {
                return;
            }
            this->onReplySendRequested(c, msg, replyId, sent);
        });

    return channel;
}

QVarLengthArray<ChannelPtr, 2> TwitchIrcServer::readChannels(
    bool anonymous, const QString &name)
{
    std::lock_guard lock(this->channelMutex);
    QVarLengthArray<ChannelPtr, 2> result;
    auto append = [&](const std::weak_ptr<Channel> &weak) {
        auto channel = weak.lock();
        auto *tc = dynamic_cast<TwitchChannel *>(channel.get());
        if (tc && this->usesAnonymousReads(*tc) == anonymous)
        {
            result.push_back(std::move(channel));
        }
    };
    for (const auto *map : {&this->channels, &this->anonymousChannels})
    {
        if (name.isEmpty())
        {
            for (const auto &weak : *map)
            {
                append(weak);
            }
        }
        else
        {
            append(map->value(cleanChannelName(name)));
        }
    }
    return result;
}

void TwitchIrcServer::handleReadBlock(Communi::IrcMessage *message)
{
    if (!getSettings()->connectAnonymouslyWhenBanned ||
        message->tags().has("historical"))
    {
        return;
    }
    auto account = getApp()->getAccounts()->twitch.getCurrent();
    if (account->isAnon())
    {
        return;
    }
    auto tags = message->tags();
    const auto notice = tags.getOrEmpty("msg-id");
    const bool bannedNotice =
        message->command() == "NOTICE" &&
        (notice == "msg_banned" || notice == "msg_channel_blocked");
    const auto targetId = tags.getOrEmpty("target-user-id");
    const bool selfBan =
        message->command() == "CLEARCHAT" && !tags.has("ban-duration") &&
        (!targetId.isEmpty()
             ? targetId == account->getUserId()
             : message->parameter(1).compare(account->getUserName(),
                                             Qt::CaseInsensitive) == 0);
    QString name;
    if ((!bannedNotice && !selfBan) || !message->parameter(0).startsWith('#') ||
        !trimChannelName(message->parameter(0), name))
    {
        return;
    }
    if (this->accountReconnects_.contains(name))
    {
        this->cancelJoinAttempt(name, false);
        return;
    }
    const auto targets = this->readChannels(false, name);
    if (targets.empty())
    {
        return;
    }
    const bool alreadyReading = !this->readChannels(true, name).empty();
    auto *channel = static_cast<TwitchChannel *>(targets.front().get());
    channel->setAnonymousFallback(true);
    this->cancelJoinAttempt(name, false);
    this->readConnection_->sendRaw("PART #" + name);
    channel->showAnonymousReadOnlyMessage();
    this->ensureAnonymousReadConnection();
    auto *connection = this->anonymousConnectionFor(name);
    if (!alreadyReading && connection->isConnected())
    {
        this->joinBucket(true, name)->send(name);
    }
}

void TwitchIrcServer::partUnusedAnonymousChannel(const QString &name)
{
    if (!this->readChannels(true, name).empty())
    {
        return;
    }
    this->cancelJoinAttempt(name, true);
    auto *connection = this->anonymousReadAssignments_.take(name);
    if (!connection)
    {
        return;
    }
    if (!name.startsWith('/'))
    {
        connection->sendRaw("PART #" + name);
    }
    if (!this->anonymousReadAssignments_.values().contains(connection))
    {
        this->startedAnonymousReadConnections_.remove(connection);
        connection->close();
    }
}

void TwitchIrcServer::clearAnonymousFallbacks()
{
    for (const auto &channel : this->readChannels(true))
    {
        auto *tc = static_cast<TwitchChannel *>(channel.get());
        if (tc->anonymousFallback_)
        {
            tc->setAnonymousFallback(false);
            this->partUnusedAnonymousChannel(tc->getName());
        }
    }
}

void TwitchIrcServer::privateMessageReceived(
    Communi::IrcPrivateMessage *message, bool anonymous)
{
    QString channelName;
    if (!trimChannelName(message->target(), channelName) ||
        (anonymous && this->anonymousReadAssignments_.value(channelName) !=
                          message->connection()))
    {
        return;
    }
    const auto &pending =
        anonymous ? this->anonymousJoinAttempts_ : this->joinAttempts_;
    if (!pending.isEmpty() && message->target().startsWith('#'))
    {
        this->confirmJoin(channelName, anonymous, true);
    }
    for (const auto &chan : this->readChannels(anonymous, channelName))
    {
        ScopedAnonymousTwitchLookup lookup(anonymous, chan);
        auto *twitchChannel = static_cast<TwitchChannel *>(chan.get());
        IrcMessageHandler::parsePrivMessageInto(message, *twitchChannel,
                                                twitchChannel);
        activityfeed::addCheer(*message, *twitchChannel);
    }
}

void TwitchIrcServer::readConnectionMessageReceived(
    Communi::IrcMessage *message, bool anonymous)
{
    if (message->type() == Communi::IrcMessage::Type::Private)
    {

        return;
    }

    QString channelName;
    if (message->parameter(0).startsWith('#') &&
        trimChannelName(message->parameter(0), channelName))
    {
        if (anonymous && this->anonymousReadAssignments_.value(channelName) !=
                             message->connection())
        {
            return;
        }
        if (!anonymous && this->accountReconnects_.contains(channelName) &&
            (message->command() == "USERSTATE" ||
             (message->command() == "JOIN" &&
              message->nick().compare(this->readConnection_->nickName(),
                                      Qt::CaseInsensitive) == 0)))
        {
            this->confirmJoin(channelName, false,
                              message->command() == "USERSTATE");
        }
        for (const auto &channel : this->readChannels(anonymous, channelName))
        {
            ScopedAnonymousTwitchLookup lookup(anonymous, channel);
            this->handleReadMessage(message, anonymous);
        }
    }
    else
    {
        ScopedAnonymousTwitchLookup lookup(anonymous);
        this->handleReadMessage(message, anonymous);
    }
    if (!anonymous)
    {
        this->handleReadBlock(message);
    }
}

void TwitchIrcServer::handleReadMessage(Communi::IrcMessage *message,
                                        bool anonymous)
{
    const QString &command = message->command();

    auto &handler = IrcMessageHandler::instance();

    if (command == "JOIN")
    {
        auto *connection = message->connection();
        QString channelName;
        if (connection &&
            message->nick().compare(connection->nickName(),
                                    Qt::CaseInsensitive) == 0 &&
            message->parameter(0).startsWith('#') &&
            trimChannelName(message->parameter(0), channelName))
        {
            this->confirmJoin(channelName, anonymous, false);
        }
        handler.handleJoinMessage(message);
    }
    else if (command == "PART")
    {
        handler.handlePartMessage(message);
    }
    else if (command == "USERSTATE")
    {

        handler.handleUserStateMessage(message);
        QString channelName;
        if (message->parameter(0).startsWith('#') &&
            trimChannelName(message->parameter(0), channelName))
        {
            this->confirmJoin(channelName, anonymous, true);
        }
    }
    else if (command == "ROOMSTATE")
    {

        handler.handleRoomStateMessage(message);
        QString channelName;
        if (message->parameter(0).startsWith('#') &&
            trimChannelName(message->parameter(0), channelName))
        {
            this->confirmJoin(channelName, anonymous, true);
        }
    }
    else if (command == "CLEARCHAT")
    {
        handler.handleClearChatMessage(message);
    }
    else if (command == "CLEARMSG")
    {
        handler.handleClearMessageMessage(message);
    }
    else if (command == "USERNOTICE")
    {
        handler.handleUserNoticeMessage(message, *this);
    }
    else if (command == "NOTICE")
    {
        handler.handleNoticeMessage(
            static_cast<Communi::IrcNoticeMessage *>(message));
    }
    else if (command == "WHISPER")
    {
        handler.handleWhisperMessage(message);
    }
    else if (command == "RECONNECT")
    {
        if (anonymous)
        {
            this->markAnonymousChannelsConnected(
                static_cast<IrcConnection *>(message->connection()));
            this->reconnectAnonymousChannels();
            return;
        }

        this->addGlobalConnectionNotice(
            "Twitch Servers requested us to reconnect, reconnecting");
        this->markChannelsConnected();
        this->connect();
    }
}

void TwitchIrcServer::writeConnectionMessageReceived(
    Communi::IrcMessage *message)
{
    const QString &command = message->command();

    auto &handler = IrcMessageHandler::instance();

    if (command == "USERSTATE")
    {
        auto channel = std::dynamic_pointer_cast<TwitchChannel>(
            this->getChannelOrEmpty(cleanChannelName(message->parameter(0))));
        if (!channel || channel->isReadingAnonymously())
        {
            return;
        }
        handler.handleUserStateMessage(message);
    }
    else if (command == "NOTICE")
    {

        handler.handleNoticeMessage(
            static_cast<Communi::IrcNoticeMessage *>(message));
        this->handleReadBlock(message);
    }
    else if (command == "RECONNECT")
    {
        this->addGlobalConnectionNotice(
            "Twitch Servers requested us to reconnect, reconnecting");
        this->connect();
    }
}

void TwitchIrcServer::sentJoin(const QString &dirtyChannelName, bool anonymous)
{
    const auto channelName = cleanChannelName(dirtyChannelName);
    auto &pending =
        anonymous ? this->anonymousJoinAttempts_ : this->joinAttempts_;
    auto &attempt = pending[channelName];
    attempt.attempts++;
    attempt.sentAt = std::chrono::steady_clock::now();
    attempt.queued = false;
    this->scheduleJoinRetry(anonymous);
}

void TwitchIrcServer::confirmJoin(const QString &dirtyChannelName,
                                  bool anonymous, bool restoreChannelState)
{
    auto &pending =
        anonymous ? this->anonymousJoinAttempts_ : this->joinAttempts_;
    if (pending.isEmpty())
    {
        return;
    }

    const auto channelName = cleanChannelName(dirtyChannelName);
    auto pendingIt = pending.find(channelName);
    if (pendingIt == pending.end())
    {
        return;
    }

    const bool restoreAccount =
        !anonymous && this->accountReconnects_.contains(channelName);
    ChannelPtr channelToRestore;
    if (restoreChannelState || restoreAccount)
    {
        channelToRestore = anonymous
                               ? this->getAnonymousChannelOrEmpty(channelName)
                               : this->getChannelOrEmpty(channelName);
        if (auto *twitchChannel =
                dynamic_cast<TwitchChannel *>(channelToRestore.get());
            twitchChannel && twitchChannel->hasExpectedReconnectPart())
        {
            return;
        }
    }

    auto accountChannel =
        std::dynamic_pointer_cast<TwitchChannel>(channelToRestore);
    if (restoreAccount)
    {
        const auto account = getApp()->getAccounts()->twitch.getCurrent();
        if (!accountChannel || !accountChannel->anonymousFallback_ ||
            account->isAnon() ||
            this->readConnection_->nickName().compare(account->getUserName(),
                                                      Qt::CaseInsensitive) != 0)
        {
            this->cancelJoinAttempt(channelName, false);
            return;
        }
    }

    pending.erase(pendingIt);

    auto *bucket = this->joinBucket(anonymous, channelName);
    bucket->removePending(channelName);

    if (restoreAccount)
    {
        this->accountReconnects_.remove(channelName);
        accountChannel->setAnonymousFallback(false);
        this->partUnusedAnonymousChannel(channelName);
    }

    if (restoreChannelState)
    {
        if (auto *twitchChannel =
                dynamic_cast<TwitchChannel *>(channelToRestore.get()))
        {
            twitchChannel->joined.invoke();
        }
        for (const auto &channel : this->readChannels(anonymous, channelName))
        {
            if (channel != channelToRestore)
            {
                static_cast<TwitchChannel *>(channel.get())->joined.invoke();
            }
        }
    }

    this->scheduleJoinRetry(anonymous);
}

void TwitchIrcServer::retryUnconfirmedJoins(bool anonymous)
{
    auto &pending =
        anonymous ? this->anonymousJoinAttempts_ : this->joinAttempts_;
    const auto now = std::chrono::steady_clock::now();
    QStringList retries;
    QStringList failed;

    for (auto it = pending.begin(); it != pending.end();)
    {
        if (it->queued || now - it->sentAt < std::chrono::milliseconds{
                                                 JOIN_CONFIRMATION_TIMEOUT})
        {
            ++it;
            continue;
        }
        if ((!anonymous && this->accountReconnects_.contains(it.key())) ||
            it->attempts >= JOIN_MAX_ATTEMPTS)
        {
            failed.push_back(it.key());
            it = pending.erase(it);
            continue;
        }

        it->queued = true;
        retries.push_back(it.key());
        ++it;
    }

    for (const auto &channelName : retries)
    {
        qCDebug(chatterinoIrc)
            << "Retrying unconfirmed JOIN for" << channelName;
        this->joinBucket(anonymous, channelName)->send(channelName);
    }
    for (const auto &channelName : failed)
    {
        const bool accountReconnect =
            !anonymous && this->accountReconnects_.remove(channelName) != 0;
        if (accountReconnect && this->readConnection_->isConnected())
        {
            this->readConnection_->sendRaw("PART #" + channelName);
        }
        auto channel = anonymous ? this->getAnonymousChannelOrEmpty(channelName)
                                 : this->getChannelOrEmpty(channelName);
        if (channel && !channel->isEmpty())
        {
            channel->addSystemMessage(
                accountReconnect
                    ? "Could not reconnect with your account. Still reading "
                      "anonymously."
                    : "Could not join this channel. Choose Reconnect in the channel "
                      "menu to try again.");
        }
        qCWarning(chatterinoIrc) << "JOIN failed for" << channelName;
    }

    this->scheduleJoinRetry(anonymous);
}

void TwitchIrcServer::scheduleJoinRetry(bool anonymous)
{
    const auto &pending =
        anonymous ? this->anonymousJoinAttempts_ : this->joinAttempts_;
    auto &timer =
        anonymous ? this->anonymousJoinRetryTimer_ : this->joinRetryTimer_;
    std::optional<std::chrono::steady_clock::time_point> next;
    for (auto it = pending.cbegin(); it != pending.cend(); ++it)
    {
        if (it->queued)
        {
            continue;
        }
        const auto deadline =
            it->sentAt + std::chrono::milliseconds{JOIN_CONFIRMATION_TIMEOUT};
        if (!next || deadline < *next)
        {
            next = deadline;
        }
    }
    if (!next)
    {
        timer.stop();
        return;
    }

    const auto remaining =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            *next - std::chrono::steady_clock::now())
            .count();
    timer.start(static_cast<int>(std::clamp<std::int64_t>(
        remaining, 1, std::numeric_limits<int>::max())));
}

void TwitchIrcServer::clearJoinAttempts(bool anonymous)
{
    auto &pending =
        anonymous ? this->anonymousJoinAttempts_ : this->joinAttempts_;
    auto &timer =
        anonymous ? this->anonymousJoinRetryTimer_ : this->joinRetryTimer_;
    pending.clear();
    timer.stop();
    if (anonymous)
    {
        for (auto *bucket : this->anonymousJoinBuckets_)
        {
            bucket->clearPending();
        }
    }
    else
    {
        this->accountReconnects_.clear();
        this->joinBucket_->clearPending();
    }
}

void TwitchIrcServer::cancelJoinAttempt(const QString &dirtyChannelName,
                                        bool anonymous)
{
    const auto channelName = cleanChannelName(dirtyChannelName);
    auto &pending =
        anonymous ? this->anonymousJoinAttempts_ : this->joinAttempts_;
    auto *bucket = anonymous
                       ? this->anonymousJoinBuckets_.value(
                             this->anonymousReadAssignments_.value(channelName))
                       : this->joinBucket_.get();
    pending.remove(channelName);
    if (!anonymous)
    {
        this->accountReconnects_.remove(channelName);
    }
    if (bucket)
    {
        bucket->removePending(channelName);
    }
    this->scheduleJoinRetry(anonymous);
}

void TwitchIrcServer::onReadConnected(IrcConnection *connection)
{
    (void)connection;

    const auto accountReconnects = this->accountReconnects_;
    this->clearJoinAttempts(false);
    this->accountReconnects_ = accountReconnects;

    auto activeChannels = this->readChannels(false);

    auto visible = getApp()->getWindows()->getVisibleChannelNames();

    std::ranges::stable_partition(activeChannels, [&](const auto &chan) {
        return visible.contains(chan->getName());
    });

    for (const auto &channel : activeChannels)
    {

        if (channel->getName().startsWith("/"))
        {
            continue;
        }
        this->joinBucket_->send(channel->getName());
    }

    for (const auto &name : this->accountReconnects_)
    {
        this->joinBucket_->send(name);
    }

    auto connectedMsg = makeSystemMessage("connected");
    connectedMsg->flags.set(MessageFlag::ConnectedMessage);
    auto reconnected = makeSystemMessage("reconnected");
    reconnected->flags.set(MessageFlag::ConnectedMessage);

    for (const auto &chan : activeChannels)
    {
        MessagePtr last = chan->getLastMessage();

        bool replaceMessage =
            last && last->flags.has(MessageFlag::DisconnectedMessage);

        if (replaceMessage)
        {
            chan->replaceMessage(last, reconnected);
        }
        else
        {
            chan->addMessage(connectedMsg, MessageContext::Original);
        }
    }

    this->falloffCounter_ = 1;
}

void TwitchIrcServer::onAnonymousReadConnected(IrcConnection *connection)
{
    auto activeChannels = this->readChannels(true);
    activeChannels.erase(
        std::remove_if(activeChannels.begin(), activeChannels.end(),
                       [this, connection](const auto &channel) {
                           return this->anonymousReadAssignments_.value(
                                      channel->getName()) != connection;
                       }),
        activeChannels.end());
    for (const auto &channel : activeChannels)
    {
        this->cancelJoinAttempt(channel->getName(), true);
    }

    auto visible = getApp()->getWindows()->getVisibleChannelNames();

    std::ranges::stable_partition(activeChannels, [&](const auto &chan) {
        return visible.contains(chan->getName());
    });

    QSet<QString> joined;
    for (const auto &channel : activeChannels)
    {
        if (channel->getName().startsWith("/") ||
            joined.contains(channel->getName()))
        {
            continue;
        }
        joined.insert(channel->getName());
        this->joinBucket(true, channel->getName())->send(channel->getName());
    }

    auto connectedMsg = makeSystemMessage("connected anonymously");
    connectedMsg->flags.set(MessageFlag::ConnectedMessage);
    auto reconnected = makeSystemMessage("reconnected anonymously");
    reconnected->flags.set(MessageFlag::ConnectedMessage);

    for (const auto &chan : activeChannels)
    {
        MessagePtr last = chan->getLastMessage();

        bool replaceMessage =
            last && last->flags.has(MessageFlag::DisconnectedMessage);

        if (replaceMessage)
        {
            chan->replaceMessage(last, reconnected);
        }
        else
        {
            chan->addMessage(connectedMsg, MessageContext::Original);
        }
    }
}

void TwitchIrcServer::onWriteConnected(IrcConnection *connection)
{
    (void)connection;
}

void TwitchIrcServer::onDisconnected()
{
    this->clearJoinAttempts(false);

    MessageBuilder b(systemMessage, "disconnected");
    b->flags.set(MessageFlag::DisconnectedMessage);
    auto disconnectedMsg = b.release();

    for (const auto &chan : this->readChannels(false))
    {
        chan->addMessage(disconnectedMsg, MessageContext::Original);

        if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
        {
            channel->clearExpectedReconnectParts();
            channel->markDisconnected();
        }
    }
}

void TwitchIrcServer::onAnonymousDisconnected(IrcConnection *connection)
{
    MessageBuilder b(systemMessage, "anonymous disconnected");
    b->flags.set(MessageFlag::DisconnectedMessage);
    auto disconnectedMsg = b.release();

    for (const auto &chan : this->readChannels(true))
    {
        if (this->anonymousReadAssignments_.value(chan->getName()) !=
            connection)
        {
            continue;
        }
        this->cancelJoinAttempt(chan->getName(), true);
        chan->addMessage(disconnectedMsg, MessageContext::Original);

        if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
        {
            channel->clearExpectedReconnectParts();
            channel->markDisconnected();
        }
    }
}

std::shared_ptr<Channel> TwitchIrcServer::getCustomChannel(
    const QString &channelName)
{
    if (channelName == "/whispers")
    {
        return this->whispersChannel;
    }

    if (channelName == "/mentions")
    {
        return this->mentionsChannel;
    }

    if (channelName == "/live")
    {
        return this->liveChannel;
    }

    if (channelName == "/automod")
    {
        return this->automodChannel;
    }

    if (channelName == "/activity")
    {
        return activityfeed::Feed::create(
            activityfeed::Config{.allOpen = true});
    }

    static auto getTimer = [this](ChannelPtr channel, int msBetweenMessages,
                                  bool addInitialMessages) {
        if (addInitialMessages)
        {
            for (auto i = 0; i < 1000; i++)
            {
                channel->addSystemMessage(QString::number(i + 1));
            }
        }

        auto *timer = new QTimer;
        QObject::connect(timer, &QTimer::timeout, this, [channel] {
            channel->addSystemMessage(QTime::currentTime().toString());
        });
        timer->start(msBetweenMessages);
        return timer;
    };

    if (channelName == "$$$")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 500, true);

        return channel;
    }
    if (channelName == "$$$:e")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 500, false);

        return channel;
    }
    if (channelName == "$$$$")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 250, true);

        return channel;
    }
    if (channelName == "$$$$:e")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 250, false);

        return channel;
    }
    if (channelName == "$$$$$")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 100, true);

        return channel;
    }
    if (channelName == "$$$$$:e")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 100, false);

        return channel;
    }
    if (channelName == "$$$$$$")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 50, true);

        return channel;
    }
    if (channelName == "$$$$$$:e")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 50, false);

        return channel;
    }
    if (channelName == "$$$$$$$")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 25, true);

        return channel;
    }
    if (channelName == "$$$$$$$:e")
    {
        static auto channel = std::make_shared<Channel>(
            channelName, chatterino::Channel::Type::Misc);
        getTimer(channel, 25, false);

        return channel;
    }

    return nullptr;
}

void TwitchIrcServer::forEachChannelAndSpecialChannels(
    std::function<void(ChannelPtr)> func)
{
    this->forEachTwitchChannel([&](TwitchChannel &channel) {
        func(channel.shared_from_this());
    });

    func(this->whispersChannel);
    func(this->mentionsChannel);
    func(this->liveChannel);
    func(this->automodChannel);
}

std::shared_ptr<Channel> TwitchIrcServer::getChannelOrEmptyByID(
    const QString &channelId)
{
    std::lock_guard<std::mutex> lock(this->channelMutex);

    for (const auto &weakChannel : this->channels)
    {
        auto channel = weakChannel.lock();
        if (!channel)
        {
            continue;
        }

        auto twitchChannel = std::dynamic_pointer_cast<TwitchChannel>(channel);
        if (!twitchChannel)
        {
            continue;
        }

        if (twitchChannel->roomId() == channelId &&
            twitchChannel->getName().count(':') < 2)
        {
            return twitchChannel;
        }
    }

    return Channel::getEmpty();
}

bool TwitchIrcServer::prepareToSend(
    const std::shared_ptr<TwitchChannel> &channel)
{
    if (!channel->canSendMessage())
    {
        channel->showAnonymousReadOnlyMessage();
        return false;
    }

    std::lock_guard<std::mutex> guard(this->lastMessageMutex_);

    auto &lastMessage = channel->hasHighRateLimit() ? this->lastMessageMod_
                                                    : this->lastMessagePleb_;
    size_t maxMessageCount = channel->hasHighRateLimit() ? 99 : 19;
    auto minMessageOffset = (channel->hasHighRateLimit() ? 100ms : 1100ms);

    auto now = std::chrono::steady_clock::now();

    if (!lastMessage.empty() && lastMessage.back() + minMessageOffset > now)
    {
        if (this->lastErrorTimeSpeed_ + 30s < now)
        {
            channel->addSystemMessage("You are sending messages too quickly.");

            this->lastErrorTimeSpeed_ = now;
        }
        return false;
    }

    while (!lastMessage.empty() && lastMessage.front() + 32s < now)
    {
        lastMessage.pop();
    }

    if (lastMessage.size() >= maxMessageCount)
    {
        if (this->lastErrorTimeAmount_ + 30s < now)
        {
            channel->addSystemMessage("You are sending too many messages.");

            this->lastErrorTimeAmount_ = now;
        }
        return false;
    }

    lastMessage.push(now);
    return true;
}

void TwitchIrcServer::onMessageSendRequested(
    const std::shared_ptr<TwitchChannel> &channel, const QString &message,
    bool &sent)
{
    sent = false;

    bool canSend = this->prepareToSend(channel);
    if (!canSend)
    {
        return;
    }

    if (getSettings()->shouldSendHelixChat())
    {
        sendHelixMessage(channel, message);
    }
    else
    {
        this->sendMessage(channel->getName(), message);
    }

    sent = true;
}

void TwitchIrcServer::onReplySendRequested(
    const std::shared_ptr<TwitchChannel> &channel, const QString &message,
    const QString &replyId, bool &sent)
{
    sent = false;

    bool canSend = this->prepareToSend(channel);
    if (!canSend)
    {
        return;
    }

    if (getSettings()->shouldSendHelixChat())
    {
        sendHelixMessage(channel, message, replyId);
    }
    else
    {
        this->sendRawMessage(makePrivmsg(
            channel->getName(), message,
            makeIrcTags(QStringList{QStringLiteral("reply-parent-msg-id=") +
                                    replyId})));
    }
    sent = true;
}

const IndirectChannel &TwitchIrcServer::getWatchingChannel() const
{
    return this->watchingChannel;
}

void TwitchIrcServer::setWatchingChannel(ChannelPtr newWatchingChannel)
{
    assertInGuiThread();

    this->watchingChannel.reset(newWatchingChannel);
}

ChannelPtr TwitchIrcServer::getWhispersChannel() const
{
    return this->whispersChannel;
}

ChannelPtr TwitchIrcServer::getMentionsChannel() const
{
    return this->mentionsChannel;
}

ChannelPtr TwitchIrcServer::getLiveChannel() const
{
    return this->liveChannel;
}

ChannelPtr TwitchIrcServer::getAutomodChannel() const
{
    return this->automodChannel;
}

ChannelPtr TwitchIrcServer::getActivityChannel() const
{
    return activityfeed::Feed::findOpen();
}

QString TwitchIrcServer::getLastUserThatWhisperedMe() const
{
    return this->lastUserThatWhisperedMe.get();
}

void TwitchIrcServer::setLastUserThatWhisperedMe(const QString &user)
{
    assertInGuiThread();

    this->lastUserThatWhisperedMe.set(user);
}

void TwitchIrcServer::initEventAPIs(BttvLiveUpdates *bttvLiveUpdates,
                                    SeventvEventAPI *seventvEventAPI)
{
    assertInGuiThread();

    if (bttvLiveUpdates != nullptr)
    {
        this->signalHolder.managedConnect(
            bttvLiveUpdates->signals_.emoteAdded, [&](const auto &data) {
                auto chan = this->getChannelOrEmptyByID(data.channelID);

                postToThread(
                    [chan, data] {
                        if (auto *channel =
                                dynamic_cast<TwitchChannel *>(chan.get()))
                        {
                            channel->addBttvEmote(data);
                        }
                    },
                    this);
            });
        this->signalHolder.managedConnect(
            bttvLiveUpdates->signals_.emoteUpdated, [&](const auto &data) {
                auto chan = this->getChannelOrEmptyByID(data.channelID);

                postToThread(
                    [chan, data] {
                        if (auto *channel =
                                dynamic_cast<TwitchChannel *>(chan.get()))
                        {
                            channel->updateBttvEmote(data);
                        }
                    },
                    this);
            });
        this->signalHolder.managedConnect(
            bttvLiveUpdates->signals_.emoteRemoved, [&](const auto &data) {
                auto chan = this->getChannelOrEmptyByID(data.channelID);

                postToThread(
                    [chan, data] {
                        if (auto *channel =
                                dynamic_cast<TwitchChannel *>(chan.get()))
                        {
                            channel->removeBttvEmote(data);
                        }
                    },
                    this);
            });
    }
    else
    {
        qCDebug(chatterinoBttv)
            << "Skipping initialization of Live Updates as it's disabled";
    }

    if (seventvEventAPI != nullptr)
    {
        this->signalHolder.managedConnect(
            seventvEventAPI->signals_.emoteAdded, [&](const auto &data) {
                if (getApp()->getSeventvPersonalEmotes()->hasEmoteSet(
                        data.emoteSetID))
                {
                    getApp()->getSeventvPersonalEmotes()->updateEmoteSet(
                        data.emoteSetID, data);
                }
                else
                {
                    postToThread(
                        [this, data] {
                            this->forEachSeventvEmoteSet(
                                data.emoteSetID, [data](TwitchChannel &chan) {
                                    chan.addSeventvEmote(data);
                                });
                        },
                        this);
                }
            });
        this->signalHolder.managedConnect(
            seventvEventAPI->signals_.emoteUpdated, [&](const auto &data) {
                if (getApp()->getSeventvPersonalEmotes()->hasEmoteSet(
                        data.emoteSetID))
                {
                    getApp()->getSeventvPersonalEmotes()->updateEmoteSet(
                        data.emoteSetID, data);
                }
                else
                {
                    postToThread(
                        [this, data] {
                            this->forEachSeventvEmoteSet(
                                data.emoteSetID, [data](TwitchChannel &chan) {
                                    chan.updateSeventvEmote(data);
                                });
                        },
                        this);
                }
            });
        this->signalHolder.managedConnect(
            seventvEventAPI->signals_.emoteRemoved, [&](const auto &data) {
                if (getApp()->getSeventvPersonalEmotes()->hasEmoteSet(
                        data.emoteSetID))
                {
                    getApp()->getSeventvPersonalEmotes()->updateEmoteSet(
                        data.emoteSetID, data);
                }
                else
                {
                    postToThread(
                        [this, data] {
                            this->forEachSeventvEmoteSet(
                                data.emoteSetID, [data](TwitchChannel &chan) {
                                    chan.removeSeventvEmote(data);
                                });
                        },
                        this);
                }
            });
        this->signalHolder.managedConnect(
            seventvEventAPI->signals_.userUpdated, [&](const auto &data) {
                postToThread(
                    [this, data] {
                        this->forEachSeventvUser(
                            data.userID, [data](TwitchChannel &chan) {
                                chan.updateSeventvUser(data);
                            });
                    },
                    this);
            });
        this->signalHolder.managedConnect(
            seventvEventAPI->signals_.personalEmoteSetAdded,
            [&](const seventv::eventapi::PersonalEmoteSetAdded &data) {
                QVarLengthArray<QString, 1> names;
                for (const auto &user : data.connections)
                {
                    if (const auto *u =
                            std::get_if<seventv::eventapi::TwitchUser>(&user))
                    {
                        names.emplace_back(u->userName);
                    }
                }
                if (names.empty())
                {
                    return;
                }

                postToThread(
                    [this, emoteSet = data.emoteSet,
                     names{std::move(names)}]() {
                        this->forEachChannelAndSpecialChannels([&](const auto
                                                                       &chan) {
                            if (auto *twitchChannel =
                                    dynamic_cast<TwitchChannel *>(chan.get()))
                            {
                                for (const auto &name : names)
                                {
                                    twitchChannel->upsertPersonalSeventvEmotes(
                                        name, emoteSet);
                                }
                            }
                        });
                    },
                    this);
            });
    }
    else
    {
        qCDebug(chatterinoSeventvEventAPI)
            << "Skipping initialization as the EventAPI is disabled";
    }
}

void TwitchIrcServer::reloadAllBTTVChannelEmotes()
{
    this->forEachChannel([](const auto &chan) {
        if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
        {
            channel->refreshBTTVChannelEmotes(false);
        }
    });
}

void TwitchIrcServer::reloadAllFFZChannelEmotes()
{
    this->forEachChannel([](const auto &chan) {
        if (auto *channel = dynamic_cast<TwitchChannel *>(chan.get()))
        {
            channel->refreshFFZChannelEmotes(false);
        }
    });
}

void TwitchIrcServer::reloadAllSevenTVChannelEmotes()
{
    this->forEachTwitchChannel([](TwitchChannel &channel) {
        channel.refreshSevenTVChannelEmotes(false);
    });
}

void TwitchIrcServer::forEachTwitchChannel(
    std::function<void(TwitchChannel &)> func)
{
    QVarLengthArray<ChannelPtr, 16> channels;
    {
        std::lock_guard lock(this->channelMutex);
        for (const auto *map : {&this->channels, &this->anonymousChannels})
        {
            for (const auto &weak : *map)
            {
                if (auto channel = weak.lock())
                {
                    channels.push_back(std::move(channel));
                }
            }
        }
    }
    for (const auto &channel : channels)
    {
        if (auto *twitch = dynamic_cast<TwitchChannel *>(channel.get()))
        {
            func(*twitch);
        }
    }
}

void TwitchIrcServer::forEachSeventvEmoteSet(
    const QString &emoteSetId, std::function<void(TwitchChannel &)> func)
{
    this->forEachTwitchChannel([&](TwitchChannel &channel) {
        if (channel.seventvEmoteSetID() == emoteSetId)
        {
            func(channel);
        }
    });
}
void TwitchIrcServer::forEachSeventvUser(
    const QString &userId, std::function<void(TwitchChannel &)> func)
{
    this->forEachTwitchChannel([&](TwitchChannel &channel) {
        if (channel.seventvUserID() == userId)
        {
            func(channel);
        }
    });
}

void TwitchIrcServer::dropSeventvChannel(const QString &userID,
                                         const QString &emoteSetID,
                                         const QString &roomID)
{
    if (!getApp()->getSeventvEventAPI())
    {
        return;
    }

    bool skipUser = userID.isEmpty();
    bool skipSet = emoteSetID.isEmpty();

    bool foundUser = skipUser;
    bool foundSet = skipSet;
    bool foundRoom = roomID.isEmpty();
    this->forEachTwitchChannel([&](TwitchChannel &channel) {
        if (!foundSet && channel.seventvEmoteSetID() == emoteSetID)
        {
            foundSet = true;
        }
        if (!foundUser && channel.seventvUserID() == userID)
        {
            foundUser = true;
        }

        if (!foundRoom && channel.roomId() == roomID)
        {
            foundRoom = true;
        }
    });

    if (!foundSet || !foundUser)
    {
        if (auto *kick = getApp()->getKickChatServer())
        {
            kick->forEachChannel([&](KickChannel &channel) {
                foundSet =
                    foundSet || channel.seventvEmoteSetID() == emoteSetID;
                foundUser = foundUser || channel.seventvUserID() == userID;
            });
        }
    }

    if (!foundUser)
    {
        getApp()->getSeventvEventAPI()->unsubscribeUser(userID);
    }
    if (!foundSet)
    {
        getApp()->getSeventvEventAPI()->unsubscribeEmoteSet(emoteSetID);
    }
    if (!foundRoom)
    {
        getApp()->getSeventvEventAPI()->unsubscribeTwitchChannel(roomID);
    }
}

void TwitchIrcServer::markChannelsConnected()
{
    for (const auto &chan : this->readChannels(false))
    {
        static_cast<TwitchChannel *>(chan.get())->markConnected();
    }
}

void TwitchIrcServer::markAnonymousChannelsConnected(IrcConnection *connection)
{
    for (const auto &chan : this->readChannels(true))
    {
        if (this->anonymousReadAssignments_.value(chan->getName()) ==
            connection)
        {
            static_cast<TwitchChannel *>(chan.get())->markConnected();
        }
    }
}

void TwitchIrcServer::ensureAnonymousReadConnection()
{
    for (const auto &channel : this->readChannels(true))
    {
        auto *connection = this->anonymousConnectionFor(channel->getName());
        if (!connection->isConnected() &&
            !this->startedAnonymousReadConnections_.contains(connection))
        {
            this->startedAnonymousReadConnections_.insert(connection);
            this->initializeConnection(connection,
                                       ConnectionType::AnonymousRead);
        }
    }
}

void TwitchIrcServer::addFakeMessage(const QString &data)
{
    assertInGuiThread();

    auto *fakeMessage = Communi::IrcMessage::fromData(
        data.toUtf8(), this->readConnection_.get());

    if (fakeMessage->command() == "PRIVMSG")
    {
        this->privateMessageReceived(
            static_cast<Communi::IrcPrivateMessage *>(fakeMessage));
    }
    else
    {
        this->readConnectionMessageReceived(fakeMessage);
    }
}

void TwitchIrcServer::addGlobalSystemMessage(const QString &messageText)
{
    MessageBuilder b(systemMessage, messageText);
    auto message = b.release();
    this->forEachChannel([&message](const auto &channel) {
        channel->addMessage(message, MessageContext::Original);
    });
}

void TwitchIrcServer::addGlobalConnectionNotice(const QString &messageText)
{
    MessageBuilder b(systemMessage, messageText);
    b->flags.set(MessageFlag::ConnectionNotice);
    auto message = b.release();
    this->forEachChannel([&message](const auto &channel) {
        channel->addMessage(message, MessageContext::Original);
    });
}

void TwitchIrcServer::forEachChannel(std::function<void(ChannelPtr)> func)
{
    QVarLengthArray<ChannelPtr, 16> channels;
    {
        std::lock_guard lock(this->channelMutex);
        for (const auto &weak : this->channels)
        {
            if (auto channel = weak.lock())
            {
                channels.push_back(std::move(channel));
            }
        }
    }
    for (const auto &channel : channels)
    {
        func(channel);
    }
}

void TwitchIrcServer::connect()
{
    assertInGuiThread();

    if (auto *provider = getApp()->getMoltorinoSupporterBadges())
    {
        provider->refreshPassive();
    }

    this->disconnect();

    this->initializeConnection(this->writeConnection_.get(),
                               ConnectionType::Write);
    if (this->readConnectionMode_ == TwitchReadConnectionMode::Authenticated)
    {
        this->initializeConnection(this->readConnection_.get(),
                                   ConnectionType::Read);
    }
    else
    {
        this->ensureAnonymousReadConnection();
        this->refreshModeratedChannels();
    }
}

void TwitchIrcServer::disconnect()
{
    this->clearJoinAttempts(false);

    std::lock_guard<std::mutex> locker(this->connectionMutex_);

    this->readConnection_->close();
    this->writeConnection_->close();
    if (this->readConnectionMode_ != TwitchReadConnectionMode::Authenticated)
    {
        this->clearJoinAttempts(true);
        for (auto *connection : this->anonymousJoinBuckets_.keys())
        {
            connection->close();
        }
        this->startedAnonymousReadConnections_.clear();
    }
}

void TwitchIrcServer::sendMessage(const QString &channelName,
                                  const QString &message)
{
    this->sendRawMessage(makePrivmsg(channelName, message, makeIrcTags()));
}

void TwitchIrcServer::sendRawMessage(const QString &rawMessage)
{
    std::lock_guard<std::mutex> locker(this->connectionMutex_);

    this->writeConnection_->sendRaw(rawMessage);
}

ChannelPtr TwitchIrcServer::getOrAddChannel(const QString &dirtyChannelName)
{
    auto channelName = cleanChannelName(dirtyChannelName);

    if (auto custom = this->getCustomChannel(channelName))
    {
        return custom;
    }

    {
        std::lock_guard<std::mutex> lock(this->channelMutex);

        auto it = this->channels.find(channelName);
        if (it != this->channels.end())
        {
            if (auto chan = it.value().lock())
            {
                return chan;
            }
        }
    }

    std::unique_lock<std::mutex> lock(this->channelMutex);

    ChannelPtr chan = this->createChannel(channelName);
    auto *twitchChannel = dynamic_cast<TwitchChannel *>(chan.get());
    if (!chan || !twitchChannel)
    {
        return Channel::getEmpty();
    }

    this->channels.insert(channelName, chan);
    this->signalHolder.managedConnect(
        twitchChannel->destroyed, [this, channelName] {

            qCDebug(chatterinoIrc) << "[TwitchIrcServer::addChannel]"
                                   << channelName << "was destroyed";
            this->cancelJoinAttempt(channelName, false);
            this->channels.remove(channelName);
            this->partUnusedAnonymousChannel(channelName);

            if (this->readConnection_)
            {

                if (!channelName.startsWith("/"))
                {
                    this->readConnection_->sendRaw("PART #" + channelName);
                }
            }
        });

    lock.unlock();
    if (this->usesAnonymousReads(*twitchChannel))
    {
        twitchChannel->setMod(this->moderatedChannels_.contains(channelName));
        this->ensureAnonymousReadConnection();
        auto *connection = this->anonymousConnectionFor(channelName);
        if (connection->isConnected())
        {
            this->joinBucket(true, channelName)->send(channelName);
        }
        return chan;
    }

    {
        std::lock_guard<std::mutex> lock2(this->connectionMutex_);

        if (this->readConnection_ && this->readConnection_->isConnected())
        {

            if (!channelName.startsWith("/"))
            {
                this->joinBucket_->send(channelName);
            }
        }
    }

    return chan;
}

ChannelPtr TwitchIrcServer::getOrAddAnonymousChannel(
    const QString &dirtyChannelName)
{
    auto channelName = cleanChannelName(dirtyChannelName);

    if (auto custom = this->getCustomChannel(channelName))
    {
        return custom;
    }

    {
        std::lock_guard<std::mutex> lock(this->channelMutex);

        auto it = this->anonymousChannels.find(channelName);
        if (it != this->anonymousChannels.end())
        {
            if (auto chan = it.value().lock())
            {
                return chan;
            }
        }
    }

    ChannelPtr chan;
    {
        std::lock_guard<std::mutex> lock(this->channelMutex);

        chan = this->createChannel(channelName, true);
        auto *twitchChannel = dynamic_cast<TwitchChannel *>(chan.get());
        if (!chan || !twitchChannel)
        {
            return Channel::getEmpty();
        }

        this->anonymousChannels.insert(channelName, chan);
        this->signalHolder.managedConnect(
            twitchChannel->destroyed, [this, channelName] {
                qCDebug(chatterinoIrc)
                    << "[TwitchIrcServer::addAnonymousChannel]" << channelName
                    << "was destroyed";
                this->anonymousChannels.remove(channelName);
                this->partUnusedAnonymousChannel(channelName);
            });
    }

    this->ensureAnonymousReadConnection();

    auto *connection = this->anonymousConnectionFor(channelName);
    if (connection->isConnected() && !channelName.startsWith('/'))
    {
        this->joinBucket(true, channelName)->send(channelName);
    }

    return chan;
}

ChannelPtr TwitchIrcServer::getChannelOrEmpty(const QString &dirtyChannelName)
{
    auto channelName = cleanChannelName(dirtyChannelName);

    if (channelName == "/activity")
    {
        return this->getActivityChannel();
    }

    if (receivingChannel && receivingChannel->getName() == channelName)
    {
        return receivingChannel;
    }

    std::lock_guard<std::mutex> lock(this->channelMutex);

    ChannelPtr chan = this->getCustomChannel(channelName);
    if (chan)
    {
        return chan;
    }

    if (preferAnonymousTwitchChannels)
    {
        auto anonymous = this->anonymousChannels.find(channelName);
        if (anonymous != this->anonymousChannels.end())
        {
            chan = anonymous.value().lock();

            if (chan)
            {
                return chan;
            }
        }
    }

    auto it = this->channels.find(channelName);
    if (it != this->channels.end())
    {
        chan = it.value().lock();

        if (chan)
        {
            return chan;
        }
    }

    if (!preferAnonymousTwitchChannels)
    {
        auto anonymous = this->anonymousChannels.find(channelName);
        if (anonymous != this->anonymousChannels.end())
        {
            chan = anonymous.value().lock();

            if (chan)
            {
                return chan;
            }
        }
    }

    return Channel::getEmpty();
}

ChannelPtr TwitchIrcServer::getAnonymousChannelOrEmpty(
    const QString &dirtyChannelName)
{
    auto channelName = cleanChannelName(dirtyChannelName);

    if (receivingChannel && receivingChannel->getName() == channelName)
    {
        return receivingChannel;
    }

    std::lock_guard<std::mutex> lock(this->channelMutex);

    auto it = this->anonymousChannels.find(channelName);
    if (it != this->anonymousChannels.end())
    {
        if (auto chan = it.value().lock())
        {
            return chan;
        }
    }

    if (auto channel = this->channels.value(channelName).lock(); channel)
    {
        if (auto *tc = dynamic_cast<TwitchChannel *>(channel.get());
            tc && this->usesAnonymousReads(*tc))
        {
            return channel;
        }
    }

    return Channel::getEmpty();
}

void TwitchIrcServer::reconnectChannel(
    const std::shared_ptr<TwitchChannel> &channel, bool reconnectAnonymous)
{
    assertInGuiThread();

    if (!channel)
    {
        return;
    }

    const auto channelName = cleanChannelName(channel->getName());
    if (channelName.isEmpty() || channelName.startsWith('/'))
    {
        return;
    }

    const bool anonymous = channel->isAnonymous();
    {
        std::lock_guard<std::mutex> lock(this->channelMutex);
        const auto &channelMap =
            anonymous ? this->anonymousChannels : this->channels;
        const auto it = channelMap.find(channelName);
        const auto current = it == channelMap.end() ? nullptr : it->lock();
        if (!current || current.get() != channel.get())
        {
            return;
        }
        if (channel->hasExpectedReconnectPart())
        {
            return;
        }
    }

    if (channel->anonymousFallback_ &&
        getSettings()->connectAnonymouslyWhenBanned &&
        this->readConnectionMode_ == TwitchReadConnectionMode::Authenticated)
    {
        if (reconnectAnonymous)
        {
            this->reconnectAnonymousChannels();
        }
        if (this->accountReconnects_.contains(channelName))
        {
            return;
        }
        this->cancelJoinAttempt(channelName, false);
        std::lock_guard lock(this->connectionMutex_);
        if (this->readConnection_->isConnected())
        {
            this->accountReconnects_.insert(channelName);
            this->joinBucket_->send(channelName);
        }
        else
        {
            this->readConnection_->close();
            this->accountReconnects_.insert(channelName);
            this->initializeConnection(this->readConnection_.get(),
                                       ConnectionType::Read);
        }
        return;
    }

    const bool wasAnonymousFallback = channel->anonymousFallback_;
    if (wasAnonymousFallback)
    {
        channel->setAnonymousFallback(false);
        this->partUnusedAnonymousChannel(channelName);
    }

    const bool anonymousRead = this->usesAnonymousReads(*channel);
    this->cancelJoinAttempt(channelName, anonymousRead);

    bool connectionReady = false;
    std::uint64_t expectedReconnectGeneration = 0;
    {
        std::lock_guard<std::mutex> lock(this->connectionMutex_);
        auto *connection = anonymousRead
                               ? this->anonymousConnectionFor(channelName)
                               : this->readConnection_.get();
        connectionReady = connection && connection->isConnected();
        if (connectionReady && wasAnonymousFallback && !anonymousRead)
        {
            this->joinBucket_->send(channelName);
            return;
        }
        if (connectionReady)
        {
            expectedReconnectGeneration = channel->expectReconnectPart();
            connection->sendRaw("PART #" + channelName);
        }
    }

    if (!connectionReady)
    {
        if (anonymousRead)
        {
            this->reconnectAnonymousChannels();
        }
        else
        {
            this->connect();
        }
        return;
    }

    QTimer::singleShot(
        250, this,
        [this, weak = std::weak_ptr(channel), channelName, anonymous,
         anonymousRead] {
            auto current = weak.lock();
            if (!current)
            {
                return;
            }

            {
                std::lock_guard<std::mutex> lock(this->channelMutex);
                const auto &channelMap =
                    anonymous ? this->anonymousChannels : this->channels;
                const auto it = channelMap.find(channelName);
                const auto mapped =
                    it == channelMap.end() ? nullptr : it->lock();
                if (!mapped || mapped.get() != current.get())
                {
                    return;
                }
            }

            bool connectionReady = false;
            {
                std::lock_guard<std::mutex> lock(this->connectionMutex_);
                auto *connection =
                    anonymousRead ? this->anonymousConnectionFor(channelName)
                                  : this->readConnection_.get();
                connectionReady = connection && connection->isConnected();
                if (connectionReady)
                {
                    auto *bucket = this->joinBucket(anonymousRead, channelName);
                    if (bucket)
                    {
                        bucket->send(channelName);
                        return;
                    }
                    connectionReady = false;
                }
            }

            if (anonymousRead)
            {
                this->reconnectAnonymousChannels();
            }
            else if (!connectionReady)
            {
                this->connect();
            }
        });

    QTimer::singleShot(
        10000, this,
        [weak = std::weak_ptr(channel), expectedReconnectGeneration] {
            if (auto current = weak.lock())
            {
                current->clearExpectedReconnectPart(
                    expectedReconnectGeneration);
            }
        });
}

void TwitchIrcServer::reconnectAnonymousChannels()
{
    this->clearJoinAttempts(true);
    for (auto *connection : this->anonymousJoinBuckets_.keys())
    {
        connection->close();
    }
    this->startedAnonymousReadConnections_.clear();
    QTimer::singleShot(0, this, [this] {
        this->ensureAnonymousReadConnection();
    });
}

bool TwitchIrcServer::usesAnonymousReads(const TwitchChannel &channel) const
{
    return this->readConnectionMode_ !=
               TwitchReadConnectionMode::Authenticated ||
           channel.isReadingAnonymously();
}

IrcConnection *TwitchIrcServer::anonymousConnectionFor(const QString &name)
{
    if (auto *connection = this->anonymousReadAssignments_.value(name))
    {
        return connection;
    }
    auto *connection = this->anonymousReadConnection_.get();
    if (this->readConnectionMode_ ==
        TwitchReadConnectionMode::AnonymousParallel)
    {
        connection = nullptr;
        for (auto *candidate : this->anonymousJoinBuckets_.keys())
        {
            if (this->anonymousReadAssignments_.values().count(candidate) <
                JOIN_RATELIMIT_BUDGET)
            {
                connection = candidate;
                break;
            }
        }
        if (!connection)
        {
            connection = new IrcConnection(this);
            this->configureAnonymousConnection(connection);
        }
    }
    this->anonymousReadAssignments_.insert(name, connection);
    return connection;
}

RatelimitBucket *TwitchIrcServer::joinBucket(bool anonymous,
                                             const QString &name)
{
    if (!anonymous)
    {
        return this->joinBucket_.get();
    }
    return this->anonymousJoinBuckets_.value(
        this->anonymousConnectionFor(name));
}

void TwitchIrcServer::configureAnonymousConnection(IrcConnection *connection)
{
    auto *bucket = new RatelimitBucket(
        JOIN_RATELIMIT_BUDGET, JOIN_RATELIMIT_COOLDOWN,
        [this, connection](const QString &name) {
            if (!name.startsWith('/') && connection->isConnected() &&
                this->anonymousReadAssignments_.value(name) == connection &&
                !this->readChannels(true, name).empty())
            {
                connection->sendRaw("JOIN #" + name);
                this->sentJoin(name, true);
            }
        },
        connection);
    this->anonymousJoinBuckets_.insert(connection, bucket);
    QObject::connect(connection, &Communi::IrcConnection::messageReceived, this,
                     [this](auto *message) {
                         this->readConnectionMessageReceived(message, true);
                     });
    QObject::connect(connection,
                     &Communi::IrcConnection::privateMessageReceived, this,
                     [this](auto *message) {
                         this->privateMessageReceived(message, true);
                     });
    QObject::connect(connection, &Communi::IrcConnection::connected, this,
                     [this, connection] {
                         this->onAnonymousReadConnected(connection);
                     });
    QObject::connect(
        connection, &Communi::IrcConnection::disconnected, this,
        [this, connection] {
            this->startedAnonymousReadConnections_.remove(connection);
            this->onAnonymousDisconnected(connection);
        });
    this->signalHolder.managedConnect(connection->connectionLost,
                                      [connection](bool) {
                                          connection->smartReconnect();
                                      });
    this->signalHolder.managedConnect(
        connection->heartbeat, [this, connection] {
            this->markAnonymousChannelsConnected(connection);
        });
}

void TwitchIrcServer::refreshModeratedChannels()
{
    auto account = getApp()->getAccounts()->twitch.getCurrent();
    CancellationToken token{false};
    this->moderatedChannelsToken_ = token;
    if (account->isAnon())
    {
        return;
    }
    getHelix()->getModeratedChannels(
        account->getUserId(),
        [this, account](const auto &logins) {
            if (getApp()->getAccounts()->twitch.getCurrent() != account)
            {
                return;
            }
            this->moderatedChannels_ = logins;
            this->forEachChannel([&](const auto &channel) {
                auto *tc = dynamic_cast<TwitchChannel *>(channel.get());
                if (tc && !tc->isReadingAnonymously() && !tc->isBroadcaster())
                {
                    tc->setMod(logins.contains(tc->getName()));
                }
            });
        },
        [](const QString &error) {
            qCWarning(chatterinoTwitch)
                << "Failed to fetch moderated channels:" << error;
        },
        std::move(token));
}

void TwitchIrcServer::open(ConnectionType type)
{
    std::lock_guard<std::mutex> lock(this->connectionMutex_);

    if (type == ConnectionType::Write)
    {
        this->writeConnection_->open();
    }
    if (type == ConnectionType::Read)
    {
        this->readConnection_->open();
    }
    if (type == ConnectionType::AnonymousRead)
    {
        this->anonymousReadConnection_->open();
    }
}

}
