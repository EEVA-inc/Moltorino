#pragma once

#include "messages/Image.hpp"
#include "providers/seventv/paints/Paint.hpp"

#include <memory>
#include <optional>
#include <vector>

namespace chatterino::cyextv {

/// A name paint from cyex.tv. The base handles what all kinds share: the
/// shadows and the paint's own colour, which replaces the user's.
class CyexTvPaint : public Paint
{
public:
    CyexTvPaint(QString name, const QString &id, std::optional<QColor> color,
                std::vector<PaintDropShadow> dropShadows);

    const std::vector<PaintDropShadow> &getDropShadows() const override;
    bool animated() const override;
    QBrush asBrush(QColor userColor, QRectF drawingRect) const override;

protected:
    virtual QBrush makeBrush(QColor background, QRectF drawingRect) const;

private:
    const std::optional<QColor> color_;
    const std::vector<PaintDropShadow> dropShadows_;
};

class CyexTvLinearPaint final : public CyexTvPaint
{
public:
    CyexTvLinearPaint(QString name, const QString &id,
                      std::optional<QColor> color, QGradientStops stops,
                      bool repeat, float angle,
                      std::vector<PaintDropShadow> dropShadows);

protected:
    QBrush makeBrush(QColor background, QRectF drawingRect) const override;

private:
    const std::shared_ptr<const Paint> gradient_;
};

class CyexTvRadialPaint final : public CyexTvPaint
{
public:
    CyexTvRadialPaint(QString name, const QString &id,
                      std::optional<QColor> color, QGradientStops stops,
                      bool repeat, bool ellipse,
                      std::vector<PaintDropShadow> dropShadows);

protected:
    QBrush makeBrush(QColor background, QRectF drawingRect) const override;

private:
    const QGradientStops stops_;
    const bool repeat_;
    const bool ellipse_;
};

/// Covers the name with a picture, keeping its aspect ratio. A repeating one is
/// as tall as the name and tiled sideways instead.
class CyexTvImagePaint final : public CyexTvPaint
{
public:
    CyexTvImagePaint(QString name, const QString &id,
                     std::optional<QColor> color, ImagePtr image, bool repeat,
                     std::vector<PaintDropShadow> dropShadows);

    bool animated() const override;
    bool loaded() const override;
    bool failed() const override;
    void ensureLoaded(bool retry = false) const override;

protected:
    QBrush makeBrush(QColor background, QRectF drawingRect) const override;

private:
    qint64 sourcePixmapCacheKey() const override;

    const ImagePtr image_;
    const bool repeat_;
};

}  // namespace chatterino::cyextv
