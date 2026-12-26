#include "providers/twitch/ActivityFeed.hpp"

#include "Application.hpp"
#include "common/network/NetworkResult.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/ignores/IgnoreController.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "messages/MessageElement.hpp"
#include "providers/seventv/eventapi/Dispatch.hpp"
#include "providers/seventv/SeventvAPI.hpp"
#include "providers/seventv/SeventvBadges.hpp"
#include "providers/seventv/SeventvPaints.hpp"
#include "providers/twitch/ActivityChannel.hpp"
#include "providers/twitch/ChannelPointReward.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "providers/twitch/UserColor.hpp"
#include "singletons/Settings.hpp"
#include "util/Helpers.hpp"
#include "util/IrcHelpers.hpp"

#include <IrcMessage>
#include <QCache>
#include <QHash>
#include <QJsonObject>
#include <QSet>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace {

using namespace chatterino;

// Anonymous gifts are sent as this user ("AnAnonymousGifter")
constexpr auto ANONYMOUS_GIFTER_ID = "274598607";

struct ActivityUser {
    QString id;
    QString login;
    QString displayName;
    QColor color;
};

QString subPlanName(const QString &plan)
{
    if (plan.compare("Prime", Qt::CaseInsensitive) == 0)
    {
        return "Prime";
    }
    // msg-param-sub-plan is 1000, 2000 or 3000
    return "Tier " + (plan.isEmpty() ? QString("1") : plan.left(1));
}

// Sub upgrades and pay-it-forward gifts, shown with Twitch's own wording
const QSet<QString> OTHER_SUB_NOTICES{
    "giftpaidupgrade",     "anongiftpaidupgrade", "primepaidupgrade",
    "communitypayforward", "standardpayforward",
};

// The line already starts with the user's name, so drop it from system-msg
QString systemMessageAction(Communi::TagsRef tags, const ActivityUser &user)
{
    const auto text = parseTagString(tags.getOrEmpty("system-msg")).trimmed();
    for (const auto &name : {user.displayName, user.login})
    {
        if (!name.isEmpty() && text.startsWith(name + ' ', Qt::CaseInsensitive))
        {
            return text.mid(name.size() + 1);
        }
    }
    return text;
}

// Shared chat mirrors other channels' subs and cheers into this one
bool isFromSharedChat(Communi::TagsRef tags)
{
    if (tags.getOrEmpty("msg-id") == "sharedchatnotice")
    {
        return true;
    }
    auto roomId = tags.get("room-id");
    auto sourceRoomId = tags.get("source-room-id");
    return roomId.has_value() && sourceRoomId.has_value() &&
           *roomId != *sourceRoomId;
}

struct Line {
    ActivityUser user;
    QString action;
    activityfeed::EventType type{};
    double amount = -1;
    // the flag the same event gets in chat, so it's colored the same
    MessageFlag highlight = MessageFlag::None;
    // Follows and redemptions don't come with IRC tags, so they get no Twitch
    // badges, only the ones looked up by user id
    QVariantMap tags;
    QString userText;
    QTime time = QTime::currentTime();
};

MessagePtr build(TwitchChannel &channel, const Line &line)
{
    const auto &user = line.user;
    const auto &action = line.action;
    auto userText = line.userText;
    const auto type = line.type;
    const auto amount = line.amount;
    const auto highlight = line.highlight;
    const auto time = line.time;
    const auto tags = Communi::TagsRef(line.tags);

    const auto name =
        user.displayName.isEmpty() ? user.login : user.displayName;
    const auto userColor =
        twitch::getUserColor({
                                 .userLogin = user.login,
                                 .userID = user.id,
                                 .userDataController = getApp()->getUserData(),
                                 .channelChatters = &channel,
                                 .color = user.color,
                             })
            .value_or(MessageColor::Text);
    const auto isCurrentUser =
        user.id == getApp()->getAccounts()->twitch.getCurrent()->getUserId();

    MessageBuilder builder;
    builder
        .emplace<ChannelNameElement>(u'#' + channel.getName(),
                                     channel.channelAvatar())
        ->setLink({Link::JumpToChannel, channel.getName()});
    builder.emplace<TimestampElement>(time);
    builder->loginName = user.login;
    // Same badges and name paint as in chat, so the /vanity setup carries over
    builder.appendUserBadges(tags, &channel, user.id, isCurrentUser);
    builder.appendUsernameElement(user.login, user.displayName, userColor);
    // Twitch's own sub texts already end in a period or exclamation mark
    const bool needsColon =
        !userText.isEmpty() && !action.endsWith('.') && !action.endsWith('!');
    builder.emplace<TextElement>(needsColon ? action + ':' : action,
                                 MessageElementFlag::Text,
                                 MessageColor::System);
    builder.appendUserText(tags, &channel, user.id, userText,
                           type == activityfeed::EventType::Paid && amount > 0
                               ? static_cast<int>(amount)
                               : 0);

    builder->flags.set(MessageFlag::System);
    builder->flags.set(MessageFlag::DoNotTriggerNotification);
    if (highlight != MessageFlag::None)
    {
        builder->flags.set(highlight);
    }
    builder->userID = user.id;
    builder->channelName = channel.getName();
    builder->messageText = name + ' ' + action;
    if (!userText.isEmpty())
    {
        builder->messageText += (needsColon ? ": " : " ") + userText;
    }
    builder->searchText = builder->messageText;
    return builder.release();
}

// Calls done once the paint and badge are loaded, or after about 5 seconds
void whenCosmeticsLoaded(const QString &paintID, const QString &badgeID,
                         std::function<void()> done, int attempt = 0)
{
    auto *app = tryGetApp();
    if (!app || isAppAboutToQuit())
    {
        return;
    }
    const bool ready =
        (paintID.isEmpty() || app->getSeventvPaints()->getPaintByID(paintID)) &&
        (badgeID.isEmpty() ||
         app->getSeventvBadges()->getBadgeByID(badgeID).has_value());
    if (ready || attempt >= 10)
    {
        done();
        return;
    }
    QTimer::singleShot(
        500, qApp,
        [paintID, badgeID, done = std::move(done), attempt]() mutable {
            whenCosmeticsLoaded(paintID, badgeID, std::move(done), attempt + 1);
        });
}

// 7TV only tells clients about someone's paint and badge after it sees them
// active, so the first alert from a user could show without them. Users we
// know nothing about are looked up and their lines are drawn
// again with the result.
void loadSeventvCosmetics(const ActivityUser &user, std::function<void()> done)
{
    using Clock = std::chrono::steady_clock;
    static QCache<QString, Clock::time_point> lookedUp(2048);
    // lines waiting for a lookup that's still running
    static QHash<QString, std::vector<std::function<void()>>> waiting;

    if (auto it = waiting.find(user.id); it != waiting.end())
    {
        it->push_back(std::move(done));
        return;
    }

    auto *app = getApp();
    const auto *settings = getSettings();
    const auto *nextLookup = lookedUp.object(user.id);
    if (user.id.isEmpty() || user.login.isEmpty() ||
        user.id == ANONYMOUS_GIFTER_ID ||
        (nextLookup && Clock::now() < *nextLookup) ||
        (!settings->displaySevenTVPaints && !settings->showBadgesSevenTV) ||
        app->getSeventvPaints()->getPaint(user.login, false) ||
        app->getSeventvBadges()->getBadge({user.id}))
    {
        return;
    }
    lookedUp.insert(user.id, new Clock::time_point(Clock::time_point::max()));
    waiting[user.id].push_back(std::move(done));
    const auto paintLookup =
        app->getSeventvPaints()->beginTwitchAssignmentLookup(user.login);
    const auto badgeLookup =
        app->getSeventvBadges()->beginAssignmentLookup(UserId{user.id});

    app->getSeventvAPI()->getUserByTwitchID(
        user.id,
        [user, paintLookup, badgeLookup](const QJsonObject &json,
                                         const auto &) {
            auto callbacks = waiting.take(user.id);
            auto doneAll = [callbacks = std::move(callbacks)] {
                for (const auto &callback : callbacks)
                {
                    callback();
                }
            };

            const auto style = json["user"].toObject()["style"].toObject();
            const auto paintID = style["paint_id"].toString();
            const auto badgeID = style["badge_id"].toString();
            if (paintID.isEmpty() && badgeID.isEmpty())
            {
                return;
            }

            auto *app = tryGetApp();
            if (!app || isAppAboutToQuit())
            {
                return;
            }
            if (!paintID.isEmpty())
            {
                const seventv::eventapi::User seventvUser =
                    seventv::eventapi::TwitchUser(QJsonObject{
                        {"id", user.id},
                        {"username", user.login},
                    });
                app->getSeventvPaints()->assignPaintToUsers(
                    paintID, std::span(&seventvUser, 1), paintLookup);
            }
            if (!badgeID.isEmpty())
            {
                app->getSeventvBadges()->assignBadgeToUser(
                    badgeID, UserId{user.id}, badgeLookup);
                app->getSeventvBadges()->loadBadgeByID(badgeID);
            }
            whenCosmeticsLoaded(paintID, badgeID, std::move(doneAll));
        },
        [id = user.id](const NetworkResult &result) {
            waiting.remove(id);
            if (result.status() != 404)
            {
                lookedUp.insert(
                    id, new Clock::time_point(Clock::now() +
                                              std::chrono::seconds(30)));
            }
        });
}

void post(TwitchChannel &channel, const Line &line)
{
    auto targets = activityfeed::Feed::recipients(
        channel, line.type, MessagePlatform::AnyOrTwitch, line.user.login,
        line.user.id, line.amount);
    if (targets.empty() ||
        isIgnoredMessage({.message = line.userText,
                          .twitchUserID = line.user.id,
                          .isMod = channel.isMod(),
                          .isBroadcaster = channel.isBroadcaster()}))
    {
        return;
    }
    auto message = build(channel, line);
    auto context = MessageContext::Original;
    for (const auto &feed : targets)
    {
        feed->appendEvent(channel, message, line.type, line.amount, context);
        context = MessageContext::Repost;
    }
    loadSeventvCosmetics(
        line.user, [weak = channel.weakFromThis(), line, message] {
            auto source = weak.lock();
            if (!source)
            {
                return;
            }
            MessagePtr updated;
            for (const auto &feed : activityfeed::Feed::liveFeeds())
            {
                if (feed->eventType(message))
                {
                    if (!updated)
                    {
                        updated = build(*source, line);
                    }
                    feed->replaceMessage(message, updated);
                }
            }
        });
}

}  // namespace

namespace chatterino::activityfeed {

void addFollow(TwitchChannel &channel, const QString &id, const QString &login,
               const QString &name, const QDateTime &followedAt)
{
    post(channel, {.user = {.id = id, .login = login, .displayName = name},
                   .action = "followed",
                   .type = EventType::Follow,
                   .time = followedAt.toLocalTime().time()});
}

void addUserNotice(const Communi::IrcMessage &message, TwitchChannel &channel)
{
    const auto tags = message.tags();
    if (isFromSharedChat(tags))
    {
        return;
    }

    const auto kind = tags.getOrEmpty("msg-id");
    ActivityUser user{
        .id = tags.getOrEmpty("user-id"),
        .login = tags.getOrEmpty("login"),
        .displayName = tags.getOrEmpty("display-name"),
        .color = QColor::fromString(tags.getOrEmpty("color")),
    };
    if (user.id == ANONYMOUS_GIFTER_ID)
    {
        user.displayName = "An anonymous user";
    }
    const auto plan = subPlanName(tags.getOrEmpty("msg-param-sub-plan"));
    QString action;
    EventType type{};

    // For subs and gifts Twitch's own text is used where it exists, since it
    // has the total months, the streak when the user shares it and gift
    // totals, the same as on Twitch
    if (kind == "sub" || kind == "resub")
    {
        type = EventType::Sub;
        action = systemMessageAction(tags, user);
        if (action.isEmpty())
        {
            action = kind == "resub" ? "resubscribed" : "subscribed";
            action += plan == "Prime" ? " with Prime" : " at " + plan;
            const auto months =
                tags.getOrEmpty("msg-param-cumulative-months").toInt();
            if (months > 1)
            {
                action += QString(" (%1 months)").arg(months);
            }
        }
    }
    else if (kind == "subgift")
    {
        // Gift bombs send one submysterygift and then a subgift per
        // recipient, which would flood the feed
        if (tags.get("msg-param-community-gift-id").has_value())
        {
            return;
        }
        type = EventType::GiftSub;
        action = systemMessageAction(tags, user);
        if (action.isEmpty())
        {
            const auto recipient =
                tags.getOrEmpty("msg-param-recipient-display-name");
            const auto months =
                tags.getOrEmpty("msg-param-gift-months").toInt();
            action =
                months > 1
                    ? QString("gifted %1 months of %2 to %3")
                          .arg(QString::number(months), plan, recipient)
                    : QString("gifted a %1 sub to %2").arg(plan, recipient);
        }
    }
    else if (kind == "submysterygift")
    {
        type = EventType::GiftSub;
        action = systemMessageAction(tags, user);
        if (action.isEmpty())
        {
            const auto count =
                tags.getOrEmpty("msg-param-mass-gift-count").toInt();
            action = count > 1 ? QString("gifted %1 %2 subs")
                                     .arg(localizeNumbers(count), plan)
                               : QString("gifted a %1 sub").arg(plan);
        }
    }
    else if (kind == "raid")
    {
        type = EventType::Raid;
        user.login = tags.getOrEmpty("msg-param-login");
        user.displayName = tags.getOrEmpty("msg-param-displayName");
        const auto viewers = tags.getOrEmpty("msg-param-viewerCount").toInt();
        action = QString("raided with %1 %2")
                     .arg(localizeNumbers(viewers),
                          viewers == 1 ? "viewer" : "viewers");
    }
    else if (kind == "bitsbadgetier")
    {
        type = EventType::Milestone;
        action = QString("earned the %1 bits badge")
                     .arg(localizeNumbers(
                         tags.getOrEmpty("msg-param-threshold").toInt()));
    }
    else if (kind == "viewermilestone" || kind == "charitydonation" ||
             OTHER_SUB_NOTICES.contains(kind))
    {
        type = kind == "viewermilestone"     ? EventType::Milestone
               : kind == "charitydonation"   ? EventType::Paid
               : kind.endsWith("payforward") ? EventType::GiftSub
                                             : EventType::Sub;
        action = systemMessageAction(tags, user);
        if (action.isEmpty())
        {
            return;
        }
    }
    else
    {
        return;
    }

    post(channel,
         {
             .user = user,
             .action = action,
             .type = type,
             .highlight = kind == "viewermilestone" ? MessageFlag::WatchStreak
                                                    : MessageFlag::Subscription,
             .tags = tags.raw(),
             .userText = message.parameters().value(1),
         });
}

void addCheer(const Communi::IrcPrivateMessage &message, TwitchChannel &channel)
{
    const auto tags = message.tags();
    const auto bits = tags.getOrEmpty("bits").toInt();
    if (bits <= 0 || isFromSharedChat(tags))
    {
        return;
    }

    post(channel,
         {
             .user =
                 {
                     .id = tags.getOrEmpty("user-id"),
                     .login = message.nick(),
                     .displayName = tags.getOrEmpty("display-name"),
                     .color = QColor::fromString(tags.getOrEmpty("color")),
                 },
             .action =
                 bits == 1
                     ? QString("cheered 1 bit")
                     : QString("cheered %1 bits").arg(localizeNumbers(bits)),
             .type = EventType::Paid,
             .amount = static_cast<double>(bits),
             .tags = tags.raw(),
             .userText = message.content(),
         });
}

void addRedemption(const ChannelPointReward &reward, TwitchChannel &channel)
{
    QString action = "redeemed " + reward.title;
    if (reward.cost > 0)
    {
        action += QString(" for %1 %2")
                      .arg(localizeNumbers(reward.cost),
                           reward.isBits ? "bits" : "points");
    }

    post(channel, {
                      .user =
                          {
                              .id = reward.redeemedBy.id,
                              .login = reward.redeemedBy.login,
                              .displayName = reward.redeemedBy.displayName,
                          },
                      .action = action,
                      .type = EventType::Redemption,
                      .highlight = MessageFlag::RedeemedChannelPointReward,
                      .userText = reward.userInput,
                  });
}

void addPlatformEvent(Channel &source, const MessagePtr &message,
                      EventType type, double amount)
{
    if (!message)
    {
        return;
    }
    auto context = MessageContext::Original;
    for (const auto &feed :
         Feed::recipients(source, type, message->platform, message->loginName,
                          message->userID, amount))
    {
        feed->appendEvent(source, message, type, amount, context);
        context = MessageContext::Repost;
    }
}

QString eventTypeName(EventType type)
{
    switch (type)
    {
        case EventType::Follow:
            return "follows";
        case EventType::Share:
            return "shares";
        case EventType::Sub:
            return "subs";
        case EventType::GiftSub:
            return "gifted subs";
        case EventType::Paid:
            return "cheers and donations";
        case EventType::Raid:
            return "raids and hosts";
        case EventType::Redemption:
            return "redemptions";
        case EventType::Milestone:
            return "watch streaks and badges";
    }
    return {};
}

}  // namespace chatterino::activityfeed
