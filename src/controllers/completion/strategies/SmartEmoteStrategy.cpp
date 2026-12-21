// SPDX-FileCopyrightText: 2023 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "controllers/completion/strategies/SmartEmoteStrategy.hpp"

#include "common/QLogging.hpp"
#include "controllers/completion/sources/EmoteSource.hpp"
#include "singletons/Settings.hpp"
#include "util/Helpers.hpp"

#include <Qt>

#include <algorithm>

namespace chatterino::completion {
namespace {

const auto &LOG = chatterinoCompletion;

int costOfEmote(QStringView query, QStringView emote, bool prioritizeUpper)
{
    int score = 0;

    if (prioritizeUpper)
    {

        for (const auto i : emote)
        {
            score += int(!i.isUpper());
        }
    }
    else
    {

        int len = std::min(emote.size(), query.size());
        for (int i = 0; i < len; i++)
        {

            score += query.at(i).isUpper() ^ emote.at(i).isUpper();
        }
    }

    if (score == 0)
    {
        score = -10;
    }

    auto diff = emote.size() - query.size();
    if (diff > 0)
    {

        score += diff * 100;
    }
    return score;
};

void completeEmotes(
    const std::vector<EmoteItem> &items, std::vector<EmoteItem> &output,
    QStringView query, bool ignoreColonForCost, bool ignoreTildeForCost,
    const std::function<bool(const EmoteItem &, Qt::CaseSensitivity)>
        &matchingFunction)
{

    bool haveUpper =
        std::any_of(query.begin(), query.end(), [](const QChar &c) {
            return c.isUpper();
        });

    for (const auto &item : items)
    {
        if (matchingFunction(
                item, haveUpper ? Qt::CaseSensitive : Qt::CaseInsensitive))
        {
            output.push_back(item);
        }
    }

    bool prioritizeUpper = false;

    if (output.empty())
    {
        if (!haveUpper)
        {

            return;
        }

        prioritizeUpper = true;

        for (const auto &item : items)
        {
            if (matchingFunction(item, Qt::CaseInsensitive))
            {
                output.push_back(item);
            }
        }
        if (output.empty())
        {

            return;
        }
    }

    struct SortEntry {
        size_t index;
        QStringView name;
        int cost;
    };
    std::vector<SortEntry> entries;
    entries.reserve(output.size());
    for (size_t i = 0; i < output.size(); ++i)
    {
        QStringView name = output[i].searchName;
        if (ignoreColonForCost && name.startsWith(u':'))
        {
            name = name.sliced(1);
        }
        if (ignoreTildeForCost && name.startsWith(u'~'))
        {
            name = name.sliced(1);
        }
        entries.push_back({
            .index = i,
            .name = name,
            .cost = costOfEmote(query, name, prioritizeUpper),
        });
    }

    std::sort(entries.begin(), entries.end(),
              [](const SortEntry &a, const SortEntry &b) -> bool {
                  if (a.cost != b.cost)
                  {
                      return a.cost < b.cost;
                  }
                  const int cmp = a.name.compare(b.name, Qt::CaseInsensitive);
                  if (cmp != 0)
                  {
                      return cmp < 0;
                  }
                  return a.index < b.index;
              });

    std::vector<EmoteItem> sorted;
    sorted.reserve(output.size());
    for (const auto &entry : entries)
    {
        sorted.push_back(std::move(output[entry.index]));
    }
    output = std::move(sorted);
}
}

void SmartEmoteStrategy::apply(const std::vector<EmoteItem> &items,
                               std::vector<EmoteItem> &output,
                               const QString &query) const
{
    qCDebug(LOG) << "SmartEmoteStrategy apply" << query;
    QStringView normalizedQuery = query;
    bool ignoreColonForCost = false;
    bool zeroWidthOnly = false;
    if (normalizedQuery.startsWith(u':'))
    {
        normalizedQuery = normalizedQuery.sliced(1);
        ignoreColonForCost = true;
    }
    if (normalizedQuery.startsWith(u'~'))
    {
        normalizedQuery = normalizedQuery.sliced(1);
        zeroWidthOnly = true;
    }

    completeEmotes(
        items, output, normalizedQuery, ignoreColonForCost, zeroWidthOnly,
        [normalizedQuery, zeroWidthOnly](const EmoteItem &left,
                                         Qt::CaseSensitivity caseHandling) {
            if (zeroWidthOnly && !left.isZeroWidth())
            {
                return false;
            }
            return left.searchName.contains(normalizedQuery, caseHandling);
        });
}

void SmartTabEmoteStrategy::apply(const std::vector<EmoteItem> &items,
                                  std::vector<EmoteItem> &output,
                                  const QString &query) const
{
    qCDebug(LOG) << "SmartTabEmoteStrategy apply" << query;
    bool colonStart = query.startsWith(':');
    QStringView normalizedQuery = query;
    if (colonStart)
    {

        normalizedQuery = normalizedQuery.mid(1);
    }

    completeEmotes(
        items, output, normalizedQuery, false, false,
        [&](const EmoteItem &item, Qt::CaseSensitivity caseHandling) -> bool {
            QStringView itemQuery;
            if (item.isEmoji)
            {
                if (colonStart)
                {
                    itemQuery = normalizedQuery;
                }
                else
                {
                    return false;
                }
            }
            else
            {
                itemQuery = query;
            }

            return startsWithOrContains(
                item.searchName, itemQuery, caseHandling,
                getSettings()->prefixOnlyEmoteCompletion);
        });
}

}
