#pragma once

#include "playback/profiles/TargetProfile.h"

#include "ll/api/memory/Signature.h"

#include <cstdint>
#include <string_view>

namespace playback::game::sig {

// Resolves a named byte signature from activeTargetProfile() via LeviLamina's signature scanner.
[[nodiscard]] inline uintptr_t resolveSignature(std::string_view key, bool ignoreWarning = true) {
    auto const* binding = profiles::activeTargetProfile().findSignature(key);
    if (!binding || binding->pattern.empty()) return 0;
    return reinterpret_cast<uintptr_t>(ll::memory::Signature::parse(binding->pattern).view().resolve(ignoreWarning));
}

} // namespace playback::game::sig
