// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/wydios/WydiosBadges.hpp"

#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "common/QLogging.hpp"
#include "messages/Emote.hpp"
#include "messages/Image.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUrl>

#include <algorithm>
#include <mutex>

namespace chatterino {
namespace {

static QUrl url("https://api.wydios.de/badges?platform=twitch");

constexpr qsizetype MAX_PAYLOAD_SIZE = 1 * 1024 * 1024;
constexpr int REFRESH_INTERVAL = 60 * 60 * 1000;

bool validUserId(const QString &id)
{
    if (id.isEmpty() || id.size() > 20)
    {
        return false;
    }

    for (const QChar c : id)
    {
        if (c < QLatin1Char('0') || c > QLatin1Char('9'))
        {
            return false;
        }
    }

    return true;
}

std::shared_ptr<const Emote> makeBadge(const QJsonObject &object)
{
    const auto id = object.value("id").toVariant().toString();
    const auto slug = object.value("slug").toString();
    const auto name = object.value("name").toString();

    const auto urls = object.value("urls").toObject();
    const auto imageUrl18 = urls.value("18").toString();
    const auto imageUrl36 = urls.value("36").toString();
    const auto imageUrl72 = urls.value("72").toString();

    if (id.isEmpty() || slug.isEmpty() || name.isEmpty() ||
        imageUrl18.isEmpty() || imageUrl36.isEmpty() ||
        imageUrl72.isEmpty())
    {
        return nullptr;
    }

    return std::make_shared<const Emote>(Emote{
        .name = EmoteName{QStringLiteral("wydios:") + slug},
        .images = ImageSet{
            Image::fromUrl(Url{imageUrl18}, 1.0, QSize(18, 18)),
            Image::fromUrl(Url{imageUrl36}, 0.5, QSize(36, 36)),
            Image::fromUrl(Url{imageUrl72}, 0.25, QSize(72, 72)),
        },
        .tooltip = Tooltip{QStringLiteral("Wydios ") + name.toHtmlEscaped()},
        .homePage = Url{},
        .id = EmoteId{id},
    });
}

}  // namespace

void WydiosBadges::initialize()
{
    this->refreshTimer_.setInterval(REFRESH_INTERVAL);

    QObject::connect(
        &this->refreshTimer_,
        &QTimer::timeout,
        this,
        [this] {
            this->requestBadges();
        });

    this->refreshTimer_.start();

    // Load all badges when the application starts.
    this->requestBadges();
}

void WydiosBadges::reload()
{
    this->requestBadges();
}

std::vector<std::shared_ptr<const Emote>> WydiosBadges::getBadges(
    const UserId &userID)
{
    const auto id = userID.string;

    if (!validUserId(id))
    {
        return {};
    }

    std::shared_lock lock(this->mutex_);

    const auto found = this->users_.constFind(id);

    if (found == this->users_.cend())
    {
        return {};
    }

    return found.value();
}

bool WydiosBadges::applyPayload(const QByteArray &payload)
{
    if (payload.isEmpty() || payload.size() > MAX_PAYLOAD_SIZE)
    {
        return false;
    }

    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(
        payload, &parseError);

    if (parseError.error != QJsonParseError::NoError ||
        !document.isObject())
    {
        return false;
    }

    const auto root = document.object();

    if (root.value("error").toBool())
    {
        return false;
    }

    const auto data = root.value("data").toObject();

    if (!data.value("badges").isArray())
    {
        return false;
    }

    const auto badgesArray = data.value("badges").toArray();

    QHash<QString, std::vector<std::shared_ptr<const Emote>>> users;

    for (const auto &badgeValue : badgesArray)
    {
        const auto badgeObject = badgeValue.toObject();

        if (badgeObject.isEmpty())
        {
            continue;
        }

        const auto badge = makeBadge(badgeObject);

        if (!badge)
        {
            qCWarning(chatterinoApp)
                << "[Wydios] Invalid badge:"
                << badgeObject.value("slug").toString();
            continue;
        }

        const auto userValue = badgeObject.value("users");

        if (!userValue.isArray())
        {
            continue;
        }

        const auto userArray = userValue.toArray();

        for (const auto &userEntry : userArray)
        {
            const auto userID = userEntry.toString();

            if (!validUserId(userID))
            {
                continue;
            }

            auto &userBadges = users[userID];

            if (std::find(userBadges.begin(), userBadges.end(), badge) == userBadges.end())
            {
                userBadges.push_back(badge);
            }
        }
    }

    qCDebug(chatterinoApp)
        << "[Wydios] Loaded badges for"
        << users.size() << "users";

    {
        std::unique_lock lock(this->mutex_);
        this->users_.swap(users);
    }

    return true;
}

void WydiosBadges::requestBadges()
{
    {
        std::unique_lock lock(this->mutex_);

        if (this->requestInFlight_)
        {
            return;
        }

        this->requestInFlight_ = true;
    }

    NetworkRequest(url)
        .header("Accept", "application/json")
        .timeout(10000)
        .caller(this)
        .onSuccess([this](const NetworkResult &result) {
            if (!this->applyPayload(result.getData()))
            {
                qCWarning(chatterinoApp)
                    << "[Wydios] Invalid badge API response";
                return;
            }

            this->badgesUpdated.invoke();
        })
        .onError([](const NetworkResult &result) {
            qCWarning(chatterinoApp)
                << "[Wydios] Badge request failed:"
                << result.formatError();
        })
        .finally([this] {
            std::unique_lock lock(this->mutex_);
            this->requestInFlight_ = false;
        })
        .execute();
}

}  // namespace chatterino