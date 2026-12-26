#pragma once

#include "singletons/Settings.hpp"

namespace chatterino {

inline bool prefersCyexTv()
{
    return getSettings()->preferredPlatform.getEnum() ==
           PreferredPlatform::CyexTv;
}

/// Calls the function of the platform that the user prefers, and the other one
/// if that has nothing
template <typename T>
T fromPreferredPlatform(auto &&sevenTV, auto &&cyexTv)
{
    if (prefersCyexTv())
    {
        T result = cyexTv();
        return result ? result : T(sevenTV());
    }
    T result = sevenTV();
    return result ? result : T(cyexTv());
}

}  // namespace chatterino
