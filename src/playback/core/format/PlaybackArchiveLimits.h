#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>

namespace playback::format {

inline constexpr std::size_t kMaxArchiveMetaBytes         = 4u * 1024u * 1024u;
inline constexpr std::size_t kMaxArchiveChunkOrCacheBytes = 256u * 1024u * 1024u;

[[nodiscard]] inline bool tryAddCheckedDurationMs(std::int64_t& total, std::int64_t delta) noexcept {
    if (delta < 0 || total < 0 || total > (std::numeric_limits<int>::max)() - delta) {
        return false;
    }
    total += delta;
    return true;
}

} // namespace playback::format

namespace playback::core::format {

using playback::format::kMaxArchiveChunkOrCacheBytes;
using playback::format::kMaxArchiveMetaBytes;
using playback::format::tryAddCheckedDurationMs;

} // namespace playback::core::format
