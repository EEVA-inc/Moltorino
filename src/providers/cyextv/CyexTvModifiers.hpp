#pragma once

#include "common/FlagsEnum.hpp"

#include <QSizeF>
#include <QString>
#include <QStringView>

#include <cstdint>
#include <optional>
#include <span>

namespace chatterino::cyextv {

/// Effects a chatter can add to an emote by typing `Name+code`.
enum class Modifier : uint16_t {
    None = 0,
    Wide = 1U << 0U,
    Tall = 1U << 1U,
    FlipX = 1U << 2U,
    FlipY = 1U << 3U,
    Small = 1U << 4U,
    Ghost = 1U << 5U,
    Over = 1U << 6U,
    Spin = 1U << 7U,
    Shake = 1U << 8U,
    Rainbow = 1U << 9U,
};
using Modifiers = FlagsEnum<Modifier>;

inline constexpr Modifiers MOVING_MODIFIERS{Modifier::Spin, Modifier::Shake,
                                            Modifier::Rainbow};

/// Past this many modified emotes in a message, the rest show without effects.
inline constexpr int MAX_MODIFIED_EMOTES = 8;

/// Which modifiers a channel allows.
enum class ModifierMode : uint8_t {
    All,
    /// Only the ones that don't move
    Still,
    Off,
};

struct ModifierInfo {
    QStringView code;
    QStringView name;
    Modifier modifier;
};

std::span<const ModifierInfo> modifierTable();

struct ModifiedName {
    QString base;
    Modifiers modifiers;
};

/// Splits `Name+w+f` into the emote's name and its modifiers. Returns nothing
/// if a code is unknown or there are more than three different ones.
std::optional<ModifiedName> parseModifiedName(QStringView word);

Modifiers allowedModifiers(Modifiers modifiers, ModifierMode mode);

/// The modifiers' names for a tooltip, e.g. "Wide, Flip"
QString describeModifiers(Modifiers modifiers);

/// The space an emote takes up once Wide, Tall and Small are applied
QSizeF modifiedSize(QSizeF size, Modifiers modifiers);

}  // namespace chatterino::cyextv
