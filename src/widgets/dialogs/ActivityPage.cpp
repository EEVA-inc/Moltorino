#include "widgets/dialogs/ActivityPage.hpp"

#include "providers/tiktok/TikTokTypes.hpp"
#include "providers/youtube/YouTubeApi.hpp"
#include "util/QMagicEnum.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QPlainTextEdit>
#include <QRegularExpression>
#include <QSpinBox>
#include <QToolButton>
#include <QVBoxLayout>

namespace chatterino {
namespace {
using Platform = MultiChannel::Platform;
using activityfeed::EventType;
constexpr int platformBit(Platform platform)
{
    return 1 << static_cast<int>(platform);
}

constexpr int TWITCH = platformBit(Platform::Twitch);
constexpr int KICK = platformBit(Platform::Kick);
constexpr int YOUTUBE = platformBit(Platform::YouTube);
constexpr int TIKTOK = platformBit(Platform::TikTok);
constexpr int ALL = TWITCH | KICK | YOUTUBE | TIKTOK;

struct AlertOption {
    EventType type;
    const char *label;
    int platforms;
};
constexpr AlertOption OPTIONS[]{
    {EventType::Follow, "Follows", TWITCH | TIKTOK},
    {EventType::Share, "Shares", TIKTOK},
    {EventType::Sub, "Subs and memberships", ALL},
    {EventType::GiftSub, "Gifted subs and memberships",
     TWITCH | KICK | YOUTUBE},
    {EventType::Paid, "Cheers, paid chat and gifts", ALL},
    {EventType::Raid, "Raids and hosts", TWITCH | KICK},
    {EventType::Redemption, "Reward redemptions", TWITCH | KICK},
    {EventType::Milestone, "Watch streaks and bits badges", TWITCH},
};
}  // namespace

ActivityPage::ActivityPage(QWidget *parent)
    : QWidget(parent)
{
    auto *layout = new QVBoxLayout(this);
    auto *columns = new QHBoxLayout;
    layout->addLayout(columns, 1);

    auto *channels = new QGroupBox("Channels");
    columns->addWidget(channels, 1);
    auto *channelLayout = new QVBoxLayout(channels);
    this->allOpen_ = new QCheckBox("All open chats");
    this->allOpen_->setToolTip(
        "Include chats in every tab and Multi split as they open and close.");
    channelLayout->addWidget(this->allOpen_);
    this->sourceControls_ = new QWidget;
    channelLayout->addWidget(this->sourceControls_, 1);
    auto *sources = new QVBoxLayout(this->sourceControls_);
    sources->setContentsMargins({});
    auto *row = new QHBoxLayout;
    this->platform_ = new QComboBox;
    this->platform_->setAccessibleName("Platform");
    for (auto platform : magic_enum::enum_values<Platform>())
    {
        this->platform_->addItem(qmagicenum::enumNameString(platform),
                                 QVariant::fromValue(platform));
    }
    this->name_ = new QLineEdit;
    this->name_->setClearButtonEnabled(true);
    this->name_->setPlaceholderText("Channel name");
    this->name_->setMinimumWidth(
        this->name_->fontMetrics().horizontalAdvance("Channel name  "));
    auto *add = new QToolButton;
    add->setText("Add");
    add->setAccessibleName("Add channel");
    row->addWidget(this->platform_);
    row->addWidget(this->name_, 1);
    row->addWidget(add);
    sources->addLayout(row);
    this->error_ = new QLabel;
    this->error_->setWordWrap(true);
    this->error_->hide();
    sources->addWidget(this->error_);

    this->sources_ = new QListWidget;
    this->sources_->setAccessibleName("Channels to include");
    this->sources_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Ignored);
    sources->addWidget(this->sources_, 1);
    connect(add, &QToolButton::clicked, this, [this] {
        this->addInput();
    });
    connect(this->name_, &QLineEdit::returnPressed, this, [this] {
        this->addInput();
    });
    connect(this->platform_, &QComboBox::currentIndexChanged, this, [this] {
        this->name_->setPlaceholderText(
            this->platform_->currentData().value<Platform>() ==
                    Platform::YouTube
                ? "Handle, channel or video URL"
                : "Channel name");
        this->error_->hide();
    });

    auto *alerts = new QGroupBox("Alerts");
    columns->addWidget(alerts);
    auto *checks = new QVBoxLayout(alerts);
    for (const auto &option : OPTIONS)
    {
        auto *check = new QCheckBox(option.label);
        checks->addWidget(check);
        this->alerts_.insert(option.type, check);
    }
    checks->addStretch();

    auto *fields = new QHBoxLayout;
    layout->addLayout(fields);
    const std::array labels{"Minimum bits", "Minimum Kicks",
                            "Minimum Super Chat or Sticker",
                            "Minimum TikTok gift count"};
    for (size_t i = 0; i < labels.size(); ++i)
    {
        auto *field = new QWidget;
        auto *column = new QVBoxLayout(field);
        column->setContentsMargins({});
        auto *label = new QLabel(labels[i]);
        auto *spin = new QSpinBox;
        spin->setRange(0, 1000000);
        spin->setSpecialValueText("Any amount");
        label->setBuddy(spin);
        column->addWidget(label);
        column->addWidget(spin);
        fields->addWidget(field);
        this->minimum_[i] = spin;
    }
    fields->addStretch();

    auto *hidden = new QHBoxLayout;
    auto *label = new QLabel("Hidden users");
    this->hiddenUsers_ = new QPlainTextEdit;
    this->hiddenUsers_->setPlaceholderText("One username per line");
    this->hiddenUsers_->setTabChangesFocus(true);
    this->hiddenUsers_->setMaximumHeight(
        2 * this->hiddenUsers_->fontMetrics().lineSpacing() +
        2 * (this->hiddenUsers_->frameWidth() +
             this->hiddenUsers_->document()->documentMargin()));
    label->setBuddy(this->hiddenUsers_);
    hidden->addWidget(label);
    hidden->addWidget(this->hiddenUsers_, 1);
    this->unhideAccount_ = new QToolButton;
    this->unhideAccount_->setText("Unhide account");
    this->unhideAccount_->setPopupMode(QToolButton::InstantPopup);
    auto *menu = new QMenu(this->unhideAccount_);
    this->unhideAccount_->setMenu(menu);
    connect(menu, &QMenu::triggered, this, [this, menu](QAction *action) {
        menu->removeAction(action);
        action->deleteLater();
        this->unhideAccount_->setVisible(!menu->isEmpty());
    });
    hidden->addWidget(this->unhideAccount_);
    layout->addLayout(hidden);

    connect(this->allOpen_, &QCheckBox::toggled, this, [this](bool all) {
        if (!all && !this->openChatFilter_.empty())
        {
            this->openChatFilter_ = {};
            this->allOpen_->setText("All open chats");
        }
        this->sourceControls_->setDisabled(all);
        this->updateAlerts();
    });
    connect(this->sources_, &QListWidget::itemChanged, this, [this] {
        this->error_->hide();
        this->updateAlerts();
    });
    connect(this->alerts_[EventType::Paid], &QCheckBox::toggled, this, [this] {
        this->updateAlerts();
    });
    for (const auto &channel : activityfeed::Feed::openChannels())
    {
        if (auto spec = activityfeed::Feed::sourceSpec(channel))
        {
            this->addSource(*spec, false);
        }
    }
    this->setConfig({});
}

void ActivityPage::setConfig(const activityfeed::Config &config)
{
    this->allOpen_->setChecked(config.allOpen);
    this->openChatFilter_ = config.openChatFilter;
    this->allOpen_->setText(this->openChatFilter_.empty()
                                ? "All open chats"
                                : "Open chats matching previous filters");
    for (int i = 0; i < this->sources_->count(); ++i)
    {
        this->sources_->item(i)->setCheckState(Qt::Unchecked);
    }
    for (const auto &source : config.channels)
    {
        this->addSource(source, true);
    }
    for (const auto &option : OPTIONS)
    {
        this->alerts_[option.type]->setChecked(
            !config.disabled.contains(option.type));
    }
    for (size_t i = 0; i < this->minimum_.size(); ++i)
    {
        this->minimum_[i]->setValue(config.minimum[i]);
    }
    this->hiddenUsers_->setPlainText(config.hiddenUsers.join('\n'));
    auto *menu = this->unhideAccount_->menu();
    menu->clear();
    for (const auto &user : config.hiddenAccounts)
    {
        menu->addAction(user.displayLabel())
            ->setData(QVariant::fromValue(user));
    }
    this->unhideAccount_->setVisible(!menu->isEmpty());
    this->updateAlerts();
}

activityfeed::Config ActivityPage::config() const
{
    activityfeed::Config result;
    result.allOpen = this->allOpen_->isChecked();
    result.openChatFilter = this->openChatFilter_;
    result.disabled.clear();
    for (int i = 0; i < this->sources_->count(); ++i)
    {
        auto *item = this->sources_->item(i);
        if (item->checkState() == Qt::Checked)
        {
            result.channels.append(
                item->data(Qt::UserRole).value<MultiChannel::Spec>());
        }
    }
    for (const auto &option : OPTIONS)
    {
        if (!this->alerts_[option.type]->isChecked())
        {
            result.disabled.insert(option.type);
        }
    }
    for (size_t i = 0; i < this->minimum_.size(); ++i)
    {
        result.minimum[i] = this->minimum_[i]->value();
    }
    for (const auto &line : this->hiddenUsers_->toPlainText().split('\n'))
    {
        if (auto name = line.trimmed(); !name.isEmpty())
        {
            result.hiddenUsers.append(name);
        }
    }
    for (const auto *action : this->unhideAccount_->menu()->actions())
    {
        result.hiddenAccounts.append(action->data().value<HiddenUser>());
    }
    return result;
}

void ActivityPage::selectChannel(const ChannelPtr &channel)
{
    if ((!channel || channel->isEmpty()) && this->sources_->count() == 1)
    {
        this->sources_->item(0)->setCheckState(Qt::Checked);
        return;
    }
    if (auto source = activityfeed::Feed::sourceSpec(channel))
    {
        this->addSource(*source, true);
    }
    else if (auto *multi = dynamic_cast<MultiChannel *>(channel.get()))
    {
        for (const auto &child : multi->channels())
        {
            this->selectChannel(child.channel);
        }
    }
}

void ActivityPage::addSource(const MultiChannel::Spec &source, bool selected)
{
    for (int i = 0; i < this->sources_->count(); ++i)
    {
        auto *item = this->sources_->item(i);
        const auto existing =
            item->data(Qt::UserRole).value<MultiChannel::Spec>();
        if (existing.platform == source.platform &&
            existing.anonymous == source.anonymous &&
            existing.name.compare(source.name,
                                  source.platform == Platform::YouTube
                                      ? Qt::CaseSensitive
                                      : Qt::CaseInsensitive) == 0)
        {
            if (selected)
            {
                item->setCheckState(Qt::Checked);
            }
            return;
        }
    }
    auto *item = new QListWidgetItem(
        QString("%1   %2%3")
            .arg(qmagicenum::enumNameString(source.platform), source.name,
                 source.anonymous ? " (anonymous)" : ""));
    item->setData(Qt::UserRole, QVariant::fromValue(source));
    item->setCheckState(selected ? Qt::Checked : Qt::Unchecked);
    this->sources_->addItem(item);
    this->updateAlerts();
}

bool ActivityPage::addInput()
{
    const auto platform = this->platform_->currentData().value<Platform>();
    auto name = this->name_->text().trimmed();
    QString error;
    if (platform == Platform::YouTube)
    {
        if (!YouTubeApi::isValidSource(name))
        {
            error = "Enter a YouTube handle, channel or video.";
        }
        name = YouTubeApi::normalizeSource(name);
    }
    else if (platform == Platform::TikTok)
    {
        auto handle = normalizeTikTokHandle(name);
        if (handle)
        {
            name = *handle;
        }
        else
        {
            error = "Enter a TikTok handle or LIVE URL.";
        }
    }
    else
    {
        if (name.startsWith('#') || name.startsWith('@'))
        {
            name.remove(0, 1);
        }
        static const QRegularExpression twitch("^[a-zA-Z0-9_]+$");
        static const QRegularExpression kick("^[a-zA-Z0-9_-]+$");
        if (!(platform == Platform::Twitch ? twitch : kick)
                 .match(name)
                 .hasMatch())
        {
            error = "Enter a channel name.";
        }
        name = name.toLower();
    }
    if (!error.isEmpty())
    {
        this->error_->setText(error);
        this->error_->show();
        this->name_->setFocus();
        return false;
    }
    MultiChannel::Spec source{platform, name};
    if (platform == Platform::Twitch)
    {
        for (int i = 0; i < this->sources_->count(); ++i)
        {
            auto existing = this->sources_->item(i)
                                ->data(Qt::UserRole)
                                .value<MultiChannel::Spec>();
            if (existing.platform == platform &&
                existing.name.compare(name, Qt::CaseInsensitive) == 0)
            {
                source = existing;
                if (!source.anonymous)
                {
                    break;
                }
            }
        }
    }
    this->addSource(source, true);
    this->name_->clear();
    this->error_->hide();
    return true;
}

bool ActivityPage::validate()
{
    if (this->allOpen_->isChecked())
    {
        return true;
    }
    if (!this->name_->text().trimmed().isEmpty() && !this->addInput())
    {
        return false;
    }
    if (this->config().channels.empty())
    {
        this->error_->setText("Pick a channel or choose All open chats.");
        this->error_->show();
        this->name_->setFocus();
        return false;
    }
    return true;
}

void ActivityPage::updateAlerts()
{
    int mask = 0;
    for (int i = 0; i < this->sources_->count(); ++i)
    {
        auto *item = this->sources_->item(i);
        if (item->checkState() == Qt::Checked)
        {
            mask |= platformBit(
                item->data(Qt::UserRole).value<MultiChannel::Spec>().platform);
        }
    }
    if (this->allOpen_->isChecked() || !mask)
    {
        mask = ALL;
    }
    for (const auto &option : OPTIONS)
    {
        this->alerts_[option.type]->setVisible((option.platforms & mask) != 0);
    }
    const char *subs = "Subscriptions";
    const char *gifts = "Gifted subs";
    if (mask & YOUTUBE)
    {
        subs = mask == YOUTUBE ? "Memberships" : "Subs and memberships";
        gifts = mask == YOUTUBE ? "Gift memberships"
                                : "Gifted subs and memberships";
    }
    this->alerts_[EventType::Sub]->setText(subs);
    this->alerts_[EventType::GiftSub]->setText(gifts);

    static const QHash<int, const char *> raidLabels{{TWITCH, "Raids"},
                                                     {KICK, "Hosts"}};
    this->alerts_[EventType::Raid]->setText(
        raidLabels.value(mask & (TWITCH | KICK), "Raids and hosts"));
    const QString followHint =
        (mask & TWITCH)
            ? QStringLiteral(
                  "Twitch follows need a broadcaster or moderator "
                  "account saved in Settings > Moltorino > Authentication.")
            : QString();
    this->alerts_[EventType::Follow]->setToolTip(followHint);
    this->alerts_[EventType::Follow]->setAccessibleDescription(followHint);
    static const QHash<int, const char *> paidLabels{
        {TWITCH, "Cheers"},
        {KICK, "Kicks"},
        {YOUTUBE, "Super Chats, Stickers and gifts"},
        {TIKTOK, "Gifts"}};
    this->alerts_[EventType::Paid]->setText(
        paidLabels.value(mask, "Cheers, paid chat and gifts"));

    for (size_t i = 0; i < this->minimum_.size(); ++i)
    {
        auto *spin = this->minimum_[i];
        spin->parentWidget()->setVisible((mask & (1 << i)) != 0);
        spin->setEnabled(this->alerts_[EventType::Paid]->isChecked());
    }
}
}  // namespace chatterino
