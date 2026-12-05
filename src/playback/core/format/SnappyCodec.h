#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace playback::core::format::snappy {

[[nodiscard]] bool compress(std::span<uint8_t const> input, std::string& outCompressed);

[[nodiscard]] bool decompress(
    std::span<uint8_t const> input,
    std::string&             outUncompressed,
    size_t                   maxOutputBytes = 256u * 1024u * 1024u
);

} // namespace playback::core::format::snappy
