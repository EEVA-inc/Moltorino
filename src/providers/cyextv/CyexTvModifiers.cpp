#include "providers/cyextv/CyexTvModifiers.hpp"

#include <QStringList>

#include <algorithm>
#include <array>

namespace chatterino::cyextv {

namespace {

constexpr int MAX_CODES = 3;

constexpr std::array<ModifierInfo, 10> MODIFIERS{{
    {u"w", u"Wide", Modifier::Wide},
    {u"t", u"Tall", Modifier::Tall},
    {u"f", u"Flip", Modifier::FlipX},
    {u"fv", u"Flip vertically", Modifier::FlipY},
    {u"sm", u"Small", Modifier::Small},
    {u"g", u"Ghost", Modifier::Ghost},
    {u"o", u"Over", Modifier::Over},
    {u"s", u"Spin", Modifier::Spin},
    {u"sh", u"Shake", Modifier::Shake},
    {u"rb", u"Rainbow", Modifier::Rainbow},
}};

}  // namespace

std::span<const ModifierInfo> modifierTable()
{
    return MODIFIERS;
}

std::optional<ModifiedName> parseModifiedName(QStringView word)
{
    const auto split = word.indexOf(u'+');
    if (split <= 0)
    {
        return std::nullopt;
    }

    Modifiers modifiers;
    int count = 0;
    for (const auto code : word.sliced(split + 1).tokenize(u'+'))
    {
        const auto it = std::ranges::find(MODIFIERS, code, &ModifierInfo::code);
        if (it == MODIFIERS.end())
        {
            return std::nullopt;
        }
        if (modifiers.has(it->modifier))
        {
            continue;
        }
        if (++count > MAX_CODES)
        {
            return std::nullopt;
        }
        modifiers.set(it->modifier);
    }

    return ModifiedName{
        .base = word.first(split).toString(),
        .modifiers = modifiers,
    };
}

Modifiers allowedModifiers(Modifiers modifiers, ModifierMode mode)
{
    switch (mode)
    {
        case ModifierMode::All:
            return modifiers;
        case ModifierMode::Still:
            modifiers.unset(Modifier::Spin, Modifier::Shake, Modifier::Rainbow);
            return modifiers;
        case ModifierMode::Off:
            return {};
    }
    return {};
}

QString describeModifiers(Modifiers modifiers)
{
    QStringList names;
    for (const auto &info : MODIFIERS)
    {
        if (modifiers.has(info.modifier))
        {
            names.append(info.name.toString());
        }
    }
    return names.join(QStringLiteral(", "));
}

QSizeF modifiedSize(QSizeF size, Modifiers modifiers)
{
    if (modifiers.has(Modifier::Wide))
    {
        size.rwidth() *= 2.0;
    }
    if (modifiers.has(Modifier::Tall))
    {
        size.rheight() *= 1.6;
    }
    if (modifiers.has(Modifier::Small))
    {
        size *= 0.6;
    }
    return size;
}

}  // namespace chatterino::cyextv
