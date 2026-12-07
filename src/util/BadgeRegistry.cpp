#include "util/BadgeRegistry.hpp"

#include "messages/Emote.hpp"
#include "providers/seventv/eventapi/Dispatch.hpp"
#include "util/Variant.hpp"

#include <QJsonArray>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>

namespace {

void clearIfEquals(auto &map, auto &&key, const auto &expectedID)
{
    const auto it = map.find(std::forward<decltype(key)>(key));
    if (it != map.end() && it->second == expectedID)
    {
        map.erase(it);
    }
}

}

namespace chatterino {

std::optional<EmotePtr> BadgeRegistry::getBadge(const UserId &id) const
{
    std::shared_lock lock(this->mutex_);

    auto it = this->badgeMap_.find(id.string);
    if (it != this->badgeMap_.end())
    {
        const auto badge = this->knownBadges_.find(it->second);
        if (badge != this->knownBadges_.end())
        {
            return badge->second;
        }
    }
    return std::nullopt;
}

std::optional<EmotePtr> BadgeRegistry::getKickBadge(uint64_t id) const
{
    std::shared_lock lock(this->mutex_);

    auto it = this->kickBadgeMap_.find(id);
    if (it != this->kickBadgeMap_.end())
    {
        const auto badge = this->knownBadges_.find(it->second);
        if (badge != this->knownBadges_.end())
        {
            return badge->second;
        }
    }
    return std::nullopt;
}

std::optional<EmotePtr> BadgeRegistry::getBadgeByID(const QString &id) const
{
    std::shared_lock lock(this->mutex_);
    const auto badge = this->knownBadges_.find(id);
    if (badge != this->knownBadges_.end())
    {
        return badge->second;
    }
    return std::nullopt;
}

bool BadgeRegistry::isBadgeAssigned(const QString &id) const
{
    std::shared_lock lock(this->mutex_);
    const auto matches = [&](const auto &entry) {
        return entry.second == id;
    };
    return std::ranges::any_of(this->badgeMap_, matches) ||
           std::ranges::any_of(this->kickBadgeMap_, matches);
}

std::uint64_t BadgeRegistry::beginAssignmentLookup(const UserId &userID)
{
    const std::unique_lock lock(this->mutex_);
    if (this->badgeMap_.contains(userID.string))
    {
        return 0;
    }
    const auto generation = ++this->nextAssignmentLookup_;
    this->assignmentLookups_.insert(userID.string,
                                    new std::uint64_t(generation));
    return generation;
}

void BadgeRegistry::assignBadgeToUser(const QString &badgeID,
                                      const UserId &userID,
                                      std::optional<std::uint64_t> lookup)
{
    const std::unique_lock lock(this->mutex_);
    const auto *pending = this->assignmentLookups_.object(userID.string);
    if (lookup && (!pending || *pending != *lookup))
    {
        return;
    }
    this->assignmentLookups_.remove(userID.string);
    this->badgeMap_[userID.string] = badgeID;
}

void BadgeRegistry::assignBadgeToUsers(
    const QString &badgeID, std::span<const seventv::eventapi::User> users)
{
    const std::unique_lock lock(this->mutex_);

    for (const auto &user : users)
    {
        std::visit(variant::Overloaded{
                       [&](const seventv::eventapi::TwitchUser &u) {
                           this->assignmentLookups_.remove(u.id);
                           this->badgeMap_[u.id] = badgeID;
                       },
                       [&](const seventv::eventapi::KickUser &u) {
                           this->kickBadgeMap_[u.id] = badgeID;
                       },
                   },
                   user);
    }
}

void BadgeRegistry::clearBadgeFromUser(const QString &badgeID,
                                       const UserId &userID)
{
    const std::unique_lock lock(this->mutex_);

    clearIfEquals(this->badgeMap_, userID.string, badgeID);
    this->assignmentLookups_.remove(userID.string);
}

void BadgeRegistry::clearBadgeFromUsers(
    const QString &badgeID, std::span<const seventv::eventapi::User> users)
{
    const std::unique_lock lock(this->mutex_);

    for (const auto &user : users)
    {
        std::visit(variant::Overloaded{
                       [&](const seventv::eventapi::TwitchUser &u) {
                           this->assignmentLookups_.remove(u.id);
                           clearIfEquals(this->badgeMap_, u.id, badgeID);
                       },
                       [&](const seventv::eventapi::KickUser &u) {
                           clearIfEquals(this->kickBadgeMap_, u.id, badgeID);
                       },
                   },
                   user);
    }
}

QString BadgeRegistry::registerBadge(const QJsonObject &badgeJson,
                                     bool updateExisting)
{
    const auto badgeID = this->idForBadge(badgeJson);

    const std::unique_lock lock(this->mutex_);

    const auto known = this->knownBadges_.find(badgeID);
    if (!updateExisting && known != this->knownBadges_.end())
    {
        return badgeID;
    }

    auto emote = this->createBadge(badgeID, badgeJson);
    if (!emote)
    {
        return badgeID;
    }

    if (known != this->knownBadges_.end() && *known->second == *emote)
    {
        return badgeID;
    }
    this->knownBadges_[badgeID] = std::move(emote);
    return badgeID;
}

}
