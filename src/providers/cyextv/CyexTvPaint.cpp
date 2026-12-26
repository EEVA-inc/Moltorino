#include "providers/cyextv/CyexTvPaint.hpp"

#include "providers/seventv/paints/LinearGradientPaint.hpp"

#include <QPainter>
#include <QRadialGradient>
#include <QtMath>
#include <QTransform>

#include <algorithm>
#include <cmath>
#include <numbers>

namespace chatterino::cyextv {

CyexTvPaint::CyexTvPaint(QString name, const QString &id,
                         std::optional<QColor> color,
                         std::vector<PaintDropShadow> dropShadows)
    // The prefix keeps cached pixmaps apart from other providers' paints
    : Paint(std::move(name), QStringLiteral("cyextv:") + id)
    , color_(color)
    , dropShadows_(std::move(dropShadows))
{
}

const std::vector<PaintDropShadow> &CyexTvPaint::getDropShadows() const
{
    return this->dropShadows_;
}

bool CyexTvPaint::animated() const
{
    return false;
}

QBrush CyexTvPaint::asBrush(QColor userColor, QRectF drawingRect) const
{
    const auto background = this->color_.value_or(userColor);
    if (drawingRect.isEmpty())
    {
        return {background};
    }
    return this->makeBrush(background, drawingRect);
}

QBrush CyexTvPaint::makeBrush(QColor background, QRectF /*drawingRect*/) const
{
    return {background};
}

CyexTvLinearPaint::CyexTvLinearPaint(QString name, const QString &id,
                                     std::optional<QColor> color,
                                     QGradientStops stops, bool repeat,
                                     float angle,
                                     std::vector<PaintDropShadow> dropShadows)
    : CyexTvPaint(std::move(name), id, color, std::move(dropShadows))
    , gradient_(std::make_shared<LinearGradientPaint>(
          QString{}, QString{}, std::nullopt, std::move(stops), repeat, angle,
          std::vector<PaintDropShadow>{}))
{
}

QBrush CyexTvLinearPaint::makeBrush(QColor background, QRectF drawingRect) const
{
    return this->gradient_->asBrush(background, drawingRect);
}

CyexTvRadialPaint::CyexTvRadialPaint(QString name, const QString &id,
                                     std::optional<QColor> color,
                                     QGradientStops stops, bool repeat,
                                     bool ellipse,
                                     std::vector<PaintDropShadow> dropShadows)
    : CyexTvPaint(std::move(name), id, color, std::move(dropShadows))
    , stops_(std::move(stops))
    , repeat_(repeat)
    , ellipse_(ellipse)
{
}

QBrush CyexTvRadialPaint::makeBrush(QColor background, QRectF drawingRect) const
{
    if (this->stops_.size() < 2)
    {
        return {background};
    }

    // CSS sizes a radial gradient so that it reaches the farthest corner
    const auto halfWidth = drawingRect.width() / 2.0;
    const auto halfHeight = drawingRect.height() / 2.0;
    QSizeF radii;
    if (this->ellipse_)
    {
        radii = QSizeF(halfWidth, halfHeight) * std::numbers::sqrt2;
    }
    else
    {
        const auto radius = std::hypot(halfWidth, halfHeight);
        radii = {radius, radius};
    }

    const auto last = this->stops_.back().first;
    const auto extent = this->repeat_ && last > 0 ? last : 1.0;

    QRadialGradient gradient(QPointF(0, 0), extent);
    gradient.setSpread(this->repeat_ ? QGradient::RepeatSpread
                                     : QGradient::PadSpread);
    for (const auto &[position, color] : this->stops_)
    {
        gradient.setColorAt(std::clamp(position / extent, 0.0, 1.0),
                            overlayColors(background, color));
    }

    QBrush brush(gradient);
    brush.setTransform(QTransform::fromTranslate(drawingRect.center().x(),
                                                 drawingRect.center().y())
                           .scale(radii.width(), radii.height()));
    return brush;
}

CyexTvImagePaint::CyexTvImagePaint(QString name, const QString &id,
                                   std::optional<QColor> color, ImagePtr image,
                                   bool repeat,
                                   std::vector<PaintDropShadow> dropShadows)
    : CyexTvPaint(std::move(name), id, color, std::move(dropShadows))
    , image_(std::move(image))
    , repeat_(repeat)
{
}

bool CyexTvImagePaint::animated() const
{
    return this->image_->animated();
}

bool CyexTvImagePaint::loaded() const
{
    return this->image_->loaded();
}

bool CyexTvImagePaint::failed() const
{
    return this->image_->isEmpty();
}

void CyexTvImagePaint::ensureLoaded(bool retry) const
{
    if (retry)
    {
        this->image_->retryLoad();
    }
    else
    {
        this->image_->load();
    }
}

QBrush CyexTvImagePaint::makeBrush(QColor background, QRectF drawingRect) const
{
    const auto picture = this->image_->pixmapOrLoad();
    if (!picture || picture->isNull())
    {
        return {background};
    }

    // Brush textures ignore the device pixel ratio, so the texture is drawn
    // larger and scaled back to stay sharp on high DPI screens.
    constexpr qreal OVERSAMPLING = 2.0;
    const auto size = drawingRect.size() * OVERSAMPLING;
    QPixmap texture(std::max(1, qCeil(size.width())),
                    std::max(1, qCeil(size.height())));
    texture.fill(background);
    {
        QPainter painter(&texture);
        painter.setRenderHint(QPainter::SmoothPixmapTransform);
        const QSizeF source(picture->size());
        const auto heightScale = size.height() / source.height();
        if (this->repeat_)
        {
            const auto width = std::max(1.0, source.width() * heightScale);
            for (qreal x = 0; x < size.width(); x += width)
            {
                painter.drawPixmap(QRectF(x, 0, width, size.height()), *picture,
                                   QRectF(picture->rect()));
            }
        }
        else
        {
            QRectF target(
                QPointF(),
                source * std::max(size.width() / source.width(), heightScale));
            target.moveCenter({size.width() / 2.0, size.height() / 2.0});
            painter.drawPixmap(target, *picture, QRectF(picture->rect()));
        }
    }

    QBrush brush(texture);
    brush.setTransform(
        QTransform::fromTranslate(drawingRect.x(), drawingRect.y())
            .scale(1.0 / OVERSAMPLING, 1.0 / OVERSAMPLING));
    return brush;
}

qint64 CyexTvImagePaint::sourcePixmapCacheKey() const
{
    if (const auto pixmap = this->image_->pixmapOrLoad())
    {
        return pixmap->cacheKey();
    }
    return 0;
}

}  // namespace chatterino::cyextv
