#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace playback::core::format {

inline constexpr std::size_t kMaxCacheShardRawBytes = 256u * 1024u * 1024u;

[[nodiscard]] bool encodeChunkCache(std::vector<std::string> const& payloads, std::string& outCompressed);

[[nodiscard]] bool decodeChunkCache(
    std::span<uint8_t const>  compressed,
    std::vector<std::string>& outPayloads,
    size_t                    maxUncompressedBytes = kMaxCacheShardRawBytes
);

} // namespace playback::core::format
