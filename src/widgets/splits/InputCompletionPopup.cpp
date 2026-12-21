#include "widgets/splits/InputCompletionPopup.hpp"

#include "Application.hpp"
#include "controllers/completion/sources/UserSource.hpp"
#include "controllers/completion/strategies/ClassicEmoteStrategy.hpp"
#include "controllers/completion/strategies/ClassicUserStrategy.hpp"
#include "controllers/completion/strategies/SmartEmoteStrategy.hpp"
#include "singletons/Settings.hpp"
#include "singletons/Theme.hpp"
#include "singletons/WindowManager.hpp"
#include "util/LayoutCreator.hpp"
#include "widgets/splits/InputCompletionItem.hpp"

namespace chatterino {

InputCompletionPopup::InputCompletionPopup(QWidget *parent)
    : BasePopup({BasePopup::EnableCustomFrame, BasePopup::Frameless,
                 BasePopup::DontFocus, BaseWindow::DisableLayoutSave},
                parent)
    , model_(this)
{
    this->initLayout();
    this->themeChangedEvent();

    QObject::connect(&this->redrawTimer_, &QTimer::timeout, this, [this] {
        this->ui_.listView->viewport()->update();
    });
    this->redrawTimer_.setInterval(33);
    getSettings()->animateEmotes.connect(
        [this] {
            this->updateRedrawTimer();
        },
        this->signalHolder_, false);

    this->signalHolder_.managedConnect(
        getApp()->getWindows()->layoutRequested, [this](Channel *channel) {
            if (channel == nullptr &&
                this->currentKind_ == CompletionKind::Emote &&
                this->isVisible() && !this->redrawTimer_.isActive())
            {
                this->ui_.listView->viewport()->update();
            }
        });
}

void InputCompletionPopup::updateCompletion(const QString &text,
                                            CompletionKind kind,
                                            ChannelPtr channel)
{
    if (!channel)
    {
        this->endCompletion();
        this->hide();
        return;
    }
    if (this->currentKind_ != kind || this->currentChannel_ != channel)
    {
        this->beginCompletion(kind, std::move(channel));
    }

    assert(this->model_.hasSource());
    this->model_.updateResults(text, MAX_ENTRY_COUNT);
    if (this->model_.rowCount() == 0)
    {
        if (this->isVisible())
        {
            this->hide();
        }
        else
        {
            this->endCompletion();
        }
        return;
    }

    this->ui_.listView->setCurrentIndex(this->model_.index(0));
}

std::unique_ptr<completion::Source> InputCompletionPopup::getSource() const
{
    assert(this->currentChannel_ != nullptr);

    if (!this->currentKind_)
    {
        return nullptr;
    }

    switch (*this->currentKind_)
    {
        case CompletionKind::Emote:
            if (getSettings()->useSmartEmoteCompletion)
            {
                return std::make_unique<completion::EmoteSource>(
                    this->currentChannel_.get(),
                    std::make_unique<completion::SmartEmoteStrategy>(),
                    this->callback_);
            }
            return std::make_unique<completion::EmoteSource>(
                this->currentChannel_.get(),
                std::make_unique<completion::ClassicEmoteStrategy>(),
                this->callback_);
        case CompletionKind::User:
            return std::make_unique<completion::UserSource>(
                this->currentChannel_.get(),
                std::make_unique<completion::ClassicUserStrategy>(),
                this->callback_);
        default:
            return nullptr;
    }
}

void InputCompletionPopup::beginCompletion(CompletionKind kind,
                                           ChannelPtr channel)
{
    this->currentKind_ = kind;
    this->currentChannel_ = std::move(channel);
    this->model_.setSource(this->getSource());
    this->updateRedrawTimer();
}

void InputCompletionPopup::endCompletion()
{
    this->redrawTimer_.stop();
    this->currentKind_ = std::nullopt;
    this->currentChannel_ = nullptr;
    this->model_.setSource(nullptr);
    this->model_.clear();
}

void InputCompletionPopup::updateRedrawTimer()
{
    if (this->isVisible() && this->currentKind_ == CompletionKind::Emote &&
        getSettings()->animateEmotes)
    {
        if (!this->redrawTimer_.isActive())
        {
            this->redrawTimer_.start();
        }
    }
    else
    {
        this->redrawTimer_.stop();
    }
}

void InputCompletionPopup::setInputAction(ActionCallback callback)
{
    this->callback_ = std::move(callback);
}

bool InputCompletionPopup::eventFilter(QObject *watched, QEvent *event)
{
    return this->ui_.listView->eventFilter(watched, event);
}

bool InputCompletionPopup::hasResults() const
{
    return this->model_.rowCount() > 0;
}

void InputCompletionPopup::showEvent(QShowEvent *event)
{
    BasePopup::showEvent(event);
    this->updateRedrawTimer();
}

void InputCompletionPopup::hideEvent(QHideEvent *event)
{
    BasePopup::hideEvent(event);
    this->endCompletion();
}

void InputCompletionPopup::themeChangedEvent()
{
    BasePopup::themeChangedEvent();

    this->ui_.listView->refreshTheme(*getTheme());
}

void InputCompletionPopup::initLayout()
{
    LayoutCreator creator = {this};

    auto listView =
        creator.emplace<GenericListView>().assign(&this->ui_.listView);
    listView->setInvokeActionOnTab(true);

    listView->setModel(&this->model_);
    QObject::connect(listView.getElement(), &GenericListView::closeRequested,
                     this, [this] {
                         this->close();
                     });
}

}
