// SPDX-FileCopyrightText: 2023 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "controllers/completion/sources/EmoteSource.hpp"

#include "Application.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/completion/sources/Helpers.hpp"
#include "controllers/emotes/EmoteController.hpp"
#include "providers/bttv/BttvEmotes.hpp"
#include "providers/cyextv/CyexTv.hpp"
#include "providers/emoji/Emojis.hpp"
#include "providers/ffz/FfzEmotes.hpp"
#include "providers/kick/KickAccount.hpp"
#include "providers/kick/KickChannel.hpp"
#include "providers/kick/KickChatServer.hpp"
#include "providers/seventv/SeventvEmotes.hpp"
#include "providers/seventv/SeventvPersonalEmotes.hpp"
#include "providers/tiktok/TikTokEmotes.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "providers/twitch/TwitchIrcServer.hpp"
#include "providers/youtube/YouTubeChannel.hpp"
#include "singletons/Settings.hpp"
#include "widgets/splits/InputCompletionItem.hpp"

#include <utility>

namespace chatterino::completion {

namespace {

void addEmotes(std::vector<EmoteItem> &out, const EmoteMap &map,
               const QString &providerName, bool includeModifiers = true)
{
    for (auto &&emote : map)
    {
        if (!includeModifiers &&
            emote.second->modifierPlacement != EmoteModifierPlacement::None)
        {
            continue;
        }

        auto sourceName = providerName;
        if (emote.second->modifierSource == EmoteModifierSource::BetterTTV)
        {
            sourceName = QStringLiteral("BetterTTV modifier");
        }
        else if (emote.second->modifierSource ==
                 EmoteModifierSource::FrankerFaceZ)
        {
            sourceName = QStringLiteral("FrankerFaceZ modifier");
        }
        out.push_back({.emote = emote.second,
                       .searchName = emote.first.string,
                       .tabCompletionName = emote.first.string,
                       .displayName = emote.second->name.string,
                       .providerName = std::move(sourceName),
                       .isEmoji = false});
    }
}

void addEmojis(std::vector<EmoteItem> &out, const Emojis &provider)
{
    for (const auto &emoji : provider.getEmojis())
    {
        for (auto &&shortCode : emoji->shortCodes)
        {
            out.push_back(
                {.emoji = emoji.get(),
                 .emojiProvider = &provider,
                 .searchName = shortCode,
                 .tabCompletionName = QStringLiteral(":%1:").arg(shortCode),
                 .displayName = shortCode,
                 .providerName = "Emoji",
                 .isEmoji = true});
        }
    };
}

}

bool EmoteItem::hasRenderableEmote() const
{
    return this->emote != nullptr ||
           (this->emoji != nullptr && this->emojiProvider != nullptr);
}

bool EmoteItem::isZeroWidth() const
{
    return this->emote != nullptr && this->emote->zeroWidth;
}

EmotePtr EmoteItem::getEmote() const
{
    if (this->emote)
    {
        return this->emote;
    }
    if (this->emoji && this->emojiProvider)
    {
        return this->emojiProvider->getEmote(this->emoji);
    }
    return nullptr;
}

EmoteSource::EmoteSource(const Channel *channel,
                         std::unique_ptr<EmoteStrategy> strategy,
                         ActionCallback callback)
    : strategy_(std::move(strategy))
    , callback_(std::move(callback))
{
    this->initializeFromChannel(channel);
}

void EmoteSource::update(const QString &query)
{
    this->output_.clear();
    if (this->strategy_)
    {
        this->strategy_->apply(this->items_, this->output_, query);
    }
}

void EmoteSource::addToListModel(GenericListModel &model, size_t maxCount) const
{
    addVecToListModel(this->output_, model, maxCount,
                      [this](const EmoteItem &e) {
                          return std::make_unique<InputCompletionItem>(
                              e.getEmote(), e.displayName + " - " + e.providerName,
                              this->callback_);
                      });
}

void EmoteSource::addToStringList(QStringList &list, size_t maxCount,
                                  bool ) const
{
    addVecToStringList(this->output_, list, maxCount, [](const EmoteItem &e) {
        return e.tabCompletionName + " ";
    });
}

qsizetype EmoteSource::tabCompletionCount() const
{
    return static_cast<qsizetype>(this->output_.size());
}

const EmoteItem *EmoteSource::emoteAtTabCompletionIndex(qsizetype index) const
{
    if (index < 0 || index >= this->tabCompletionCount())
    {
        return nullptr;
    }

    return &this->output_[static_cast<size_t>(index)];
}

void EmoteSource::initializeFromChannel(const Channel *channel)
{
    auto *app = getApp();
    const auto &settings = Settings::instance();

    std::vector<EmoteItem> emotes;
    const auto *tc = dynamic_cast<const TwitchChannel *>(channel);

    if (channel->isTwitchChannel())
    {
        if (tc)
        {
            if (auto twitch = tc->localTwitchEmotes())
            {
                addEmotes(emotes, *twitch, "Local Twitch Emotes");
            }
        }

        auto user = app->getAccounts()->twitch.getCurrent();
        if (auto accountEmotes = *user->accessEmotes())
        {
            addEmotes(emotes, *accountEmotes, "Twitch Emote");
        }

        if (auto *personal = app->getSeventvPersonalEmotes();
            personal && settings.enableSevenTVPersonalEmotes)
        {
            for (const auto &map :
                 personal->getEmoteSetsForTwitchUser(user->getUserId()))
            {
                addEmotes(emotes, *map, "Personal 7TV");
            }
        }

        if (tc)
        {
            if (auto bttv = tc->bttvEmotes();
                bttv && settings.enableBTTVChannelEmotes)
            {
                addEmotes(emotes, *bttv, "Channel BetterTTV");
            }
            if (auto ffz = tc->ffzEmotes();
                ffz && settings.enableFFZChannelEmotes)
            {
                addEmotes(emotes, *ffz, "Channel FrankerFaceZ");
            }
            if (auto seventv = tc->seventvEmotes();
                seventv && settings.enableSevenTVChannelEmotes)
            {
                addEmotes(emotes, *seventv, "Channel 7TV");
            }
        }
    }

    const auto *kickChannel = dynamic_cast<const KickChannel *>(channel);
    if (kickChannel)
    {
        if (auto *personal = app->getSeventvPersonalEmotes();
            personal && settings.enableSevenTVPersonalEmotes)
        {
            const auto list = personal->getEmoteSetsForKickUser(
                app->getAccounts()->kick.current()->userID());
            for (const auto &map : list)
            {
                addEmotes(emotes, *map, "Personal 7TV");
            }
        }

        if (settings.enableSevenTVChannelEmotes)
        {
            addEmotes(emotes, *kickChannel->seventvEmotes(), "Channel 7TV");
        }
        addEmotes(emotes, *getApp()->getKickChatServer()->globalEmotes(),
                  "Kick Emote");
    }

    const auto *youtubeChannel = dynamic_cast<const YouTubeChannel *>(channel);
    if (youtubeChannel)
    {
        addEmotes(emotes, *youtubeChannel->youtubeEmotes(), "YouTube Emoji");
    }

    if (channel->isTikTokChannel())
    {
        addEmotes(emotes, *tikTokBuiltinEmotes(), "TikTok Emoji");
    }

    if (channel->isTwitchOrKickChannel())
    {
        const bool includeModifiers = channel->isTwitchChannel();
        if (auto bttvG = app->getBttvEmotes()->emotes();
            bttvG && settings.enableBTTVGlobalEmotes)
        {
            addEmotes(emotes, *bttvG, "Global BetterTTV", includeModifiers);
        }
        if (auto ffzG = app->getFfzEmotes()->emotes();
            ffzG && settings.enableFFZGlobalEmotes)
        {
            addEmotes(emotes, *ffzG, "Global FrankerFaceZ", includeModifiers);
        }
        if (auto seventvG = app->getSeventvEmotes()->globalEmotes();
            seventvG && settings.enableSevenTVGlobalEmotes)
        {
            addEmotes(emotes, *seventvG, "Global 7TV");
        }
    }

    const auto cyexTv = CyexTv::usableEmotes(channel);
    addEmotes(emotes, *cyexTv.personal, "Personal cyex.tv");
    addEmotes(emotes, *cyexTv.channel, "Channel cyex.tv");
    addEmotes(emotes, *cyexTv.global, "Global cyex.tv");

    addEmojis(emotes, *app->getEmotes()->getEmojis());

    this->items_ = std::move(emotes);
}

const std::vector<EmoteItem> &EmoteSource::output() const
{
    return this->output_;
}

}
