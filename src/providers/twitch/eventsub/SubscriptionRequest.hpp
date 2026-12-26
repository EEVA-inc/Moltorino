// SPDX-FileCopyrightText: 2025 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <boost/functional/hash.hpp>
#include <QHash>
#include <QString>

#include <memory>
#include <utility>
#include <vector>

namespace chatterino {
class IHelix;
}

namespace chatterino::eventsub {

struct SubscriptionRequest {

    QString subscriptionType;

    QString subscriptionVersion;

    QString ownerTwitchUserID;

    std::vector<std::pair<QString, QString>> conditions;

    QString clientID;
    std::shared_ptr<IHelix> helix;

    QString sessionKey() const;

    friend QDebug operator<<(QDebug dbg, const SubscriptionRequest &v);
};

bool operator==(const SubscriptionRequest &lhs, const SubscriptionRequest &rhs);
bool operator!=(const SubscriptionRequest &lhs, const SubscriptionRequest &rhs);

}

namespace std {

template <>
struct hash<chatterino::eventsub::SubscriptionRequest> {
    size_t operator()(const chatterino::eventsub::SubscriptionRequest &v) const
    {
        size_t seed = 0;

        boost::hash_combine(seed, qHash(v.ownerTwitchUserID));
        boost::hash_combine(seed, qHash(v.clientID));
        boost::hash_combine(seed, qHash(v.subscriptionType));
        boost::hash_combine(seed, qHash(v.subscriptionVersion));

        for (const auto &[conditionKey, conditionValue] : v.conditions)
        {
            boost::hash_combine(seed, qHash(conditionKey));
            boost::hash_combine(seed, qHash(conditionValue));
        }

        return seed;
    }
};

}
