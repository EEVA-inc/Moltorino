#include "widgets/splits/InputCompletionItem.hpp"

#include "messages/Emote.hpp"
#include "messages/Image.hpp"

#include <algorithm>

namespace chatterino {

InputCompletionItem::InputCompletionItem(const EmotePtr &emote,
                                         const QString &text,
                                         ActionCallback action)
    : emote_(emote)
    , text_(text)
    , action_(action)
{
}

void InputCompletionItem::action()
{
    if (auto action = this->action_)
    {
        const auto text =
            this->emote_ ? this->emote_->name.string : this->text_;
        action(text);
    }
}

void InputCompletionItem::paint(QPainter *painter, const QRect &rect) const
{
    auto margin = 4;
    QRect textRect;
    if (this->emote_)
    {
        painter->setRenderHint(QPainter::SmoothPixmapTransform);
        painter->setRenderHint(QPainter::Antialiasing);

        auto imageHeight = ICON_SIZE.height() - margin * 2;
        const int maxIconWidth = std::max(0, rect.width() / 2);

        QRect iconRect{
            rect.topLeft() + QPoint{margin, margin},
            QSize{std::min(imageHeight, maxIconWidth), imageHeight},
        };

        if (auto image = this->emote_->images.getImage(2))
        {
            if (auto pixmap = image->pixmapOrLoad())
            {
                if (image->width() > 0 && image->height() > 0 &&
                    maxIconWidth > 0)
                {
                    const auto size = QSize(image->width(), image->height())
                                          .scaled(maxIconWidth, imageHeight,
                                                  Qt::KeepAspectRatio);
                    iconRect.setWidth(size.width());
                    QRect target(iconRect.topLeft(), size);
                    target.moveCenter(iconRect.center());
                    painter->drawPixmap(target, *pixmap);
                }
            }
        }

        const int textLeft = iconRect.right() + margin;
        const int textWidth = std::max(0, rect.right() - textLeft);
        textRect = QRect(QPoint{textLeft, iconRect.top()},
                         QSize(textWidth, iconRect.height()));
    }
    else
    {
        const int textLeft = rect.left() + margin;
        const int textWidth = std::max(0, rect.right() - textLeft);
        textRect = QRect(QPoint{textLeft, rect.top()},
                         QSize(textWidth, rect.height()));
    }

    painter->drawText(textRect, Qt::AlignLeft | Qt::AlignVCenter, this->text_);
}

QSize InputCompletionItem::sizeHint(const QRect &rect) const
{
    return QSize(rect.width(), ICON_SIZE.height());
}

}
