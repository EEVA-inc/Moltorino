#pragma once

#include "providers/cyextv/CyexTvData.hpp"

#include <QFont>
#include <QObject>

#include <functional>
#include <optional>
#include <unordered_map>

namespace chatterino::cyextv {

/// Fonts have letters, digits and underscores only, so names with anything
/// else keep the normal font. One trailing colon is ignored.
bool supportsNameFont(QStringView name);

/// Turns a WOFF2 file into something QFontDatabase can load. Returns an empty
/// array if that isn't possible.
QByteArray unpackFont(const QByteArray &data);

/// Whether `data` is the file that `url` names: the CDN puts files in a folder
/// named after their SHA-256.
bool matchesUrlHash(const QByteArray &data, const QString &url);

/// Loads name fonts the first time they're needed
class NameFonts final : public QObject
{
public:
    /// `onLoaded` is called when a font became available
    NameFonts(std::function<void()> onLoaded, QObject *parent);

    /// Returns `base` with its family replaced, or nothing if the font isn't
    /// available (yet).
    std::optional<QFont> get(const NameFont &font, const QFont &base);

    /// Registers the font file for `url`. Returns whether it could be loaded.
    bool load(const QString &url, const QByteArray &data);

    /// Unloads the fonts that aren't in `fonts`. A changed font has a new URL,
    /// but often the same family, so the old one could be drawn otherwise.
    void keepOnly(const std::unordered_map<QString, NameFont> &fonts);

private:
    struct LoadedFont {
        int id = -1;
        /// Empty while it's loading and after it failed
        QString family;
    };

    void request(const QString &url);
    void retryLater(const QString &url);

    std::function<void()> onLoaded_;
    /// By URL
    std::unordered_map<QString, LoadedFont> loaded_;
};

}  // namespace chatterino::cyextv
