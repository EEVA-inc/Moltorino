#pragma once

#include <QDateTime>
#include <QString>

#include <cstdint>
#include <memory>
#include <optional>

namespace Communi {
class IrcMessage;
class IrcPrivateMessage;
}  // namespace Communi

namespace chatterino {

class Channel;
class TwitchChannel;
struct ChannelPointReward;
struct Message;
using MessagePtr = std::shared_ptr<const Message>;
enum class MessagePlatform : uint8_t;

namespace activityfeed {

void addFollow(TwitchChannel &channel, const QString &id, const QString &login,
               const QString &name, const QDateTime &followedAt);
void addUserNotice(const Communi::IrcMessage &message, TwitchChannel &channel);
void addCheer(const Communi::IrcPrivateMessage &message,
              TwitchChannel &channel);
void addRedemption(const ChannelPointReward &reward, TwitchChannel &channel);

enum class EventType {
    Follow,
    Share,
    Sub,
    GiftSub,
    /// Cheers, Kicks, Super Chats, TikTok gifts and donations
    Paid,
    Raid,
    Redemption,
    /// Watch streaks and bits badges
    Milestone,
};

void addPlatformEvent(Channel &source, const MessagePtr &message,
                      EventType type, double amount = -1);

/// Plural name for the right-click menu, like "gifted subs"
QString eventTypeName(EventType type);

}  // namespace activityfeed

}  // namespace chatterino
