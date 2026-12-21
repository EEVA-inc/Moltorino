// SPDX-FileCopyrightText: 2022 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/seventv/SeventvEmotes.hpp"

#include "Application.hpp"
#include "common/Literals.hpp"
#include "common/network/NetworkResult.hpp"
#include "common/QLogging.hpp"
#include "messages/Emote.hpp"
#include "messages/Image.hpp"
#include "messages/ImageSet.hpp"
#include "messages/MessageBuilder.hpp"
#include "providers/kick/KickChannel.hpp"
#include "providers/seventv/eventapi/Dispatch.hpp"
#include "providers/seventv/SeventvAPI.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "singletons/Settings.hpp"
#include "util/Helpers.hpp"

#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QStringView>
#include <QThread>
#include <QTimer>

#include <array>
#include <atomic>
#include <chrono>
#include <utility>

/**
 * # References
 *
 * - EmoteSet: https://github.com/SevenTV/API/blob/a84e884b5590dbb5d91a5c6b3548afabb228f385/data/model/emote-set.model.go#L8-L18
 * - ActiveEmote: https://github.com/SevenTV/API/blob/a84e884b5590dbb5d91a5c6b3548afabb228f385/data/model/emote-set.model.go#L20-L27
 * - EmotePartial (emoteData): https://github.com/SevenTV/API/blob/a84e884b5590dbb5d91a5c6b3548afabb228f385/data/model/emote.model.go#L24-L34
 * - ImageHost: https://github.com/SevenTV/API/blob/a84e884b5590dbb5d91a5c6b3548afabb228f385/data/model/model.go#L36-L39
 * - ImageFile: https://github.com/SevenTV/API/blob/a84e884b5590dbb5d91a5c6b3548afabb228f385/data/model/model.go#L41-L48
 */
namespace {

using namespace chatterino;
using namespace seventv::eventapi;

// These declarations won't throw an exception.
const QString CHANNEL_HAS_NO_EMOTES("This channel has no 7TV channel emotes.");
const QString EMOTE_LINK_FORMAT("https://7tv.app/emotes/%1");
constexpr int CHANNEL_EMOTE_TIMEOUT_RETRY_DELAY_MS = 2000;
constexpr int CHANNEL_EMOTE_TIMEOUT_MAX_ATTEMPTS = 3;
constexpr std::chrono::minutes SEVENTV_DECODED_FRAME_CACHE_LIFETIME{4};

std::atomic<bool> allowAvifImages{false};
std::atomic<bool> avifSupportInitialized{false};

bool avifFormatSupported()
{
    static const bool supported =
        QImageReader::supportedImageFormats().contains(
            QByteArrayLiteral("avif"));
    return supported;
}

bool shouldAllowAvifImages()
{
    if (avifSupportInitialized.load(std::memory_order_acquire))
    {
        return allowAvifImages.load(std::memory_order_relaxed);
    }
    return getSettings()->allowAvifImages.getValue() && avifFormatSupported();
}

struct CreateEmoteResult {
    Emote emote;
    EmoteId id;
    EmoteName name;
    bool hasImages{};
};

EmotePtr cachedOrMake(Emote &&emote, const EmoteId &id)
{
    static WeakEmoteCache cache;
    static std::mutex mutex;
    static size_t newEntriesSinceSweep = 0;

    return cachedOrMakeEmotePtr(std::move(emote), cache, mutex,
                                newEntriesSinceSweep, id);
}

/**
  * This decides whether an emote should be displayed
  * as zero-width
  */
bool isZeroWidthActive(const QJsonObject &activeEmote)
{
    auto flags = SeventvActiveEmoteFlags(
        SeventvActiveEmoteFlag(activeEmote.value("flags").toInt()));
    return flags.has(SeventvActiveEmoteFlag::ZeroWidth);
}

QString kindToString(SeventvEmoteSetKind kind)
{
    switch (kind)
    {
        case SeventvEmoteSetKind::Global:
            return QStringLiteral("Global");
        case SeventvEmoteSetKind::Personal:
            return QStringLiteral("Personal");
        case SeventvEmoteSetKind::Channel:
            return QStringLiteral("Channel");
        default:
            return QStringLiteral("");
    }
}

Tooltip createTooltip(const QString &name, const QString &author,
                      SeventvEmoteSetKind kind)
{
    return Tooltip{QString("%1<br>%2 7TV Emote<br>By: %3")
                       .arg(name.toHtmlEscaped(), kindToString(kind),
                            author.isEmpty() ? "&lt;deleted&gt;"
                                             : author.toHtmlEscaped())};
}

Tooltip createAliasedTooltip(const QString &name, const QString &baseName,
                             const QString &author, SeventvEmoteSetKind kind)
{
    return Tooltip{QString("%1<br>Alias of %2<br>%3 7TV Emote<br>By: %4")
                       .arg(name.toHtmlEscaped(), baseName.toHtmlEscaped(),
                            kindToString(kind),
                            author.isEmpty() ? "&lt;deleted&gt;"
                                             : author.toHtmlEscaped())};
}

CreateEmoteResult createEmote(const QJsonObject &activeEmote,
                              const QJsonObject &emoteData,
                              SeventvEmoteSetKind kind)
{
    auto emoteId = EmoteId{activeEmote["id"].toString()};
    auto emoteName = EmoteName{activeEmote["name"].toString()};
    auto author =
        EmoteAuthor{emoteData["owner"].toObject()["display_name"].toString()};
    auto baseEmoteName = EmoteName{emoteData["name"].toString()};
    bool zeroWidth = isZeroWidthActive(activeEmote);
    bool aliasedName = emoteName != baseEmoteName;
    auto tooltip =
        aliasedName
            ? createAliasedTooltip(emoteName.string, baseEmoteName.string,
                                   author.string, kind)
            : createTooltip(emoteName.string, author.string, kind);
    auto imageSet = SeventvEmotes::createImageSet(emoteData, false);

    const auto tagsArray = emoteData["tags"].toArray();
    QStringList tags;
    tags.reserve(tagsArray.size());
    for (const auto tag : tagsArray)
    {
        tags.append(tag.toString());
    }

    auto emote = Emote({
        emoteName,
        imageSet,
        tooltip,
        Url{EMOTE_LINK_FORMAT.arg(emoteId.string)},
        zeroWidth,
        emoteId,
        author,
        makeConditionedOptional(aliasedName, baseEmoteName),
        tags,
    });

    return {emote, emoteId, emoteName, !emote.images.getImage1()->isEmpty()};
}

bool checkEmoteVisibility(const QJsonObject &emoteData,
                          SeventvEmoteSetKind kind)
{
    if (!emoteData["listed"].toBool() &&
        !getSettings()->showUnlistedSevenTVEmotes)
    {
        return false;
    }

    // Only add allowed emotes
    if (kind == SeventvEmoteSetKind::Personal &&
        !emoteData["state"].toArray().contains("PERSONAL"))
    {
        return false;
    }

    auto flags =
        SeventvEmoteFlags(SeventvEmoteFlag(emoteData["flags"].toInt()));
    return !flags.has(SeventvEmoteFlag::ContentTwitchDisallowed);
}

EmotePtr createUpdatedEmote(const EmotePtr &oldEmote,
                            const EmoteUpdateDispatch &dispatch,
                            SeventvEmoteSetKind kind)
{
    bool toNonAliased = oldEmote->baseName.has_value() &&
                        dispatch.emoteName == oldEmote->baseName->string;

    auto baseName = oldEmote->baseName.value_or(oldEmote->name);
    auto emote = std::make_shared<const Emote>(Emote({
        .name = EmoteName{dispatch.emoteName},
        .images = oldEmote->images,
        .tooltip = toNonAliased ? createTooltip(dispatch.emoteName,
                                                oldEmote->author.string, kind)
                                : createAliasedTooltip(
                                      dispatch.emoteName, baseName.string,
                                      oldEmote->author.string, kind),
        .homePage = oldEmote->homePage,
        .zeroWidth = oldEmote->zeroWidth,
        .id = oldEmote->id,
        .author = oldEmote->author,
        .baseName = makeConditionedOptional(!toNonAliased, baseName),
        .tags = oldEmote->tags,
        .modifierFlags = oldEmote->modifierFlags,
        .modifierPlacement = oldEmote->modifierPlacement,
        .modifierSource = oldEmote->modifierSource,
    }));
    return emote;
}

}  // namespace

namespace chatterino {

using namespace seventv::eventapi;
using namespace seventv::detail;
using namespace literals;

EmoteMap seventv::detail::parseEmotes(const QJsonArray &emoteSetEmotes,
                                      SeventvEmoteSetKind kind)
{
    auto emotes = EmoteMap();

    for (const auto &activeEmoteJson : emoteSetEmotes)
    {
        auto activeEmote = activeEmoteJson.toObject();
        auto emoteData = activeEmote["data"].toObject();

        if (emoteData.empty() || !checkEmoteVisibility(emoteData, kind))
        {
            continue;
        }

        auto result = createEmote(activeEmote, emoteData, kind);
        if (!result.hasImages)
        {
            // this shouldn't happen but if it does, it will crash,
            // so we don't add the emote
            qCDebug(chatterinoSeventv)
                << "Emote without images:" << activeEmote;
            continue;
        }
        auto ptr = cachedOrMake(std::move(result.emote), result.id);
        emotes[result.name] = ptr;
    }

    return emotes;
}

SeventvEmotes::SeventvEmotes()
    : global_(std::make_shared<EmoteMap>())
{
    getSettings()->allowAvifImages.connect(
        [](bool setting) {
            allowAvifImages.store(setting && avifFormatSupported(),
                                  std::memory_order_relaxed);
            avifSupportInitialized.store(true, std::memory_order_release);
        },
        this->managedConnections);

    getSettings()->enableSevenTVGlobalEmotes.connect(
        [this] {
            this->loadGlobalEmotes();
        },
        this->managedConnections, false);
}

SeventvEmotes::~SeventvEmotes()
{
    avifSupportInitialized.store(false, std::memory_order_release);
}

std::shared_ptr<const EmoteMap> SeventvEmotes::globalEmotes() const
{
    return this->global_.get();
}

std::optional<EmotePtr> SeventvEmotes::globalEmote(const EmoteName &name) const
{
    auto emotes = this->global_.get();
    auto it = emotes->find(name);

    if (it == emotes->end())
    {
        return std::nullopt;
    }
    return it->second;
}

void SeventvEmotes::loadGlobalEmotes()
{
    CancellationToken token(false);
    this->globalRequest_ = token;
    if (!Settings::instance().enableSevenTVGlobalEmotes)
    {
        this->setGlobalEmotes(EMPTY_EMOTE_MAP);
        return;
    }

    readProviderEmotesCache("global", "seventv", [this](auto jsonDoc) {
        auto emoteMap = parseEmotes(jsonDoc.object()["emotes"].toArray(),
                                    SeventvEmoteSetKind::Global);
        this->setGlobalEmotes(std::make_shared<EmoteMap>(std::move(emoteMap)));
    });

    qCDebug(chatterinoSeventv) << "Loading 7TV Global Emotes";

    auto *api = getApp()->getSeventvAPI();
    if (!api)
    {
        return;
    }

    api->getEmoteSet(
        u"global"_s,
        [this, token](const auto &json, const auto &raw) {
            if (token.isCancelled() || json.contains("error") ||
                !json["emotes"].isArray())
            {
                return;
            }
            writeProviderEmotesCache("global", "seventv", raw);
            QJsonArray parsedEmotes = json["emotes"].toArray();

            auto emoteMap =
                parseEmotes(parsedEmotes, SeventvEmoteSetKind::Global);
            qCDebug(chatterinoSeventv)
                << "Loaded" << emoteMap.size() << "7TV Global Emotes";
            this->setGlobalEmotes(
                std::make_shared<EmoteMap>(std::move(emoteMap)));
        },
        [](const auto &result) {
            qCWarning(chatterinoSeventv)
                << "Couldn't load 7TV global emotes" << result.getData();
        });
}

void SeventvEmotes::setGlobalEmotes(std::shared_ptr<const EmoteMap> emotes)
{
    this->global_.set(std::move(emotes));
}

namespace {

struct ChannelEmoteRequest {
    std::weak_ptr<Channel> channel;
    QString cacheKey;
    uint64_t kickID;
    std::function<void(EmoteMap &&, SeventvEmotes::ChannelInfo)> callback;
    bool manualRefresh;
    bool cacheHit;
    CancellationToken token;

    void start(int attempt = 1) const
    {
        if (this->token.isCancelled() || this->channel.expired() ||
            isAppAboutToQuit())
        {
            return;
        }

        auto success = [request = *this](const QJsonObject &json,
                                         const QByteArray &raw) {
            request.apply(json, raw);
        };
        auto error = [request = *this, attempt](const NetworkResult &result) {
            request.failed(result, attempt);
        };
        auto *api = getApp()->getSeventvAPI();
        if (!api)
        {
            return;
        }
        if (this->kickID != 0)
        {
            api->getUserByKickID(this->kickID, std::move(success),
                                 std::move(error), SeventvAPI::Retry::Caller);
        }
        else
        {
            api->getUserByTwitchID(this->cacheKey, std::move(success),
                                   std::move(error), SeventvAPI::Retry::Caller);
        }
    }

    void apply(const QJsonObject &json, const QByteArray &raw) const
    {
        auto shared = this->channel.lock();
        if (!shared || this->token.isCancelled() || json.contains("error"))
        {
            return;
        }

        const auto set = json["emote_set"];
        QJsonArray parsedEmotes;
        QString emoteSetID;
        if (set.isObject())
        {
            const auto setObj = set.toObject();
            const auto emotesVal = setObj["emotes"];
            emoteSetID = setObj["id"].toString();
            if (emotesVal.isArray())
            {
                parsedEmotes = emotesVal.toArray();
            }
            else if ((!emotesVal.isNull() && !emotesVal.isUndefined()) ||
                     emoteSetID.isEmpty())
            {
                return;
            }
        }
        else if (!set.isNull() &&
                 !(set.isUndefined() && json["user"].isObject()))
        {
            return;
        }

        const auto user = json["user"].toObject();
        const auto platform = this->kickID != 0 ? u"KICK"_s : u"TWITCH"_s;
        size_t connectionIndex = 0;
        for (const auto &connection : user["connections"].toArray())
        {
            if (connection.toObject()["platform"].toString() == platform)
            {
                break;
            }
            ++connectionIndex;
        }

        auto emotes = parseEmotes(parsedEmotes, SeventvEmoteSetKind::Channel);
        const bool empty = emotes.empty();
        writeProviderEmotesCache(this->cacheKey, "seventv", raw);
        if (this->callback)
        {
            this->callback(std::move(emotes), {user["id"].toString(),
                                               emoteSetID, connectionIndex});
        }
        if (this->manualRefresh)
        {
            shared->addSystemMessage(empty ? CHANNEL_HAS_NO_EMOTES
                                           : u"7TV channel emotes reloaded."_s);
        }
    }

    void failed(const NetworkResult &result, int attempt) const
    {
        auto shared = this->channel.lock();
        if (!shared || this->token.isCancelled())
        {
            return;
        }
        if (attempt == 1 && result.shouldRetryWithHttp1())
        {
            this->start(attempt + 1);
            return;
        }
        if (result.error() == QNetworkReply::TimeoutError &&
            attempt < CHANNEL_EMOTE_TIMEOUT_MAX_ATTEMPTS)
        {
            QTimer::singleShot(CHANNEL_EMOTE_TIMEOUT_RETRY_DELAY_MS,
                               [request = *this, attempt] {
                                   request.start(attempt + 1);
                               });
            return;
        }
        if (result.status() == 404)
        {
            this->apply(QJsonObject{{"emote_set", QJsonValue::Null}},
                        R"({"emote_set":null})");
            return;
        }

        qCWarning(chatterinoSeventv) << "Error fetching 7TV emotes for channel"
                                     << this->cacheKey << result.formatError();
        shared->addSystemMessage(
            u"Failed to fetch 7TV channel emotes. (Error: %1)"_s.arg(
                result.formatError()));
        if (this->cacheHit)
        {
            shared->addSystemMessage(u"Using cached 7TV emotes as fallback."_s);
        }
    }
};

}  // namespace

void SeventvEmotes::loadChannelEmotes(
    const std::weak_ptr<Channel> &channel, const QString &channelId,
    std::function<void(EmoteMap &&, ChannelInfo)> callback, bool manualRefresh,
    bool cacheHit, CancellationToken token)
{
    ChannelEmoteRequest request{
        .channel = channel,
        .cacheKey = channelId,
        .kickID = 0,
        .callback = std::move(callback),
        .manualRefresh = manualRefresh,
        .cacheHit = cacheHit,
        .token = std::move(token),
    };
    request.start();
}

void SeventvEmotes::loadKickChannelEmotes(
    const std::weak_ptr<KickChannel> &channel, uint64_t userID,
    std::function<void(EmoteMap &&, ChannelInfo)> callback, bool manualRefresh,
    bool cacheHit, CancellationToken token)
{
    ChannelEmoteRequest request{
        .channel = channel,
        .cacheKey = u"kick." % QString::number(userID),
        .kickID = userID,
        .callback = std::move(callback),
        .manualRefresh = manualRefresh,
        .cacheHit = cacheHit,
        .token = std::move(token),
    };
    request.start();
}

std::optional<EmotePtr> SeventvEmotes::addEmote(
    Atomic<std::shared_ptr<const EmoteMap>> &map,
    const EmoteAddDispatch &dispatch, SeventvEmoteSetKind kind)
{
    // Check for visibility first, so we don't copy the map.
    auto emoteData = dispatch.emoteJson["data"].toObject();
    if (emoteData.empty() || !checkEmoteVisibility(emoteData, kind))
    {
        return std::nullopt;
    }

    // This copies the map.
    EmoteMap updatedMap = *map.get();
    auto result = createEmote(dispatch.emoteJson, emoteData, kind);
    if (!result.hasImages)
    {
        // Incoming emote didn't contain any images, abort
        qCDebug(chatterinoSeventv)
            << "Emote without images:" << dispatch.emoteJson;
        return std::nullopt;
    }
    auto emote = std::make_shared<const Emote>(std::move(result.emote));
    updatedMap[result.name] = emote;
    map.set(std::make_shared<EmoteMap>(std::move(updatedMap)));

    return emote;
}

std::optional<EmotePtr> SeventvEmotes::updateEmote(
    Atomic<std::shared_ptr<const EmoteMap>> &map,
    const EmoteUpdateDispatch &dispatch, SeventvEmoteSetKind kind)
{
    auto oldMap = map.get();
    auto oldEmote = oldMap->findEmote(dispatch.emoteName, dispatch.emoteID);
    if (oldEmote == oldMap->end())
    {
        return std::nullopt;
    }

    // This copies the map.
    EmoteMap updatedMap = *map.get();
    updatedMap.erase(oldEmote->second->name);

    auto emote = createUpdatedEmote(oldEmote->second, dispatch, kind);
    updatedMap[emote->name] = emote;
    map.set(std::make_shared<EmoteMap>(std::move(updatedMap)));

    return emote;
}

std::optional<EmotePtr> SeventvEmotes::removeEmote(
    Atomic<std::shared_ptr<const EmoteMap>> &map,
    const EmoteRemoveDispatch &dispatch)
{
    // This copies the map.
    EmoteMap updatedMap = *map.get();
    auto it = updatedMap.findEmote(dispatch.emoteName, dispatch.emoteID);
    if (it == updatedMap.end())
    {
        // We already copied the map at this point and are now discarding the copy.
        // This is fine, because this case should be really rare.
        return std::nullopt;
    }
    auto emote = it->second;
    updatedMap.erase(it);
    map.set(std::make_shared<EmoteMap>(std::move(updatedMap)));

    return emote;
}

void SeventvEmotes::getEmoteSet(
    const QString &emoteSetId,
    std::function<void(EmoteMap &&, QString)> successCallback,
    std::function<void(QString)> errorCallback)
{
    qCDebug(chatterinoSeventv) << "Loading 7TV Emote Set" << emoteSetId;

    auto *api = getApp()->getSeventvAPI();
    if (!api)
    {
        if (errorCallback)
        {
            errorCallback(QStringLiteral("7TV API unavailable"));
        }
        return;
    }

    api->getEmoteSet(
        emoteSetId,
        [callback = std::move(successCallback), emoteSetId, errorCallback](
            const auto &json, const auto &) {
            if (isAppAboutToQuit())
            {
                return;
            }

            const auto emotes = json["emotes"];
            const auto id = json["id"];
            const bool emptySet = (emotes.isNull() || emotes.isUndefined()) &&
                                  !emoteSetId.isEmpty() &&
                                  id.toString() == emoteSetId;
            if (json.contains("error") || (!emotes.isArray() && !emptySet) ||
                (!id.isUndefined() && id.toString() != emoteSetId))
            {
                errorCallback(u"Invalid 7TV emote set"_s);
                return;
            }

            auto kind = SeventvEmoteSetKind::Channel;
            if (SeventvEmoteSetFlags(SeventvEmoteSetFlag(json["flags"].toInt()))
                    .has(SeventvEmoteSetFlag::Personal))
            {
                kind = SeventvEmoteSetKind::Personal;
            }

            auto emoteMap = parseEmotes(emotes.toArray(), kind);

            qCDebug(chatterinoSeventv) << "Loaded" << emoteMap.size()
                                       << "7TV Emotes from" << emoteSetId;

            callback(std::move(emoteMap), json["name"].toString());
        },
        [errorCallback](const auto &result) {
            errorCallback(result.formatError());
        });
}

ImageSet SeventvEmotes::createImageSet(const QJsonObject &emoteData,
                                       bool useStatic)
{
    const auto host = emoteData["host"].toObject();
    // "//cdn.7tv[...]"
    auto baseUrl = host["url"].toString();
    const auto files = host["files"].toArray();

    std::array<ImagePtr, 4> sizes;
    double baseWidth = 0.0;
    size_t nextSize = 0;

    const auto imageName = [useStatic](const QJsonObject &file) {
        const auto name =
            useStatic ? file["static_name"].toString() : QString{};
        return name.isEmpty() ? file["name"].toString() : name;
    };
    const auto usable = [&](const QJsonObject &file) {
        const auto width = file["width"].toInt();
        const auto height = file["height"].toInt(16);
        return width > 0 && height > 0 && width <= 8192 && height <= 8192 &&
               !imageName(file).isEmpty();
    };
    if (baseUrl.startsWith(u"//"))
    {
        baseUrl.prepend(u"https:");
    }
    if (!baseUrl.startsWith(u"https://"))
    {
        return {};
    }
    auto targetFormat = [&] {
        if (!shouldAllowAvifImages() || files.empty())
        {
            return u"WEBP"_s;
        }

        for (auto f : files)
        {
            if (f["format"_L1].toString() == u"AVIF"_s && usable(f.toObject()))
            {
                return u"AVIF"_s;
            }
        }
        // fallback
        return u"WEBP"_s;
    }();

    for (auto fileItem : files)
    {
        if (nextSize >= sizes.size())
        {
            break;
        }

        auto file = fileItem.toObject();
        if (file["format"].toString() != targetFormat || !usable(file))
        {
            continue;
        }

        double width = file["width"].toDouble();
        double scale = 1.0;  // in relation to first image
        if (baseWidth > 0.0)
        {
            scale = baseWidth / width;
        }
        else
        {
            // => this is the first image
            baseWidth = width;
        }

        auto image =
            Image::fromUrl({baseUrl % u'/' % imageName(file)}, scale,
                           {static_cast<int>(width), file["height"].toInt(16)});
        image->setFrameCacheLifetime(SEVENTV_DECODED_FRAME_CACHE_LIFETIME);
        if (targetFormat == u"AVIF"_s && !useStatic)
        {
            for (const auto &alternativeItem : files)
            {
                const auto alternative = alternativeItem.toObject();
                if (alternative["format"].toString() == u"WEBP"_s &&
                    alternative["width"] == file["width"] &&
                    alternative["height"] == file["height"] &&
                    !alternative["name"].toString().isEmpty())
                {
                    image->setPickerUrl(
                        {baseUrl % u'/' % alternative["name"].toString()});
                    break;
                }
            }
        }

        sizes.at(nextSize) = image;
        nextSize++;
    }

    if (nextSize < sizes.size())
    {
        // this should be really rare
        // this means we didn't get all sizes of an emote
        if (nextSize == 0)
        {
            qCDebug(chatterinoSeventv)
                << "Got file list without any eligible files";
            return ImageSet{};
        }
        for (; nextSize < sizes.size(); nextSize++)
        {
            sizes.at(nextSize) = Image::getEmpty();
        }
    }

    // Typically, 7TV provides four versions (1x, 2x, 3x, and 4x). The 3x
    // version has a scale factor of 1/3, which is a size other providers don't
    // provide - they only provide the 4x version (0.25). To be in line with
    // other providers, we prefer the 4x version but fall back to the 3x one if
    // it doesn't exist.
    auto largest = std::move(sizes[3]);
    if (!largest || largest->isEmpty())
    {
        largest = std::move(sizes[2]);
    }

    return ImageSet{sizes[0], sizes[1], largest};
}

}  // namespace chatterino
