// SPDX-FileCopyrightText: 2020 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "widgets/listview/GenericListView.hpp"

#include "singletons/Theme.hpp"
#include "widgets/listview/GenericListModel.hpp"

#include <QKeyEvent>
#include <QPointer>

namespace chatterino {

GenericListView::GenericListView()
    : itemDelegate_(this)
{
    this->setSelectionMode(QAbstractItemView::SingleSelection);
    this->setSelectionBehavior(QAbstractItemView::SelectItems);
    this->setItemDelegate(&this->itemDelegate_);

    QObject::connect(this, &QListView::clicked, this,
                     [this](const QModelIndex &index) {
                         this->acceptCompletion(index);
                     });
}

void GenericListView::setModel(QAbstractItemModel *model)
{
    auto *casted = dynamic_cast<GenericListModel *>(model);
    assert(!model || casted);
    this->setModel(casted);
}

void GenericListView::setModel(GenericListModel *model)
{
    QListView::setModel(model);
}

void GenericListView::setInvokeActionOnTab(bool value)
{
    this->invokeActionOnTab_ = value;
}

bool GenericListView::eventFilter(QObject * , QEvent *event)
{
    if (this->model() == nullptr)
    {
        return false;
    }

    if (event->type() == QEvent::KeyPress)
    {
        auto *keyEvent = static_cast<QKeyEvent *>(event);
        int key = keyEvent->key();

        if (key == Qt::Key_Enter || key == Qt::Key_Return)
        {
            this->acceptCompletion(this->currentIndex());
            return true;
        }

        if (key == Qt::Key_Tab)
        {
            if (this->invokeActionOnTab_)
            {
                this->acceptCompletion(this->currentIndex());
            }
            else
            {
                this->focusNextCompletion();
            }

            return true;
        }

        if (key == Qt::Key_Backtab && !this->invokeActionOnTab_)
        {
            this->focusPreviousCompletion();
            return true;
        }

        if (key == Qt::Key_Down)
        {
            this->focusNextCompletion();
            return true;
        }

        if (key == Qt::Key_Up)
        {
            this->focusPreviousCompletion();
            return true;
        }

        if (key == Qt::Key_Escape)
        {
            this->requestClose();
            return true;
        }
    }

    return false;
}

void GenericListView::refreshTheme(const Theme &theme)
{
    const auto textCol = theme.window.text.name(QColor::HexArgb);

    auto accentColor = theme.accent;
    accentColor.setAlpha(100);
    const auto selCol = accentColor.name(QColor::HexArgb);

    const auto listStyle = QStringLiteral(R"(
        QListView {
            border: none;
            color: %1;
            background: transparent;
            selection-background-color: %2;
        }

        QAbstractScrollArea::corner {
            border: none;
        }

        QScrollBar {
            background: transparent;
        }
        QScrollBar:vertical {
            margin-left: 4;
        }
        QScrollBar:horizontal {
            margin-top: 4;
        }

        QScrollBar::add-line,
        QScrollBar::sub-line,
        QScrollBar::left-arrow,
        QScrollBar::right-arrow,
        QScrollBar::down-arrow,
        QScrollBar::up-arrow {
            width: 0;
            height: 0;
        }

        QScrollBar::handle {
            background: %2;
            border-radius: 4;
        }
        QScrollBar::handle:vertical {
            min-height: 8;
            width: 8;
        }
        QScrollBar::handle:horizontal {
            min-width: 8;
            height: 8;
        })")
                               .arg(textCol, selCol);

    this->setStyleSheet(listStyle);
}

bool GenericListView::acceptCompletion(const QModelIndex &index)
{
    if (!index.isValid() || index.model() != this->model())
    {
        return false;
    }
    auto *item = GenericListItem::fromVariant(index.data());
    if (!item)
    {
        return false;
    }

    const QPointer<GenericListView> self(this);
    item->action();
    if (self)
    {
        self->requestClose();
    }
    return true;
}

void GenericListView::focusNextCompletion()
{
    auto *model = this->model();
    if (!model)
    {
        return;
    }

    const int count = model->rowCount();
    if (count <= 0)
    {
        return;
    }

    const int curRow = this->currentIndex().row();
    const int newRow = (curRow + 1) % count;

    this->setCurrentIndex(model->index(newRow, 0));
}

void GenericListView::focusPreviousCompletion()
{
    auto *model = this->model();
    if (!model)
    {
        return;
    }

    const int count = model->rowCount();
    if (count <= 0)
    {
        return;
    }

    const int curRow = this->currentIndex().row();
    const int newRow = curRow <= 0 ? count - 1 : curRow - 1;

    this->setCurrentIndex(model->index(newRow, 0));
}

void GenericListView::requestClose()
{
    this->closeRequested();
}

}
