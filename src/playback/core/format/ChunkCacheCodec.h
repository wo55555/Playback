#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace playback::core::format {

[[nodiscard]] bool encodeChunkCache(std::vector<std::string> const& payloads, std::string& outCompressed);

[[nodiscard]] bool decodeChunkCache(
    std::span<uint8_t const>  compressed,
    std::vector<std::string>& outPayloads,
    size_t                    maxUncompressedBytes = 256u * 1024u * 1024u
);

} // namespace playback::core::format
