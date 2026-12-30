#pragma once

#include <QString>

#include <memory>

namespace chatterino {

class Paint;

/// Whether paints on names are turned on for any provider
bool namePaintsEnabled();

/// The paint to show on a user's name. If they have one from 7TV and one from
/// cyex.tv, the `preferredPlatform` setting decides. Paints from providers
/// that are turned off are ignored.
std::shared_ptr<Paint> getNamePaint(const QString &login, bool isKick);

}  // namespace chatterino
