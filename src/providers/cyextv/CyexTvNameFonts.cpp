#include "providers/cyextv/CyexTvNameFonts.hpp"

#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "common/QLogging.hpp"
#include "debug/AssertInGuiThread.hpp"

#include <QCryptographicHash>
#include <QFontDatabase>
#include <QTimer>

#include <algorithm>
#include <chrono>

#ifdef Q_OS_WIN
#    include <dwrite_3.h>
#    include <wrl/client.h>
#endif

namespace chatterino::cyextv {

using namespace std::chrono_literals;

namespace {

constexpr qsizetype MAX_FONT_SIZE = 1024 * 1024;
constexpr auto RETRY_DELAY = 5min;

}  // namespace

bool supportsNameFont(QStringView name)
{
    if (name.endsWith(u':'))
    {
        name.chop(1);
    }
    return !name.isEmpty() && std::ranges::all_of(name, [](QChar c) {
        return (c >= u'a' && c <= u'z') || (c >= u'A' && c <= u'Z') ||
               (c >= u'0' && c <= u'9') || c == u'_';
    });
}

QByteArray unpackFont(const QByteArray &data)
{
#ifdef Q_OS_WIN
    // Qt hands fonts to DirectWrite as they are, and DirectWrite only loads
    // WOFF2 files that were unpacked first.
    using Microsoft::WRL::ComPtr;

    ComPtr<IDWriteFactory5> factory;
    if (FAILED(DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory5),
            reinterpret_cast<IUnknown **>(factory.GetAddressOf()))))
    {
        return {};
    }

    ComPtr<IDWriteFontFileStream> stream;
    if (FAILED(factory->UnpackFontFile(
            DWRITE_CONTAINER_TYPE_WOFF2, data.constData(),
            static_cast<UINT32>(data.size()), &stream)))
    {
        return {};
    }

    UINT64 size = 0;
    const void *start = nullptr;
    void *context = nullptr;
    if (FAILED(stream->GetFileSize(&size)) || size == 0 ||
        size > 16 * MAX_FONT_SIZE ||
        FAILED(stream->ReadFileFragment(&start, 0, size, &context)))
    {
        return {};
    }
    QByteArray result(static_cast<const char *>(start),
                      static_cast<qsizetype>(size));
    stream->ReleaseFileFragment(context);
    return result;
#else
    return data;
#endif
}

bool matchesUrlHash(const QByteArray &data, const QString &url)
{
    const auto hash =
        QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
    return url.contains(u'/' + QString::fromLatin1(hash) + u'/');
}

NameFonts::NameFonts(std::function<void()> onLoaded, QObject *parent)
    : QObject(parent)
    , onLoaded_(std::move(onLoaded))
{
}

std::optional<QFont> NameFonts::get(const NameFont &font, const QFont &base)
{
    assertInGuiThread();

    const auto [it, added] = this->loaded_.try_emplace(font.url);
    if (added)
    {
        this->request(font.url);
    }
    if (it->second.family.isEmpty())
    {
        return std::nullopt;
    }

    QFont result = base;
    // The normal font still draws the colon after the name
    result.setFamilies({it->second.family, base.family()});
    // These fonts have a single weight. Anything else would be synthesized.
    result.setStyleName({});
    result.setWeight(QFont::Normal);
    result.setItalic(false);
    return result;
}

bool NameFonts::load(const QString &url, const QByteArray &data)
{
    const auto unpacked = unpackFont(data);
    const auto id = unpacked.isEmpty()
                        ? -1
                        : QFontDatabase::addApplicationFontFromData(unpacked);
    const auto families = QFontDatabase::applicationFontFamilies(id);
    if (families.isEmpty())
    {
        qCWarning(chatterinoCyextv) << "Could not load name font" << url;
        return false;
    }
    this->loaded_[url] = {.id = id, .family = families.front()};
    return true;
}

void NameFonts::keepOnly(const std::unordered_map<QString, NameFont> &fonts)
{
    std::erase_if(this->loaded_, [&](const auto &entry) {
        const auto &[url, font] = entry;
        if (std::ranges::any_of(fonts, [&](const auto &it) {
                return it.second.url == url;
            }))
        {
            return false;
        }
        if (font.id != -1)
        {
            QFontDatabase::removeApplicationFont(font.id);
        }
        return true;
    });
}

void NameFonts::request(const QString &url)
{
    NetworkRequest(QUrl(url))
        .caller(this)
        .timeout(20'000)
        .maximumResponseSize(MAX_FONT_SIZE)
        // The URL has the file's hash in it, so the file never changes
        .cache([url](const QByteArray &data) {
            return matchesUrlHash(data, url);
        })
        .onSuccess([this, url](const NetworkResult &result) {
            if (!this->loaded_.contains(url))
            {
                return;  // It was replaced in the meantime
            }
            if (!matchesUrlHash(result.getData(), url))
            {
                this->retryLater(url);
                return;
            }
            if (this->load(url, result.getData()))
            {
                this->onLoaded_();
            }
        })
        .onError([this, url](const NetworkResult &result) {
            qCWarning(chatterinoCyextv) << "Could not download name font" << url
                                        << result.formatError();
            this->retryLater(url);
        })
        .execute();
}

void NameFonts::retryLater(const QString &url)
{
    QTimer::singleShot(RETRY_DELAY, this, [this, url] {
        const auto it = this->loaded_.find(url);
        if (it != this->loaded_.end() && it->second.family.isEmpty())
        {
            this->loaded_.erase(it);
        }
    });
}

}  // namespace chatterino::cyextv
