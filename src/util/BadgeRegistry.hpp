#pragma once

#include "common/Aliases.hpp"

#include <QCache>
#include <QJsonObject>

#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <span>
#include <variant>

namespace chatterino {

namespace seventv::eventapi {
struct TwitchUser;
struct KickUser;
using User = std::variant<TwitchUser, KickUser>;
}

struct Emote;
using EmotePtr = std::shared_ptr<const Emote>;

class BadgeRegistry
{
public:
    virtual ~BadgeRegistry() = default;

    std::optional<EmotePtr> getBadge(const UserId &id) const;

    std::optional<EmotePtr> getKickBadge(uint64_t id) const;
    std::optional<EmotePtr> getBadgeByID(const QString &id) const;

    void assignBadgeToUser(const QString &badgeID, const UserId &userID,
                           std::optional<std::uint64_t> lookup = {});
    std::uint64_t beginAssignmentLookup(const UserId &userID);

    void assignBadgeToUsers(const QString &badgeID,
                            std::span<const seventv::eventapi::User> users);

    void clearBadgeFromUser(const QString &badgeID, const UserId &userID);

    void clearBadgeFromUsers(const QString &badgeID,
                             std::span<const seventv::eventapi::User> users);

    QString registerBadge(const QJsonObject &badgeJson,
                          bool updateExisting = true);

protected:
    BadgeRegistry() = default;
    bool isBadgeAssigned(const QString &id) const;

    virtual QString idForBadge(const QJsonObject &badgeJson) const = 0;
    virtual EmotePtr createBadge(const QString &id,
                                 const QJsonObject &badgeJson) const = 0;

private:

    mutable std::shared_mutex mutex_;

    std::unordered_map<QString, QString> badgeMap_;
    QCache<QString, std::uint64_t> assignmentLookups_{2048};
    std::uint64_t nextAssignmentLookup_ = 0;

    std::unordered_map<uint64_t, QString> kickBadgeMap_;

    std::unordered_map<QString, EmotePtr> knownBadges_;
};

}
