#include "providers/cyextv/CyexTvData.hpp"

#include "messages/Image.hpp"
#include "providers/cyextv/CyexTvPaint.hpp"

#include <QJsonArray>
#include <QUrl>

#include <algorithm>
#include <array>
#include <cmath>

namespace chatterino::cyextv {

using namespace Qt::Literals::StringLiterals;

namespace {

constexpr qsizetype MAX_SHADOWS = 3;
constexpr double MAX_SHADOW_OFFSET = 8.0;
constexpr double MAX_SHADOW_RADIUS = 8.0;

/// Builds the images for an emote or badge that is `height` pixels high at 1x.
/// Without `animate`, animated ones use their still files.
ImageSet parseImages(const QJsonArray &files, int height, bool animate = true)
{
    // Images that don't move only have normal files
    const bool useStill =
        !animate && std::ranges::any_of(files, [](const auto &file) {
            return file.toObject()["is_static"_L1].toBool();
        });
    std::array<ImagePtr, 4> images;
    images.fill(getEmptyImagePtr());

    for (const auto value : files)
    {
        const auto file = value.toObject();
        const auto scale = file["scale"_L1].toInt();
        const auto url = file["url"_L1].toString();
        const QSize size(file["width"_L1].toInt(), file["height"_L1].toInt());
        // WebP is always available, for still and for animated images
        if (file["format"_L1].toString() != u"webp" ||
            file["is_static"_L1].toBool() != useStill || scale < 1 ||
            scale > 4 || size.width() <= 0 || size.height() <= 0 ||
            size.width() > 8192 || size.height() > 8192 ||
            size.width() > size.height() * 16 || !isCdnUrl(url))
        {
            continue;
        }
        images.at(static_cast<size_t>(scale) - 1) = Image::fromUrl(
            {url}, static_cast<qreal>(height) / size.height(), size);
    }

    // ImageSet expects the images it has to come first
    std::ranges::stable_partition(images, [](const auto &image) {
        return !image->isEmpty();
    });
    return {images[0], images[1], images[2], images[3]};
}

EmotePtr parseEmote(const QJsonObject &entry, const QString &kind)
{
    const auto data = entry["emote"_L1].toObject();
    const auto name = entry["name"_L1].toString();
    const auto id = data["id"_L1].toString();
    if (name.isEmpty() || name.contains(u' ') || id.isEmpty())
    {
        return nullptr;
    }

    auto images = parseImages(data["files"_L1].toArray(), 32);
    if (images.getImage1()->isEmpty())
    {
        return nullptr;
    }

    const auto originalName = data["name"_L1].toString();
    const bool aliased = !originalName.isEmpty() && originalName != name;
    const auto author =
        data["owner"_L1].toObject()["display_name"_L1].toString();

    QString tooltip = name.toHtmlEscaped();
    if (aliased)
    {
        tooltip += u"<br>Alias of " + originalName.toHtmlEscaped();
    }
    tooltip += u"<br>" + kind + u" cyex.tv Emote";
    if (!author.isEmpty())
    {
        tooltip += u"<br>By: " + author.toHtmlEscaped();
    }

    QStringList tags;
    for (const auto tag : data["tags"_L1].toArray())
    {
        tags.append(tag.toString());
    }

    return std::make_shared<const Emote>(Emote{
        .name = {name},
        .images = std::move(images),
        .tooltip = {tooltip},
        .homePage = {u"https://cyex.tv/emotes/" + id},
        .zeroWidth = entry["zero_width"_L1].toBool() ||
                     data["flags"_L1].toObject()["zero_width"_L1].toBool(),
        .id = {id},
        .author = {author},
        .baseName =
            aliased ? std::optional(EmoteName{originalName}) : std::nullopt,
        .tags = tags,
    });
}

std::vector<PaintDropShadow> parseShadows(const QJsonObject &json)
{
    std::vector<PaintDropShadow> shadows;
    for (const auto value : json["shadows"_L1].toArray())
    {
        const auto shadow = value.toObject();
        const auto shadowColor = parseColor(shadow["color"_L1].toString());
        if (!shadowColor || std::ssize(shadows) >= MAX_SHADOWS)
        {
            continue;
        }
        const auto offset = [&](QLatin1StringView key) {
            return static_cast<float>(std::clamp(
                shadow[key].toDouble(), -MAX_SHADOW_OFFSET, MAX_SHADOW_OFFSET));
        };
        // A shadow without a radius is a hard one, which PaintDropShadow
        // would treat as no shadow.
        shadows.emplace_back(
            offset("x"_L1), offset("y"_L1),
            static_cast<float>(std::clamp(shadow["radius"_L1].toDouble(), 0.1,
                                          MAX_SHADOW_RADIUS)),
            *shadowColor);
    }
    return shadows;
}

QGradientStops parseStops(const QJsonObject &json)
{
    QGradientStops stops;
    for (const auto value : json["stops"_L1].toArray())
    {
        const auto stop = value.toObject();
        if (const auto stopColor = parseColor(stop["color"_L1].toString()))
        {
            stops.append(
                {std::clamp(stop["at"_L1].toDouble(), 0.0, 1.0), *stopColor});
        }
    }
    std::ranges::stable_sort(stops, {}, &QGradientStop::first);
    return stops;
}

/// Empty if there is no usable image
QString parsePaintImage(const QJsonObject &json)
{
    // All sizes of a paint are the same picture, so take the first one
    for (const auto value : json["image"_L1].toObject()["files"_L1].toArray())
    {
        const auto file = value.toObject();
        const auto url = file["url"_L1].toString();
        if (file["format"_L1].toString() == u"webp" &&
            !file["is_static"_L1].toBool() && isCdnUrl(url))
        {
            return url;
        }
    }
    return {};
}

std::shared_ptr<Paint> parsePaint(const QJsonObject &json)
{
    const auto id = json["id"_L1].toString();
    const auto name = json["name"_L1].toString();
    const auto kind = json["kind"_L1].toString();
    const auto color = parseColor(json["color"_L1].toString());
    const auto repeat = json["repeat"_L1].toBool();
    if (id.isEmpty())
    {
        return nullptr;
    }

    auto shadows = parseShadows(json);

    if (kind == u"image")
    {
        if (const auto url = parsePaintImage(json); !url.isEmpty())
        {
            return std::make_shared<CyexTvImagePaint>(
                name, id, color, Image::fromUrl({url}), repeat,
                std::move(shadows));
        }
    }

    auto stops = parseStops(json);

    if (stops.size() >= 2 && kind == u"linear_gradient")
    {
        return std::make_shared<CyexTvLinearPaint>(
            name, id, color, std::move(stops), repeat,
            static_cast<float>(std::fmod(json["angle"_L1].toDouble(90), 360.0)),
            std::move(shadows));
    }
    if (stops.size() >= 2 && kind == u"radial_gradient")
    {
        return std::make_shared<CyexTvRadialPaint>(
            name, id, color, std::move(stops), repeat,
            json["shape"_L1].toString() == u"ellipse", std::move(shadows));
    }
    if (color)
    {
        return std::make_shared<CyexTvPaint>(name, id, color,
                                             std::move(shadows));
    }
    return nullptr;
}

EmotePtr parseBadge(const QJsonObject &json, bool animate)
{
    const auto id = json["id"_L1].toString();
    const auto name = json["name"_L1].toString();
    auto images = parseImages(json["image"_L1].toObject()["files"_L1].toArray(),
                              18, animate);
    if (id.isEmpty() || images.getImage1()->isEmpty())
    {
        return nullptr;
    }
    return std::make_shared<const Emote>(Emote{
        .name = {u"cyextv:" + name},
        .images = std::move(images),
        .tooltip = {name.toHtmlEscaped()},
        .homePage = {u"https://cyex.tv"_s},
        .id = {id},
    });
}

}  // namespace

QString platformName(Platform platform)
{
    return platform == Platform::Kick ? u"kick"_s : u"twitch"_s;
}

bool isCdnUrl(const QString &url)
{
    const QUrl parsed(url, QUrl::StrictMode);
    return url.size() <= 2048 && parsed.isValid() &&
           parsed.scheme() == u"https" && parsed.host() == u"cdn.cyex.tv" &&
           parsed.port() == -1 && parsed.userInfo().isEmpty();
}

std::optional<QColor> parseColor(const QString &text)
{
    if ((text.size() != 7 && text.size() != 9) || !text.startsWith(u'#'))
    {
        return std::nullopt;
    }
    bool ok = false;
    auto value = QStringView(text).sliced(1).toUInt(&ok, 16);
    if (!ok)
    {
        return std::nullopt;
    }
    int alpha = 255;
    if (text.size() == 9)
    {
        alpha = static_cast<int>(value & 0xFFU);
        value >>= 8U;
    }
    return QColor(static_cast<int>((value >> 16U) & 0xFFU),
                  static_cast<int>((value >> 8U) & 0xFFU),
                  static_cast<int>(value & 0xFFU), alpha);
}

ChannelInfo parseChannel(const QJsonObject &json)
{
    const auto modifiers = json["modifiers"_L1].toString();
    return {
        .setId = json["active_set_id"_L1].toString(),
        .allowPersonalEmotes = json["allow_personal_emotes"_L1].toBool(true),
        .modifiers = modifiers == u"off"     ? ModifierMode::Off
                     : modifiers == u"still" ? ModifierMode::Still
                                             : ModifierMode::All,
    };
}

EmoteSet parseEmoteSet(const QJsonObject &json, const QString &kind)
{
    auto emotes = std::make_shared<EmoteMap>();
    for (const auto entry : json["emotes"_L1].toArray())
    {
        if (auto emote = parseEmote(entry.toObject(), kind))
        {
            emotes->emplace(emote->name, emote);
        }
    }
    return {
        .id = json["id"_L1].toString(),
        .name = json["name"_L1].toString(),
        .emotes = std::move(emotes),
    };
}

Catalog parseCatalog(const QJsonObject &json, bool animateBadges)
{
    Catalog catalog;
    for (const auto value : json["badges"_L1].toArray())
    {
        if (auto badge = parseBadge(value.toObject(), animateBadges))
        {
            catalog.badges.emplace(badge->id.string, badge);
        }
    }
    for (const auto value : json["paints"_L1].toArray())
    {
        const auto object = value.toObject();
        if (auto paint = parsePaint(object))
        {
            catalog.paints.emplace(object["id"_L1].toString(),
                                   std::move(paint));
        }
    }
    for (const auto value : json["fonts"_L1].toArray())
    {
        const auto object = value.toObject();
        NameFont font{
            .id = object["id"_L1].toString(),
            .url = object["url"_L1].toString(),
        };
        if (!font.id.isEmpty() && isCdnUrl(font.url))
        {
            catalog.fonts.emplace(font.id, font);
        }
    }
    return catalog;
}

std::unordered_map<QString, UserCosmetics> parseUserCosmetics(
    const QJsonObject &json)
{
    std::unordered_map<QString, UserCosmetics> users;
    for (const auto value : json["users"_L1].toArray())
    {
        const auto user = value.toObject();
        UserCosmetics shown{
            .badgeId = user["badge_id"_L1].toString(),
            .paintId = user["paint_id"_L1].toString(),
            .fontId = user["font_id"_L1].toString(),
        };
        if (shown != UserCosmetics{})
        {
            users.insert_or_assign(user["platform_user_id"_L1].toString(),
                                   std::move(shown));
        }
    }
    return users;
}

std::optional<UserCosmetics> parseChangedCosmetics(const QJsonObject &json)
{
    for (const auto key : {"badge_id"_L1, "paint_id"_L1, "font_id"_L1})
    {
        const auto id = json[key];
        if (!id.isString() && !id.isNull())
        {
            return std::nullopt;
        }
    }
    return UserCosmetics{
        .badgeId = json["badge_id"_L1].toString(),
        .paintId = json["paint_id"_L1].toString(),
        .fontId = json["font_id"_L1].toString(),
    };
}

QString parseAvatar(const QJsonObject &json, const QString &userId)
{
    for (const auto value : json["users"_L1].toArray())
    {
        const auto user = value.toObject();
        if (user["platform_user_id"_L1].toString() != userId)
        {
            continue;
        }
        const auto custom = user["custom"_L1].toObject();
        // The largest size is last
        const auto file = custom["sizes"_L1].toArray().last().toObject();
        auto url = custom["animated_preferred"_L1].toBool()
                       ? file["animated_url"_L1].toString()
                       : QString{};
        if (url.isEmpty())
        {
            url = file["static_url"_L1].toString();
        }
        return isCdnUrl(url) ? url : QString{};
    }
    return {};
}

std::unordered_map<QString, std::shared_ptr<const EmoteMap>>
    parsePersonalEmotes(const QJsonObject &json)
{
    std::unordered_map<QString, std::shared_ptr<const EmoteMap>> eventSets;
    for (const auto value : json["event_sets"_L1].toArray())
    {
        const auto set = parseEmoteSet(value.toObject(), u"Event"_s);
        eventSets.emplace(set.id, set.emotes);
    }

    std::unordered_map<QString, std::shared_ptr<EmoteMap>> merged;
    const auto add = [&](const QString &user,
                         const std::shared_ptr<const EmoteMap> &emotes) {
        auto &target = merged[user];
        if (!target)
        {
            target = std::make_shared<EmoteMap>();
        }
        // This doesn't replace emotes that are already there
        target->insert(emotes->begin(), emotes->end());
    };
    for (const auto value : json["sets"_L1].toArray())
    {
        const auto entry = value.toObject();
        add(entry["platform_user_id"_L1].toString(),
            parseEmoteSet(entry["set"_L1].toObject(), u"Personal"_s).emotes);
    }
    for (const auto value : json["event_holders"_L1].toArray())
    {
        const auto holder = value.toObject();
        for (const auto id : holder["set_ids"_L1].toArray())
        {
            if (const auto it = eventSets.find(id.toString());
                it != eventSets.end())
            {
                add(holder["platform_user_id"_L1].toString(), it->second);
            }
        }
    }
    return {merged.begin(), merged.end()};
}

EmotePtr makeModifiedEmote(const EmotePtr &base, const QString &word,
                           Modifiers modifiers)
{
    auto emote = std::make_shared<Emote>(*base);
    emote->name = {word};
    emote->cyexTvModifiers = modifiers;
    if (modifiers.has(Modifier::Over))
    {
        emote->zeroWidth = true;
    }
    if (modifiers != Modifiers{})
    {
        emote->tooltip.string += u"<br>" + describeModifiers(modifiers);
    }
    return emote;
}

}  // namespace chatterino::cyextv
