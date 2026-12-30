#pragma once

#include "messages/Emote.hpp"
#include "providers/cyextv/CyexTvModifiers.hpp"

#include <QColor>
#include <QHash>
#include <QJsonObject>
#include <QString>

#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace chatterino {
class Paint;
}

namespace chatterino::cyextv {

enum class Platform : uint8_t {
    Twitch,
    Kick,
};

/// The name the API uses, "twitch" or "kick"
QString platformName(Platform platform);

/// A channel or a user: their ID on the platform
struct PlatformId {
    Platform platform{};
    QString id;

    bool operator==(const PlatformId &) const = default;
};

struct PlatformIdHash {
    size_t operator()(const PlatformId &value) const noexcept
    {
        return qHashMulti(0, static_cast<uint8_t>(value.platform), value.id);
    }
};

template <typename T>
using PlatformMap = std::unordered_map<PlatformId, T, PlatformIdHash>;

struct ChannelInfo {
    /// Empty if the channel has no active set
    QString setId;
    bool allowPersonalEmotes = true;
    ModifierMode modifiers = ModifierMode::All;
};

struct EmoteSet {
    QString id;
    QString name;
    std::shared_ptr<const EmoteMap> emotes = EMPTY_EMOTE_MAP;
};

struct NameFont {
    QString id;
    QString url;
};

struct Catalog {
    std::unordered_map<QString, EmotePtr> badges;
    std::unordered_map<QString, std::shared_ptr<Paint>> paints;
    std::unordered_map<QString, NameFont> fonts;
};

/// What a user picked to show. Empty IDs mean nothing.
struct UserCosmetics {
    QString badgeId;
    QString paintId;
    QString fontId;

    bool operator==(const UserCosmetics &) const = default;
};

/// Whether `url` is a file on cyex.tv's CDN. Nothing else is ever loaded.
bool isCdnUrl(const QString &url);

/// Reads #RRGGBB and #RRGGBBAA. (QColor expects the alpha first)
std::optional<QColor> parseColor(const QString &text);

ChannelInfo parseChannel(const QJsonObject &json);

/// `kind` is shown in the emotes' tooltips, e.g. "Channel"
EmoteSet parseEmoteSet(const QJsonObject &json, const QString &kind);

Catalog parseCatalog(const QJsonObject &json, bool animateBadges);

/// Users that show something, by their platform ID
std::unordered_map<QString, UserCosmetics> parseUserCosmetics(
    const QJsonObject &json);

/// What a user shows according to a `user.cosmetics_updated` event. Returns
/// nothing if the event doesn't say it.
std::optional<UserCosmetics> parseChangedCosmetics(const QJsonObject &json);

/// The address of the avatar the user picked. Empty if they don't have one.
QString parseAvatar(const QJsonObject &json, const QString &userId);

/// The emotes each user can use anywhere, by their platform ID. A user's own
/// set wins over the event sets they earned, and newer events over older ones.
std::unordered_map<QString, std::shared_ptr<const EmoteMap>>
    parsePersonalEmotes(const QJsonObject &json);

/// A copy of `base` as typed in chat (`word`), with the modifiers applied
EmotePtr makeModifiedEmote(const EmotePtr &base, const QString &word,
                           Modifiers modifiers);

}  // namespace chatterino::cyextv
