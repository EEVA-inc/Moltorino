// SPDX-FileCopyrightText: 2018 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QNetworkReply>
#include <QUrl>
#include <rapidjson/document.h>

#include <optional>

namespace chatterino {

class NetworkResult
{
public:
    using NetworkError = QNetworkReply::NetworkError;

    NetworkResult(NetworkError error, const QVariant &httpStatusCode,
                  QByteArray data, QByteArray etag = {}, QUrl url = {},
                  bool retryWithHttp1 = false);

    QJsonObject parseJson() const;

    QJsonArray parseJsonArray() const;

    QJsonValue parseJsonValue() const;

    rapidjson::Document parseRapidJson() const;
    const QByteArray &getData() const;
    const QByteArray &etag() const;
    const QUrl &url() const;

    NetworkError error() const
    {
        return this->error_;
    }

    std::optional<int> status() const
    {
        return this->status_;
    }

    bool shouldRetryWithHttp1() const
    {
        return this->retryWithHttp1_;
    }

    QString formatError() const;

private:
    QByteArray data_;
    QByteArray etag_;
    QUrl url_;

    NetworkError error_;
    bool retryWithHttp1_;
    std::optional<int> status_;
};

}
