// SPDX-FileCopyrightText: 2023 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/seventv/SeventvAPI.hpp"

#include "common/Literals.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"

#include <QJsonObject>

#include <functional>
#include <utility>

namespace {

using namespace chatterino::literals;

const QString API_URL_USER = u"https://7tv.io/v3/users/twitch/%1"_s;
const QString API_URL_KICK_USER = u"https://7tv.io/v3/users/kick/%1"_s;
const QString API_URL_EMOTE_SET = u"https://7tv.io/v3/emote-sets/%1"_s;
const QString API_URL_PRESENCES = u"https://7tv.io/v3/users/%1/presences"_s;
constexpr int CHANNEL_USER_TIMEOUT_MS = 30000;
constexpr int HTTP1_RETRY_TIMEOUT_MS = 5000;

using SeventvJsonCallback =
    std::function<void(const QJsonObject &, const QByteArray &)>;
using SeventvErrorCallback =
    std::function<void(const chatterino::NetworkResult &)>;

void getEmoteData(const QUrl &url, int timeout, SeventvJsonCallback onSuccess,
                  SeventvErrorCallback onError,
                  chatterino::SeventvAPI::Retry retry)
{
    using namespace chatterino;
    NetworkRequest(url)
        .timeout(timeout)
        .onSuccess([onSuccess, onError](const NetworkResult &result) {
            const auto json = result.parseJson();
            if (!json.isEmpty())
            {
                onSuccess(json, result.getData());
            }
            else if (onError)
            {
                onError(result);
            }
        })
        .onError([url, retry, onSuccess = std::move(onSuccess),
                  onError = std::move(onError)](const auto &result) mutable {
            if (retry == SeventvAPI::Retry::Http1 &&
                result.shouldRetryWithHttp1())
            {
                getEmoteData(url, HTTP1_RETRY_TIMEOUT_MS, std::move(onSuccess),
                             std::move(onError), SeventvAPI::Retry::Caller);
                return;
            }
            if (onError)
            {
                onError(result);
            }
        })
        .execute();
}

}

// NOLINTBEGIN(readability-convert-member-functions-to-static)
namespace chatterino {

void SeventvAPI::getUserByTwitchID(
    const QString &twitchID,
    SuccessCallback<const QJsonObject &, const QByteArray &> &&onSuccess,
    ErrorCallback &&onError, Retry retry)
{
    getEmoteData(API_URL_USER.arg(twitchID), CHANNEL_USER_TIMEOUT_MS,
                 std::move(onSuccess), std::move(onError), retry);
}

void SeventvAPI::getUserByKickID(
    uint64_t userID,
    SuccessCallback<const QJsonObject &, const QByteArray &> &&onSuccess,
    ErrorCallback &&onError, Retry retry)
{
    getEmoteData(API_URL_KICK_USER.arg(userID), CHANNEL_USER_TIMEOUT_MS,
                 std::move(onSuccess), std::move(onError), retry);
}

void SeventvAPI::getEmoteSet(
    const QString &emoteSet,
    SuccessCallback<const QJsonObject &, const QByteArray &> &&onSuccess,
    ErrorCallback &&onError)
{
    getEmoteData(API_URL_EMOTE_SET.arg(emoteSet), 25000, std::move(onSuccess),
                 std::move(onError), Retry::Http1);
}

void SeventvAPI::updatePresence(const QString &twitchChannelID,
                                const QString &seventvUserID,
                                SuccessCallback<> &&onSuccess,
                                ErrorCallback &&onError)
{
    this->updatePresence(u"TWITCH"_s, twitchChannelID, seventvUserID,
                         std::move(onSuccess), std::move(onError));
}

void SeventvAPI::updateKickPresence(uint64_t kickUserID,
                                    const QString &seventvUserID,
                                    SuccessCallback<> &&onSuccess,
                                    ErrorCallback &&onError)
{
    this->updatePresence(u"KICK"_s, QString::number(kickUserID), seventvUserID,
                         std::move(onSuccess), std::move(onError));
}

void SeventvAPI::updatePresence(const QString &platform,
                                const QString &platformID,
                                const QString &seventvUserID,
                                SuccessCallback<> &&onSuccess,
                                ErrorCallback &&onError)
{
    QJsonObject payload{
        {u"kind"_s, 1},
        {u"data"_s,
         QJsonObject{
             {u"id"_s, platformID},
             {u"platform"_s, platform},
         }},
    };

    NetworkRequest(API_URL_PRESENCES.arg(seventvUserID),
                   NetworkRequestType::Post)
        .json(payload)
        .timeout(10000)
        .onSuccess([callback = std::move(onSuccess)](const auto &) {
            callback();
        })
        .onError([callback = std::move(onError)](const NetworkResult &result) {
            callback(result);
        })
        .execute();
}

}
// NOLINTEND(readability-convert-member-functions-to-static)
