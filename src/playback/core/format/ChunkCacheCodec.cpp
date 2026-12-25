#include "playback/core/format/ChunkCacheCodec.h"

#include <snappy.h>

#include <limits>

namespace playback::core::format {

bool encodeChunkCache(std::vector<std::string> const& payloads, std::string& outCompressed) {
    outCompressed.clear();

    size_t totalBytes = 0;
    for (auto const& payload : payloads) {
        if (payload.size() > std::numeric_limits<uint32_t>::max()) {
            return false;
        }
        size_t const entryBytes = 4u + payload.size();
        if (entryBytes > std::numeric_limits<uint32_t>::max() - totalBytes) {
            return false;
        }
        totalBytes += entryBytes;
    }

    std::string packed;
    packed.reserve(totalBytes);
    for (auto const& payload : payloads) {
        uint32_t const len = static_cast<uint32_t>(payload.size());
        packed.push_back(static_cast<char>(len & 0xFFu));
        packed.push_back(static_cast<char>((len >> 8) & 0xFFu));
        packed.push_back(static_cast<char>((len >> 16) & 0xFFu));
        packed.push_back(static_cast<char>((len >> 24) & 0xFFu));
        packed.append(payload);
    }

    snappy::Compress(packed.data(), packed.size(), &outCompressed);
    return true;
}

bool decodeChunkCache(
    std::span<uint8_t const>  compressed,
    std::vector<std::string>& outPayloads,
    size_t                    maxUncompressedBytes
) {
    outPayloads.clear();
    if (compressed.empty()) {
        return false;
    }

    auto const* compressedPtr   = reinterpret_cast<char const*>(compressed.data());
    size_t      uncompressedLen = 0;
    if (!snappy::GetUncompressedLength(compressedPtr, compressed.size(), &uncompressedLen)
        || uncompressedLen > maxUncompressedBytes) {
        return false;
    }

    std::string raw;
    if (!snappy::Uncompress(compressedPtr, compressed.size(), &raw) || raw.size() != uncompressedLen) {
        return false;
    }

    size_t offset = 0;
    while (offset < raw.size()) {
        if (raw.size() - offset < 4) {
            outPayloads.clear();
            return false;
        }
        uint32_t const len = static_cast<uint32_t>(static_cast<uint8_t>(raw[offset]))
                           | (static_cast<uint32_t>(static_cast<uint8_t>(raw[offset + 1])) << 8)
                           | (static_cast<uint32_t>(static_cast<uint8_t>(raw[offset + 2])) << 16)
                           | (static_cast<uint32_t>(static_cast<uint8_t>(raw[offset + 3])) << 24);
        offset += 4;
        if (len > raw.size() - offset) {
            outPayloads.clear();
            return false;
        }
        outPayloads.emplace_back(raw.data() + offset, len);
        offset += len;
    }

    return true;
}

} // namespace playback::core::format
