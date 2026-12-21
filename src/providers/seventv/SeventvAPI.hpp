// SPDX-FileCopyrightText: 2023 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <cstdint>
#include <functional>

class QString;
class QJsonObject;
class QByteArray;

namespace chatterino {

class NetworkResult;

class SeventvAPI final
{
    using ErrorCallback = std::function<void(const NetworkResult &)>;
    template <typename... T>
    using SuccessCallback = std::function<void(T...)>;

public:
    enum class Retry {
        Http1,
        Caller,
    };

    SeventvAPI() = default;
    ~SeventvAPI() = default;

    SeventvAPI(const SeventvAPI &) = delete;
    SeventvAPI(SeventvAPI &&) = delete;
    SeventvAPI &operator=(const SeventvAPI &) = delete;
    SeventvAPI &operator=(SeventvAPI &&) = delete;

    void getUserByTwitchID(
        const QString &twitchID,
        SuccessCallback<const QJsonObject &, const QByteArray &> &&onSuccess,
        ErrorCallback &&onError, Retry retry = Retry::Http1);
    void getUserByKickID(
        uint64_t userID,
        SuccessCallback<const QJsonObject &, const QByteArray &> &&onSuccess,
        ErrorCallback &&onError, Retry retry = Retry::Http1);
    void getEmoteSet(
        const QString &emoteSet,
        SuccessCallback<const QJsonObject &, const QByteArray &> &&onSuccess,
        ErrorCallback &&onError);

    void updatePresence(const QString &twitchChannelID,
                        const QString &seventvUserID,
                        SuccessCallback<> &&onSuccess, ErrorCallback &&onError);

    void updateKickPresence(uint64_t kickUserID, const QString &seventvUserID,
                            SuccessCallback<> &&onSuccess,
                            ErrorCallback &&onError);

    void updatePresence(const QString &platform, const QString &platformID,
                        const QString &seventvUserID,
                        SuccessCallback<> &&onSuccess, ErrorCallback &&onError);
};

}
