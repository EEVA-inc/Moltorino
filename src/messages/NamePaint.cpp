#include "messages/NamePaint.hpp"

#include "Application.hpp"
#include "providers/cyextv/CyexTv.hpp"
#include "providers/seventv/SeventvPaints.hpp"
#include "singletons/Settings.hpp"
#include "util/PreferredPlatform.hpp"

namespace chatterino {

bool namePaintsEnabled()
{
    const auto *settings = getSettings();
    return settings->displaySevenTVPaints || settings->displayCyexTvPaints;
}

std::shared_ptr<Paint> getNamePaint(const QString &login, bool isKick)
{
    const auto sevenTV = [&]() -> std::shared_ptr<Paint> {
        if (!getSettings()->displaySevenTVPaints)
        {
            return nullptr;
        }
        return getApp()->getSeventvPaints()->getPaint(login.toLower(), isKick);
    };
    const auto cyexTv = [&]() -> std::shared_ptr<Paint> {
        const auto *provider = getApp()->getCyexTv();
        if (!provider)
        {
            return nullptr;
        }
        return provider->paint(
            isKick ? cyextv::Platform::Kick : cyextv::Platform::Twitch, login);
    };

    return fromPreferredPlatform<std::shared_ptr<Paint>>(sevenTV, cyexTv);
}

}  // namespace chatterino
