// SPDX-FileCopyrightText: 2017 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/dialogs/EmotePopup.hpp"

#include "Application.hpp"
#include "common/enums/MessageContext.hpp"
#include "common/QLogging.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/emotes/EmoteController.hpp"
#include "controllers/hotkeys/HotkeyController.hpp"
#include "debug/Benchmark.hpp"
#include "messages/Image.hpp"
#include "messages/layouts/MessageLayoutElement.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "messages/MessageElement.hpp"
#include "providers/bttv/BttvEmotes.hpp"
#include "providers/cyextv/CyexTv.hpp"
#include "providers/emoji/Emojis.hpp"
#include "providers/ffz/FfzEmotes.hpp"
#include "providers/kick/KickAccount.hpp"
#include "providers/kick/KickChatServer.hpp"
#include "providers/seventv/SeventvEmotes.hpp"
#include "providers/seventv/SeventvPersonalEmotes.hpp"
#include "providers/tiktok/TikTokEmotes.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "providers/youtube/YouTubeChannel.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "singletons/Settings.hpp"
#include "singletons/Theme.hpp"
#include "singletons/WindowManager.hpp"
#include "util/Helpers.hpp"
#include "util/MemoryReclaimer.hpp"
#include "util/PreferredPlatform.hpp"
#include "util/QStringHash.hpp"
#include "widgets/helper/ChannelView.hpp"
#include "widgets/Notebook.hpp"
#include "widgets/Scrollbar.hpp"

#include <QAbstractButton>
#include <QAction>
#include <QHBoxLayout>
#include <QMenu>
#include <QPointer>
#include <QRegularExpression>
#include <QSet>
#include <QStringBuilder>
#include <QTabWidget>

#include <algorithm>
#include <iterator>
#include <map>
#include <ranges>
#include <utility>

namespace {

using namespace chatterino;
using namespace Qt::Literals;

constexpr size_t EMOTES_PER_MESSAGE = 32;
constexpr size_t EMOTE_POPUP_MESSAGE_LIMIT = 2048;

ChannelPtr makeEmoteChannel()
{
    return std::make_shared<Channel>("", Channel::Type::None,
                                     EMOTE_POPUP_MESSAGE_LIMIT);
}

std::optional<EmotePtr> findEmoteByName(const EmoteName &name,
                                        const EmoteMap &emoteMap)
{
    auto it = emoteMap.find(name);
    return it == emoteMap.cend() ? std::nullopt
                                 : std::optional<EmotePtr>(it->second);
}

QString toEmojiShortCode(const QString &shortCodeWithColons)
{
    if (shortCodeWithColons.length() > 2)
    {
        return shortCodeWithColons.mid(1, shortCodeWithColons.length() - 2);
    }

    return shortCodeWithColons;
}

bool isFavouriteEmoji(const QString &shortCode)
{
    const auto codes = getSettings()->favouriteEmojis.getValue();
    return std::ranges::any_of(
        getApp()->getEmotes()->getEmojis()->getShortCodeAliases(shortCode),
        [&](const QString &alias) {
            return codes.contains(alias);
        });
}

bool isFavouriteEmoteOrEmoji(const QString &identifier, bool isEmoji)
{
    if (isEmoji)
    {
        return isFavouriteEmoji(toEmojiShortCode(identifier));
    }

    return getSettings()->favouriteEmotes.getValue().contains(identifier);
}

auto makeTitleMessage(const QString &title)
{
    MessageBuilder builder;
    builder.emplace<TextElement>(title, MessageElementFlag::Text);
    builder->flags.set(MessageFlag::Centered);
    return builder.release();
}

template <typename Item, typename AddElement>
void addPickerMessages(Channel &channel, const std::vector<Item> &items,
                       const QString &emptyText, AddElement &&addElement)
{
    if (items.empty())
    {
        if (emptyText.isEmpty())
        {
            return;
        }

        MessageBuilder builder;
        builder->flags.set(MessageFlag::Centered);
        builder->flags.set(MessageFlag::DisableCompactEmotes);
        builder.emplace<TextElement>(emptyText, MessageElementFlag::Text,
                                     MessageColor::System);
        channel.addMessage(builder.release(), MessageContext::Original);
        return;
    }

    for (size_t offset = 0; offset < items.size();
         offset += EMOTES_PER_MESSAGE)
    {
        MessageBuilder builder;
        builder->flags.set(MessageFlag::Centered);
        builder->flags.set(MessageFlag::DisableCompactEmotes);

        const auto end = std::min(items.size(), offset + EMOTES_PER_MESSAGE);
        for (size_t index = offset; index < end; ++index)
        {
            addElement(builder, items[index]);
        }

        channel.addMessage(builder.release(), MessageContext::Original);
    }
}

void addEmoteMessagesSorted(Channel &channel,
                            const std::vector<EmotePtr> &emotes,
                            const QString &emptyText = {})
{
    addPickerMessages(
        channel, emotes, emptyText,
        [](MessageBuilder &builder, const EmotePtr &emote) {
            auto *element = builder.emplace<EmoteElement>(
                emote, MessageElementFlags{MessageElementFlag::AlwaysShow,
                                           MessageElementFlag::Emote});
            element->setAnimatedPreview();
            element->setLink(Link(Link::InsertText, emote->name.string));
        });
}

void addEmoteMessages(Channel &channel, std::vector<EmotePtr> emotes,
                      const QString &emptyText = {})
{
    std::sort(emotes.begin(), emotes.end(), [](const auto &l, const auto &r) {
        return compareEmoteStrings(l->name.string, r->name.string);
    });

    addEmoteMessagesSorted(channel, emotes, emptyText);
}

void addEmoteMessages(Channel &channel, const EmoteMap &map)
{
    std::vector<EmotePtr> vec;
    vec.reserve(map.size());
    for (const auto &[_name, ptr] : map)
    {
        vec.emplace_back(ptr);
    }
    addEmoteMessages(channel, std::move(vec), "no emotes available");
}

QList<std::shared_ptr<const EmoteMap>> personalEmotes(const ChannelPtr &channel)
{
    if (!channel || !getSettings()->enableSevenTVPersonalEmotes)
    {
        return {};
    }
    auto *app = getApp();
    auto *personal = app->getSeventvPersonalEmotes();
    if (personal && channel->isTwitchChannel())
    {
        return personal->getEmoteSetsForTwitchUser(
            app->getAccounts()->twitch.getCurrent()->getUserId());
    }
    if (personal && channel->isKickChannel())
    {
        return personal->getEmoteSetsForKickUser(
            app->getAccounts()->kick.current()->userID());
    }
    return {};
}

void addEmojiMessages(Channel &channel, const std::vector<EmojiPtr> &emojiMap,
                      const QString &emptyText = {})
{
    addPickerMessages(
        channel, emojiMap, emptyText,
        [](MessageBuilder &builder, const EmojiPtr &value) {
            if (value->shortCodes.empty())
            {
                return;
            }
            auto *element = builder.emplace<EmoteElement>(
                getApp()->getEmotes()->getEmojis()->getEmote(value),
                MessageElementFlags{MessageElementFlag::AlwaysShow,
                                    MessageElementFlag::EmojiAll});
            element->setAnimatedPreview();
            element->setLink(Link(Link::Type::InsertText,
                                  ":" + value->shortCodes[0] + ":"));
        });
}

auto makeInfoTextMessage(const QString &text)
{
    MessageBuilder builder;
    builder->flags.set(MessageFlag::Centered);
    builder.emplace<TextElement>(
        text,
        MessageElementFlags{MessageElementFlag::Text,
                            MessageElementFlag::AlwaysShow},
        MessageColor::System);

    return builder.release();
}

void addEmotes(Channel &channel, auto &&emotes, const QString &title)
{
    channel.addMessage(makeTitleMessage(title), MessageContext::Original);
    addEmoteMessages(channel, std::forward<decltype(emotes)>(emotes));
}

void addTwitchSubEmoteSets(const std::shared_ptr<const EmoteMap> &local,
                           const std::shared_ptr<const TwitchEmoteSetMap> &sets,
                           Channel &subChannel, const QString &currentChannelID,
                           const QString &channelName)
{
    if (local && !local->empty())
    {
        addEmotes(subChannel, *local, channelName % u" (Follower)");
    }

    std::vector<
        std::pair<QString, std::reference_wrapper<const TwitchEmoteSet>>>
        sortedSets;
    sortedSets.reserve(sets->size());
    for (const auto &[_id, set] : *sets)
    {
        if (set.owner && set.owner->id == currentChannelID)
        {

            addEmotes(subChannel, set.emotes, set.title());
        }
        else if (set.isSubLike)
        {
            sortedSets.emplace_back(set.title(), std::cref(set));
        }
    }

    std::ranges::sort(sortedSets, [](const auto &a, const auto &b) {
        return a.first.compare(b.first, Qt::CaseInsensitive) < 0;
    });
    for (const auto &[title, set] : sortedSets)
    {
        addEmotes(subChannel, set.get().emotes, title);
    }
}

void addTwitchGlobalEmoteSets(
    const std::shared_ptr<const TwitchEmoteSetMap> &sets, Channel &globalChannel,
    const QString &currentChannelID)
{
    std::vector<
        std::pair<QString, std::reference_wrapper<const TwitchEmoteSet>>>
        sortedSets;
    sortedSets.reserve(sets->size());
    for (const auto &[_id, set] : *sets)
    {
        if (!set.owner || set.owner->id != currentChannelID)
        {
            if (!set.isSubLike)
            {
                sortedSets.emplace_back(set.title(), std::cref(set));
            }
        }
    }

    std::ranges::sort(sortedSets, [](const auto &a, const auto &b) {
        return a.first.compare(b.first, Qt::CaseInsensitive) < 0;
    });

    for (const auto &[title, set] : sortedSets)
    {
        addEmotes(globalChannel, set.get().emotes, title);
    }
}

void loadEmojis(ChannelView &view, const std::vector<EmojiPtr> &emojiMap)
{
    static std::map<QString, std::vector<EmojiPtr>> emoteCategoryMap;
    if (emoteCategoryMap.empty() && !emojiMap.empty())
    {
        for (const auto &emoji : emojiMap)
        {
            emoteCategoryMap[emoji->category].push_back(emoji);
        }
    }

    auto emojiChannel = makeEmoteChannel();

    view.setChannel(emojiChannel);

    for (auto &it : emoteCategoryMap)
    {

        if (it.first == "Component")
        {
            continue;
        }

        emojiChannel->addMessage(makeTitleMessage(it.first),
                                 MessageContext::Original);
        addEmojiMessages(*emojiChannel, it.second);
    }

    if (auto it = emoteCategoryMap.find("Component");
        it != emoteCategoryMap.end())
    {
        emojiChannel->addMessage(makeTitleMessage("Component"),
                                 MessageContext::Original);
        addEmojiMessages(*emojiChannel, it->second);
    }
}

void loadEmojis(Channel &channel, const std::vector<EmojiPtr> &emojiMap,
                const QString &title)
{
    channel.addMessage(makeTitleMessage(title), MessageContext::Original);
    addEmojiMessages(channel, emojiMap);
}

bool emoteMatchesSearchAndTags(const EmotePtr &emote, const QString &queryText,
                               const QStringList &queryTags)
{
    bool tagsMatch =
        queryTags.empty() ||
        std::ranges::any_of(queryTags, [&](const QString &queryTag) {
            return std::ranges::any_of(
                emote->tags, [&](const QString &emoteTag) {
                    return emoteTag.contains(queryTag, Qt::CaseInsensitive);
                });
        });

    return tagsMatch &&
           (emote->name.string.contains(queryText, Qt::CaseInsensitive) ||
            (emote->baseName.has_value() &&
             emote->baseName.value().string.contains(queryText,
                                                     Qt::CaseInsensitive)));
}

EmoteMap filterEmoteMap(const QString &text, const QStringList &tags,
                        const EmoteMap &emotes)
{
    EmoteMap filteredMap;

    for (const auto &emote : emotes)
    {
        if (emoteMatchesSearchAndTags(emote.second, text, tags))
        {
            filteredMap.insert(emote);
        }
    }

    return filteredMap;
}

/// Extracts the search word and tags from the search input. If two search words
/// exist that don't have the `tag:` prefix, only the first one is considered.
/// Examples:
///  - "tag:foo bar tag:baz" returns ("bar", ["foo", "baz"])
///  - "asdf ta" returns ("asdf", [])
std::pair<QString, QStringList> getSearchWordAndTags(const QString &text)
{
    static const QRegularExpression regex(
        R"((?:tag:(\S+))|(\S+))", QRegularExpression::CaseInsensitiveOption);

    QStringList tags;
    QString searchWord;

    for (const auto &match : regex.globalMatch(text))
    {
        if (match.hasCaptured(1))
        {
            tags.append(match.captured(1));
        }
        else if (match.hasCaptured(2) && searchWord.isEmpty())
        {
            // it might happen that we match the second capture group twice
            // if we are in the middle of typing a tag after the emote name
            // e.g. "emote ta". We therefore only consider the first match of
            // the second capture group.
            searchWord = match.captured(2);
        }
    }

    return {searchWord, tags};
}
}

namespace chatterino {

EmotePopup::EmotePopup(QWidget *parent)
    : BasePopup({BaseWindow::EnableCustomFrame, BaseWindow::DisableLayoutSave},
                parent)
    , search_(new QLineEdit())
    , notebook_(new Notebook(this))
{

    auto bounds = getApp()->getWindows()->emotePopupBounds();
    if (bounds.size().isEmpty())
    {
        bounds.setSize(QSize{300, 500} * this->scale());
    }
    this->setInitialBounds(bounds, widgets::BoundsChecking::DesiredPosition);

    auto *layout = new QVBoxLayout();
    this->getLayoutContainer()->setLayout(layout);

    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    auto *layout2 = new QHBoxLayout();
    layout2->setContentsMargins(8, 8, 8, 8);
    layout2->setSpacing(8);

    this->search_->setPlaceholderText("Search all emotes...");
    this->search_->setClearButtonEnabled(true);
    if (auto *clearButton = this->search_->findChild<QAbstractButton *>())
    {
        clearButton->setIcon(QPixmap(":/buttons/clearSearch.png"));
    }
    this->search_->installEventFilter(this);
    layout2->addWidget(this->search_);

    layout->addLayout(layout2);

    this->searchDebounce_.setSingleShot(true);
    this->searchDebounce_.setInterval(75);
    QObject::connect(&this->searchDebounce_, &QTimer::timeout, this, [this] {
        this->filterEmotes(this->search_->text());
    });
    QObject::connect(this->search_, &QLineEdit::textChanged, this,
                     [this](const QString &text) {
                         if (text.isEmpty())
                         {
                             this->searchDebounce_.stop();
                             this->filterEmotes(text);
                             return;
                         }
                         this->searchDebounce_.start();
                     });

    auto clicked = [this](const MessageLayoutElement *hoveredElement,
                          Qt::KeyboardModifiers modifiers) {
        if (hoveredElement == nullptr)
        {
            return;
        }

        const auto link = hoveredElement->getLink();
        if (modifiers.testFlag(Qt::KeyboardModifier::ControlModifier))
        {
            const auto *page = this->searchView_->isVisible()
                                   ? this->searchView_
                                   : this->notebook_->getSelectedPage();

            const auto identifier = link.value;
            const auto isEmoji = hoveredElement->getCreator().getFlags().hasAny(
                MessageElementFlag::EmojiAll);
            if (link.type != Link::InsertText || identifier.isEmpty())
            {
                return;
            }

            if (this->favouritesView_ == page)
            {
                if (isEmoji)
                {
                    this->removeFavouriteEmoji(toEmojiShortCode(identifier));
                }
                else
                {
                    this->removeFavouriteEmote(EmoteName{identifier});
                }
            }
            else if (isEmoji)
            {
                this->addFavouriteEmoji(toEmojiShortCode(identifier));
            }
            else
            {
                this->addFavouriteEmote(EmoteName{identifier});
            }

            if (!modifiers.testFlag(Qt::KeyboardModifier::ShiftModifier))
            {
                return;
            }
        }

        this->linkClicked.invoke(link);
    };

    auto makeView = [&](QString tabTitle, bool addToNotebook = true) {
        auto *view = new ChannelView(nullptr, ChannelView::Context::None,
                                     EMOTE_POPUP_MESSAGE_LIMIT);

        view->setChannel(makeEmoteChannel());
        view->setHoverAnimateOnly(true, true);
        view->setOverrideFlags(MessageElementFlags{
            MessageElementFlag::Default, MessageElementFlag::AlwaysShow,
            MessageElementFlag::EmoteImage});
        view->setEnableScrollingToBottom(false);

        view->installEventFilter(this);
        std::ignore = view->elementClicked.connect(clicked);

        if (addToNotebook)
        {
            this->notebook_->addPage(view, std::move(tabTitle));
        }

        std::ignore = view->messageMenuCreated.connect(
            [this](QMenu *menu, const MessageLayoutElement *hoveredElement) {
                if (hoveredElement == nullptr)
                {
                    return;
                }

                auto flags = hoveredElement->getCreator().getFlags();

                if (!flags.hasAny(MessageElementFlag::EmojiAll,
                                  MessageElementFlag::Emote))
                {
                    return;
                }

                QAction *favouriteAction;
                if (menu->actions().isEmpty())
                {
                    favouriteAction = menu->addAction("Favourite");
                }
                else
                {
                    favouriteAction = new QAction("Favourite", menu);
                    menu->insertAction(menu->actions().constFirst(),
                                       favouriteAction);
                }

                auto isEmoji = flags.hasAny(MessageElementFlag::EmojiAll);
                const auto &identifier = hoveredElement->getLink().value;

                favouriteAction->setCheckable(true);
                favouriteAction->setChecked(
                    isFavouriteEmoteOrEmoji(identifier, isEmoji));

                QObject::connect(
                    favouriteAction, &QAction::triggered, this,
                    [this, identifier, isEmoji](bool checked) {
                        if (!checked)
                        {
                            if (isEmoji)
                            {
                                this->removeFavouriteEmoji(
                                    toEmojiShortCode(identifier));
                            }
                            else
                            {
                                this->removeFavouriteEmote(
                                    EmoteName{identifier});
                            }
                        }
                        else
                        {
                            if (isEmoji)
                            {
                                this->addFavouriteEmoji(
                                    toEmojiShortCode(identifier));
                            }
                            else
                            {
                                this->addFavouriteEmote(EmoteName{identifier});
                            }
                        }
                    });
            });

        return view;
    };

    this->searchView_ = makeView("", false);
    this->searchView_->hide();
    layout->addWidget(this->searchView_);

    layout->addWidget(this->notebook_);
    layout->setContentsMargins(0, 0, 0, 0);

    this->favouritesView_ = makeView("Favourite");
    this->subEmotesView_ = makeView("Subs");
    this->channelEmotesView_ = makeView("Channel");
    this->globalEmotesView_ = makeView("Global");
    this->viewEmojis_ = makeView("Emojis");

    this->notebook_->select(this->subEmotesView_);

    this->addShortcuts();
    this->signalHolder_.managedConnect(getApp()->getHotkeys()->onItemsUpdated,
                                       [this]() {
                                           this->clearShortcuts();
                                           this->addShortcuts();
                                       });

    this->search_->setFocus();

    this->signalHolder_.managedConnect(
        getApp()->getAccounts()->twitch.emotesReloaded,
        [this](auto * , const auto &result) {
            if (!result)
            {

                return;
            }
            this->reloadEmotes();
            if (this->isVisible() && !this->search_->text().isEmpty())
            {
                this->filterEmotes(this->search_->text());
            }
        });

    const auto accountChanged = [this] {
        this->reloadEmotes();
        if (this->isVisible() && !this->search_->text().isEmpty())
        {
            this->filterEmotes(this->search_->text());
        }
    };
    this->signalHolder_.managedConnect(
        getApp()->getAccounts()->twitch.currentUserChanged, accountChanged);
    this->signalHolder_.managedConnect(
        getApp()->getAccounts()->kick.currentUserChanged, accountChanged);

    for (auto *setting : {&getSettings()->enableBTTVChannelEmotes,
                          &getSettings()->enableBTTVGlobalEmotes,
                          &getSettings()->enableFFZChannelEmotes,
                          &getSettings()->enableFFZGlobalEmotes,
                          &getSettings()->enableSevenTVChannelEmotes,
                          &getSettings()->enableSevenTVGlobalEmotes,
                          &getSettings()->enableSevenTVPersonalEmotes,
                          &getSettings()->enableCyexTvChannelEmotes,
                          &getSettings()->enableCyexTvGlobalEmotes,
                          &getSettings()->enableCyexTvPersonalEmotes})
    {
        setting->connect(accountChanged, this->signalHolder_, false);
    }

    for (auto *setting :
         {&getSettings()->favouriteEmojis, &getSettings()->favouriteEmotes})
    {
        setting->connect(
            [this] {
                this->favouritesLoaded_ = false;
                if (this->favouritesView_->isVisible())
                {
                    this->populateFavourites();
                }
            },
            this->signalHolder_, false);
    }

    this->themeChangedEvent();
    for (auto *setting :
         {&getSettings()->animateEmotes, &getSettings()->animationsWhenFocused})
    {
        setting->connect(
            [this](bool, auto) {
                for (auto *view :
                     {this->globalEmotesView_, this->channelEmotesView_,
                      this->subEmotesView_, this->viewEmojis_,
                      this->favouritesView_, this->searchView_})
                {
                    if (view->isVisible())
                    {
                        view->update();
                    }
                }
            },
            this->signalHolder_);
    }
}

void EmotePopup::addShortcuts()
{
    HotkeyController::HotkeyMap actions{
        {"openTab",
         [this](std::vector<QString> arguments) -> QString {
             if (arguments.empty())
             {
                 qCWarning(chatterinoHotkeys)
                     << "openTab shortcut called without arguments. Takes "
                        "only one argument: tab specifier";
                 return "openTab shortcut called without arguments. "
                        "Takes only one argument: tab specifier";
             }
             auto target = arguments.at(0);
             if (target == "last")
             {
                 this->notebook_->selectLastTab();
             }
             else if (target == "next")
             {
                 this->notebook_->selectNextTab();
             }
             else if (target == "previous")
             {
                 this->notebook_->selectPreviousTab();
             }
             else
             {
                 bool ok{false};
                 int result = target.toInt(&ok);
                 if (ok)
                 {
                     this->notebook_->selectVisibleIndex(result, false);
                 }
                 else
                 {
                     qCWarning(chatterinoHotkeys)
                         << "Invalid argument for openTab shortcut";
                     return QString("Invalid argument for openTab "
                                    "shortcut: \"%1\". Use \"last\", "
                                    "\"next\", \"previous\" or an integer.")
                         .arg(target);
                 }
             }
             this->loadTabIfNeeded(this->notebook_->getSelectedPage());
             return "";
         }},
        {"delete",
         [this](const std::vector<QString> &) -> QString {
             this->close();
             return "";
         }},
        {"scrollPage",
         [this](std::vector<QString> arguments) -> QString {
             if (arguments.empty())
             {
                 qCWarning(chatterinoHotkeys)
                     << "scrollPage hotkey called without arguments!";
                 return "scrollPage hotkey called without arguments!";
             }
             auto direction = arguments.at(0);
             auto *channelView = this->searchView_->isVisible()
                                     ? this->searchView_
                                     : dynamic_cast<ChannelView *>(
                                           this->notebook_->getSelectedPage());
             if (channelView == nullptr)
             {
                 return "No emote tab is selected";
             }

             auto &scrollbar = channelView->getScrollBar();
             if (direction == "up")
             {
                 scrollbar.offset(-scrollbar.getPageSize());
             }
             else if (direction == "down")
             {
                 scrollbar.offset(scrollbar.getPageSize());
             }
             else
             {
                 qCWarning(chatterinoHotkeys) << "Unknown scroll direction";
             }
             return "";
         }},

        {"reject", nullptr},
        {"accept", nullptr},
        {"search",
         [this](const std::vector<QString> &) -> QString {
             this->search_->setFocus();
             this->search_->selectAll();
             return "";
         }},
    };

    this->shortcuts_ = getApp()->getHotkeys()->shortcutsForCategory(
        HotkeyCategory::PopupWindow, actions, this);
}

void EmotePopup::loadChannel(ChannelPtr channel)
{
    BenchmarkGuard guard("loadChannel");

    this->channel_ = std::move(channel);
    this->twitchChannel_ = dynamic_cast<TwitchChannel *>(this->channel_.get());
    this->kickChannel_ = dynamic_cast<KickChannel *>(this->channel_.get());
    this->youtubeChannel_ =
        dynamic_cast<YouTubeChannel *>(this->channel_.get());
    this->youtubeEmotesConnection_ = pajlada::Signals::ScopedConnection{};
    if (this->youtubeChannel_)
    {
        this->youtubeEmotesConnection_ =
            this->youtubeChannel_->youtubeEmotesChanged.connect([this] {
                this->reloadEmotes();
                if (this->isVisible() && !this->search_->text().isEmpty())
                {
                    this->filterEmotes(this->search_->text());
                }
            });
    }

    this->globalEmotesView_->setChannel(makeEmoteChannel());
    this->subEmotesView_->setChannel(makeEmoteChannel());
    this->channelEmotesView_->setChannel(makeEmoteChannel());
    this->viewEmojis_->setChannel(makeEmoteChannel());
    this->searchView_->setChannel(makeEmoteChannel());
    this->favouritesView_->setChannel(makeEmoteChannel());

    if (!this->channel_)
    {
        this->setWindowTitle("Emotes");
        this->reloadEmotes();
        return;
    }

    this->setWindowTitle("Emotes in #" + this->channel_->getName());

    this->reloadEmotes();
    if (this->youtubeChannel_ || this->channel_->isTikTokChannel())
    {
        this->notebook_->select(this->channelEmotesView_);
    }
    if (this->isVisible() && !this->search_->text().isEmpty())
    {
        this->filterEmotes(this->search_->text());
    }
}

void EmotePopup::addFavouriteEmoji(const QString &shortCode)
{
    if (!shortCode.isEmpty() && !isFavouriteEmoji(shortCode))
    {
        auto codes = getSettings()->favouriteEmojis.getValue();
        codes.push_back(shortCode);
        getSettings()->favouriteEmojis = codes;
    }
}

void EmotePopup::addFavouriteEmote(const EmoteName &name)
{
    auto names = getSettings()->favouriteEmotes.getValue();
    if (!name.string.isEmpty() && !names.contains(name.string))
    {
        names.push_back(name.string);
        getSettings()->favouriteEmotes = names;
    }
}

void EmotePopup::removeFavouriteEmoji(const QString &shortCode)
{
    auto codes = getSettings()->favouriteEmojis.getValue();
    for (const auto &alias :
         getApp()->getEmotes()->getEmojis()->getShortCodeAliases(shortCode))
    {
        codes.removeAll(alias);
    }
    getSettings()->favouriteEmojis = codes;
}

void EmotePopup::removeFavouriteEmote(const EmoteName &name)
{
    auto names = getSettings()->favouriteEmotes.getValue();
    names.removeAll(name.string);
    getSettings()->favouriteEmotes = names;
}

void EmotePopup::updateFavouriteEmotesAndEmojis()
{
    auto chan = this->favouritesView_->underlyingChannel();
    chan->clearMessages();

    std::vector<EmotePtr> emotes;
    std::vector<QString> unavailableEmotes;
    for (const auto &name : getSettings()->favouriteEmotes.getValue())
    {
        if (auto emote = this->findEmote(EmoteName{name}))
        {
            emotes.push_back(*emote);
        }
        else
        {
            unavailableEmotes.push_back(name);
        }
    }

    std::vector<EmojiPtr> emojis;
    const auto codes = getSettings()->favouriteEmojis.getValue();
    if (!codes.isEmpty())
    {
        QSet<QString> remaining(codes.cbegin(), codes.cend());
        for (const auto &emoji :
             getApp()->getEmotes()->getEmojis()->getEmojis())
        {
            if (std::ranges::any_of(emoji->shortCodes,
                                    [&](const QString &code) {
                                        return remaining.remove(code);
                                    }))
            {
                emojis.push_back(emoji);
            }
            if (remaining.isEmpty())
            {
                break;
            }
        }
    }

    if (emotes.empty() && emojis.empty() && unavailableEmotes.empty())
    {
        auto msg = makeInfoTextMessage(
            "No favourites yet. Ctrl+click an emote or emoji, or choose "
            "Favourite from its menu.");
        chan->addMessage(msg, MessageContext::Original);

        return;
    }

    if (!emotes.empty())
    {
        addEmoteMessagesSorted(*chan, emotes);
    }

    if (!emojis.empty())
    {
        addEmojiMessages(*chan, emojis);
    }

    if (!unavailableEmotes.empty())
    {
        static const auto explainUnavailability =
            u"These emotes may require a specific channel or an active "
            u"subscription, or their availability could not be checked."_s;

        auto msg =
            makeInfoTextMessage("Unavailable favourites");
        chan->addMessage(msg, MessageContext::Original);

        msg = makeInfoTextMessage(explainUnavailability);
        chan->addMessage(msg, MessageContext::Original);

        addPickerMessages(
            *chan, unavailableEmotes, {},
            [](MessageBuilder &builder, const QString &name) {
                builder.emplace<TextElement>(
                    name, MessageElementFlags{MessageElementFlag::EmoteText,
                                              MessageElementFlag::AlwaysShow})
                    ->setLink(Link(Link::InsertText, name));
            });
    }
}

void EmotePopup::reloadEmotes()
{
    this->channelEmotesLoaded_ = false;
    this->subEmotesLoaded_ = false;
    this->globalEmotesLoaded_ = false;
    this->emojisLoaded_ = false;
    this->favouritesLoaded_ = false;

    if (this->channelEmotesView_)
    {
        this->channelEmotesView_->underlyingChannel()->clearMessages();
    }
    if (this->subEmotesView_)
    {
        this->subEmotesView_->underlyingChannel()->clearMessages();
    }
    if (this->globalEmotesView_)
    {
        this->globalEmotesView_->underlyingChannel()->clearMessages();
    }
    if (this->viewEmojis_)
    {
        this->viewEmojis_->underlyingChannel()->clearMessages();
    }
    if (this->favouritesView_)
    {
        this->favouritesView_->underlyingChannel()->clearMessages();
    }

    if (this->searchView_)
    {
        this->searchView_->underlyingChannel()->clearMessages();
    }

    if (this->isVisible() && this->search_->text().isEmpty())
    {
        this->loadTabIfNeeded(this->notebook_->getSelectedPage());
    }
}

void EmotePopup::loadTabIfNeeded(QWidget *page)
{
    if (page == nullptr)
    {
        return;
    }

    if (page == this->channelEmotesView_)
    {
        this->populateChannelEmotes();
    }
    else if (page == this->subEmotesView_)
    {
        this->populateSubEmotes();
    }
    else if (page == this->globalEmotesView_)
    {
        this->populateGlobalEmotes();
    }
    else if (page == this->viewEmojis_)
    {
        this->populateEmojis();
    }
    else if (page == this->favouritesView_)
    {
        this->populateFavourites();
    }
}

void EmotePopup::populateChannelEmotes()
{
    if (this->channelEmotesLoaded_ || !this->channelEmotesView_)
    {
        return;
    }
    this->channelEmotesLoaded_ = true;
    auto channelChannel = this->channelEmotesView_->underlyingChannel();
    channelChannel->clearMessages();

    if (this->channel_ && this->channel_->isTikTokChannel())
    {
        addEmotes(*channelChannel, *tikTokBuiltinEmotes(), "TikTok Emoji");
        return;
    }

    if (this->twitchChannel_)
    {
        if (Settings::instance().enableBTTVChannelEmotes)
        {
            addEmotes(*channelChannel, *this->twitchChannel_->bttvEmotes(),
                      "BetterTTV");
        }
        if (Settings::instance().enableFFZChannelEmotes)
        {
            addEmotes(*channelChannel, *this->twitchChannel_->ffzEmotes(),
                      "FrankerFaceZ");
        }
        if (Settings::instance().enableSevenTVChannelEmotes)
        {
            addEmotes(*channelChannel, *this->twitchChannel_->seventvEmotes(),
                      "7TV");
        }
    }
    if (this->kickChannel_)
    {
        if (Settings::instance().enableSevenTVChannelEmotes)
        {
            addEmotes(*channelChannel, *this->kickChannel_->seventvEmotes(),
                      "7TV");
        }
    }
    if ((this->twitchChannel_ || this->kickChannel_) &&
        Settings::instance().enableCyexTvChannelEmotes)
    {
        addEmotes(*channelChannel,
                  *CyexTv::usableEmotes(this->channel_.get()).channel,
                  "cyex.tv");
    }
    if (this->youtubeChannel_)
    {
        const auto emotes = this->youtubeChannel_->youtubeEmotes();
        if (!emotes->empty())
        {
            addEmotes(*channelChannel, *emotes, "YouTube Emoji");
        }
        else
        {
            channelChannel->addMessage(
                makeInfoTextMessage("No YouTube custom emoji available"),
                MessageContext::Original);
        }
    }
}

void EmotePopup::populateSubEmotes()
{
    if (this->subEmotesLoaded_ || !this->subEmotesView_)
    {
        return;
    }
    this->subEmotesLoaded_ = true;
    auto subChannel = this->subEmotesView_->underlyingChannel();
    subChannel->clearMessages();

    if (this->channel_ && this->channel_->isTwitchChannel())
    {
        addTwitchSubEmoteSets(
            this->twitchChannel_ ? this->twitchChannel_->localTwitchEmotes()
                                 : std::shared_ptr<const EmoteMap>{},
            *getApp()->getAccounts()->twitch.getCurrent()->accessEmoteSets(),
            *subChannel,
            this->twitchChannel_ ? this->twitchChannel_->roomId() : QString{},
            this->twitchChannel_ ? this->twitchChannel_->getName() : QString{});
    }
    for (const auto &map : personalEmotes(this->channel_))
    {
        addEmotes(*subChannel, *map, "7TV (Personal)");
    }
    if (const auto emotes = CyexTv::usableEmotes(this->channel_.get()).personal;
        !emotes->empty())
    {
        addEmotes(*subChannel, *emotes, "cyex.tv (Personal)");
    }

    if (!subChannel->hasMessages())
    {
        MessageBuilder builder;
        builder->flags.set(MessageFlag::Centered);
        builder->flags.set(MessageFlag::DisableCompactEmotes);
        builder.emplace<TextElement>("no subscription emotes available",
                                     MessageElementFlag::Text,
                                     MessageColor::System);
        subChannel->addMessage(builder.release(), MessageContext::Original);
    }
}

void EmotePopup::populateGlobalEmotes()
{
    if (this->globalEmotesLoaded_ || !this->globalEmotesView_)
    {
        return;
    }
    this->globalEmotesLoaded_ = true;
    auto globalChannel = this->globalEmotesView_->underlyingChannel();
    globalChannel->clearMessages();

    if (this->channel_ && this->channel_->isTwitchChannel())
    {
        addTwitchGlobalEmoteSets(
            *getApp()->getAccounts()->twitch.getCurrent()->accessEmoteSets(),
            *globalChannel,
            this->twitchChannel_ ? this->twitchChannel_->roomId() : QString{});
    }
    if (this->kickChannel_)
    {

        addEmotes(*globalChannel,
                  *getApp()->getKickChatServer()->globalEmotes(), "Kick");
    }
    if (!this->youtubeChannel_ &&
        (!this->channel_ || !this->channel_->isTikTokChannel()))
    {
        if (Settings::instance().enableBTTVGlobalEmotes)
        {
            addEmotes(*globalChannel, *getApp()->getBttvEmotes()->emotes(),
                      "BetterTTV");
        }
        if (Settings::instance().enableFFZGlobalEmotes)
        {
            addEmotes(*globalChannel, *getApp()->getFfzEmotes()->emotes(),
                      "FrankerFaceZ");
        }
        if (Settings::instance().enableSevenTVGlobalEmotes)
        {
            addEmotes(*globalChannel,
                      *getApp()->getSeventvEmotes()->globalEmotes(), "7TV");
        }
        if (const auto *cyexTv = getApp()->getCyexTv();
            cyexTv && Settings::instance().enableCyexTvGlobalEmotes)
        {
            addEmotes(*globalChannel, *cyexTv->globalEmotes(), "cyex.tv");
        }
    }
}

void EmotePopup::populateEmojis()
{
    if (this->emojisLoaded_ || !this->viewEmojis_)
    {
        return;
    }
    this->emojisLoaded_ = true;
    this->viewEmojis_->underlyingChannel()->clearMessages();
    loadEmojis(*this->viewEmojis_,
               getApp()->getEmotes()->getEmojis()->getEmojis());
}

void EmotePopup::populateFavourites()
{
    if (this->favouritesLoaded_ || !this->favouritesView_)
    {
        return;
    }
    this->favouritesLoaded_ = true;
    this->updateFavouriteEmotesAndEmojis();
}

void EmotePopup::releaseLoadedEmotes()
{
    if (this->channelEmotesView_)
    {
        this->channelEmotesView_->underlyingChannel()->clearMessages();
        this->channelEmotesLoaded_ = false;
    }
    if (this->subEmotesView_)
    {
        this->subEmotesView_->underlyingChannel()->clearMessages();
        this->subEmotesLoaded_ = false;
    }
    if (this->globalEmotesView_)
    {
        this->globalEmotesView_->underlyingChannel()->clearMessages();
        this->globalEmotesLoaded_ = false;
    }
    if (this->viewEmojis_)
    {
        this->viewEmojis_->underlyingChannel()->clearMessages();
        this->emojisLoaded_ = false;
    }
    if (this->favouritesView_)
    {
        this->favouritesView_->underlyingChannel()->clearMessages();
        this->favouritesLoaded_ = false;
    }

    if (this->searchView_)
    {
        this->searchView_->underlyingChannel()->clearMessages();
    }

    Image::releaseUnusedCacheEntries();
    requestTransientMemoryPressureRelief();
}

bool EmotePopup::eventFilter(QObject *object, QEvent *event)
{
    if (event->type() == QEvent::Show)
    {
        auto *page = qobject_cast<QWidget *>(object);
        if (page != nullptr)
        {
            QPointer<QWidget> guardedPage = page;
            QTimer::singleShot(0, this, [this, guardedPage] {
                if (this->isVisible() && guardedPage != nullptr &&
                    guardedPage->isVisible() &&
                    this->notebook_->getSelectedPage() == guardedPage)
                {
                    this->loadTabIfNeeded(guardedPage);
                }
            });
        }
    }

    if (object == this->search_ && event->type() == QEvent::KeyPress)
    {
        auto *keyEvent = dynamic_cast<QKeyEvent *>(event);
        if (keyEvent == QKeySequence::DeleteStartOfWord &&
            this->search_->selectionLength() > 0)
        {
            this->search_->backspace();
            return true;
        }
    }
    return false;
}

void EmotePopup::filterTwitchEmotes(std::shared_ptr<Channel> searchChannel,
                                    const QString &searchWord,
                                    const QStringList &tags)
{
    if (this->twitchChannel_)
    {
        auto local = filterEmoteMap(searchWord, tags,
                                    *this->twitchChannel_->localTwitchEmotes());
        if (!local.empty())
        {
            addEmotes(*searchChannel, local,
                      this->twitchChannel_->getName() % u" (Follower)");
        }
    }
    if (this->channel_ && this->channel_->isTwitchChannel())
    {
        const auto sets =
            *getApp()->getAccounts()->twitch.getCurrent()->accessEmoteSets();
        for (const auto &[_id, set] : *sets)
        {
            auto filtered = filterEmoteMap(searchWord, tags, set.emotes);
            if (!filtered.empty())
            {
                addEmotes(*searchChannel, std::move(filtered), set.title());
            }
        }
    }
    if (this->kickChannel_)
    {
        auto globalEmotes = filterEmoteMap(
            searchWord, tags, *getApp()->getKickChatServer()->globalEmotes());
        if (!globalEmotes.empty())
        {
            addEmotes(*searchChannel, std::move(globalEmotes), "Kick");
        }
    }

    const auto addFiltered = [&](const EmoteMap &emotes, const QString &title) {
        auto filtered = filterEmoteMap(searchWord, tags, emotes);
        if (!filtered.empty())
        {
            addEmotes(*searchChannel, std::move(filtered), title);
        }
    };
    const auto &settings = Settings::instance();
    if (settings.enableBTTVGlobalEmotes)
    {
        addFiltered(*getApp()->getBttvEmotes()->emotes(), "BetterTTV (Global)");
    }
    if (settings.enableFFZGlobalEmotes)
    {
        addFiltered(*getApp()->getFfzEmotes()->emotes(),
                    "FrankerFaceZ (Global)");
    }
    if (settings.enableSevenTVGlobalEmotes)
    {
        addFiltered(*getApp()->getSeventvEmotes()->globalEmotes(),
                    "7TV (Global)");
    }
    if (this->twitchChannel_)
    {
        if (settings.enableBTTVChannelEmotes)
        {
            addFiltered(*this->twitchChannel_->bttvEmotes(),
                        "BetterTTV (Channel)");
        }
        if (settings.enableFFZChannelEmotes)
        {
            addFiltered(*this->twitchChannel_->ffzEmotes(),
                        "FrankerFaceZ (Channel)");
        }
        if (settings.enableSevenTVChannelEmotes)
        {
            addFiltered(*this->twitchChannel_->seventvEmotes(),
                        "7TV (Channel)");
        }
    }
    if (this->kickChannel_ && settings.enableSevenTVChannelEmotes)
    {
        addFiltered(*this->kickChannel_->seventvEmotes(), "7TV (Channel)");
    }
    for (const auto &map : personalEmotes(this->channel_))
    {
        addFiltered(*map, "SevenTV (Personal)");
    }
    const auto cyexTv = CyexTv::usableEmotes(this->channel_.get());
    addFiltered(*cyexTv.global, "cyex.tv (Global)");
    addFiltered(*cyexTv.channel, "cyex.tv (Channel)");
    addFiltered(*cyexTv.personal, "cyex.tv (Personal)");
}

void EmotePopup::filterEmotes(const QString &searchText)
{
    this->searchDebounce_.stop();

    if (searchText.length() == 0)
    {
        this->notebook_->show();
        this->searchView_->hide();
        this->loadTabIfNeeded(this->notebook_->getSelectedPage());

        return;
    }
    auto searchChannel = this->searchView_->underlyingChannel();
    searchChannel->clearMessages();

    auto [searchWord, tags] = getSearchWordAndTags(searchText);

    if (this->youtubeChannel_)
    {
        auto youtubeEmotes = filterEmoteMap(
            searchWord, tags, *this->youtubeChannel_->youtubeEmotes());
        if (!youtubeEmotes.empty())
        {
            addEmotes(*searchChannel, std::move(youtubeEmotes),
                      "YouTube Emoji");
        }
    }
    else if (this->channel_ && this->channel_->isTikTokChannel())
    {
        auto emotes = filterEmoteMap(searchWord, tags, *tikTokBuiltinEmotes());
        if (!emotes.empty())
        {
            addEmotes(*searchChannel, std::move(emotes), "TikTok Emoji");
        }
    }
    else if (this->channel_ && this->channel_->isTwitchOrKickChannel())
    {
        this->filterTwitchEmotes(searchChannel, searchWord, tags);
    }

    std::vector<EmojiPtr> filteredEmojis;
    if (tags.empty())
    {
        for (const auto &emoji :
             getApp()->getEmotes()->getEmojis()->getEmojis())
        {
            if (std::ranges::any_of(
                    emoji->shortCodes, [&](const QString &code) {
                        return code.contains(searchWord, Qt::CaseInsensitive);
                    }))
            {
                filteredEmojis.push_back(emoji);
            }
        }
    }
    if (!filteredEmojis.empty())
    {
        loadEmojis(*searchChannel, filteredEmojis, "Emojis");
    }

    this->notebook_->hide();
    this->searchView_->show();
}

std::optional<EmotePtr> EmotePopup::findEmote(const EmoteName &name)
{
    if (this->channel_ && this->channel_->isTikTokChannel())
    {
        return findEmoteByName(name, *tikTokBuiltinEmotes());
    }
    if (this->youtubeChannel_)
    {
        return findEmoteByName(name, *this->youtubeChannel_->youtubeEmotes());
    }

    if (this->twitchChannel_)
    {
        auto emotesToTry = this->twitchChannel_->localTwitchEmotes();

        auto emote = findEmoteByName(name, *emotesToTry);
        if (emote)
        {
            return emote;
        }
    }
    if (this->channel_ && this->channel_->isTwitchChannel())
    {
        if (auto emote =
                getApp()->getAccounts()->twitch.getCurrent()->twitchEmote(name))
        {
            return emote;
        }
    }

    const auto &settings = Settings::instance();
    if (this->twitchChannel_)
    {
        if (auto emote = settings.enableFFZChannelEmotes
                             ? this->twitchChannel_->ffzEmote(name)
                             : std::nullopt)
        {
            return emote;
        }

        if (auto emote = settings.enableBTTVChannelEmotes
                             ? this->twitchChannel_->bttvEmote(name)
                             : std::nullopt)
        {
            return emote;
        }
    }

    const auto cyexTv = CyexTv::usableEmotes(this->channel_.get());
    const auto findCyexTvEmote = [&]() -> std::optional<EmotePtr> {
        auto emote = findEmoteByName(name, *cyexTv.channel);
        return emote ? emote : findEmoteByName(name, *cyexTv.personal);
    };
    if (prefersCyexTv())
    {
        if (auto emote = findCyexTvEmote())
        {
            return emote;
        }
    }

    if (this->twitchChannel_)
    {
        if (auto emote = settings.enableSevenTVChannelEmotes
                             ? this->twitchChannel_->seventvEmote(name)
                             : std::nullopt)
        {
            return emote;
        }
    }

    if (this->kickChannel_)
    {
        if (auto emote = settings.enableSevenTVChannelEmotes
                             ? this->kickChannel_->seventvEmote(name)
                             : nullptr)
        {
            return emote;
        }
        if (auto emote = findEmoteByName(
                name, *getApp()->getKickChatServer()->globalEmotes()))
        {
            return emote;
        }
    }
    for (const auto &map : personalEmotes(this->channel_))
    {
        if (auto emote = findEmoteByName(name, *map))
        {
            return emote;
        }
    }

    if (auto emote = findCyexTvEmote())
    {
        return emote;
    }

    if (auto emote = settings.enableFFZGlobalEmotes
                         ? getApp()->getFfzEmotes()->emote(name)
                         : std::nullopt)
    {
        return emote;
    }

    if (auto emote = settings.enableBTTVGlobalEmotes
                         ? getApp()->getBttvEmotes()->emote(name)
                         : std::nullopt)
    {
        return emote;
    }

    return fromPreferredPlatform<std::optional<EmotePtr>>(
        [&] {
            return settings.enableSevenTVGlobalEmotes
                       ? getApp()->getSeventvEmotes()->globalEmote(name)
                       : std::nullopt;
        },
        [&] {
            return findEmoteByName(name, *cyexTv.global);
        });
}

void EmotePopup::saveBounds() const
{
    if (isAppAboutToQuit())
    {
        return;
    }

    auto bounds = this->getBounds();
    if (!bounds.isNull())
    {
        getApp()->getWindows()->setEmotePopupBounds(bounds);
    }
}

void EmotePopup::resizeEvent(QResizeEvent *event)
{
    this->saveBounds();
    BasePopup::resizeEvent(event);
}

void EmotePopup::moveEvent(QMoveEvent *event)
{
    this->saveBounds();
    BasePopup::moveEvent(event);
}

void EmotePopup::themeChangedEvent()
{
    BasePopup::themeChangedEvent();

    this->setPalette(getTheme()->palette);
}

void EmotePopup::showEvent(QShowEvent *event)
{
    BasePopup::showEvent(event);
    if (this->search_->text().isEmpty())
    {
        this->loadTabIfNeeded(this->notebook_->getSelectedPage());
    }
    else
    {
        this->filterEmotes(this->search_->text());
    }
}

void EmotePopup::hideEvent(QHideEvent *event)
{
    this->searchDebounce_.stop();
    BasePopup::hideEvent(event);
    this->releaseLoadedEmotes();
}

void EmotePopup::closeEvent(QCloseEvent *event)
{
    this->saveBounds();
    BasePopup::closeEvent(event);
}

}
