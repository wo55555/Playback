#include "playback/core/protocol/BedrockWireCodec.h"

#include "playback/core/format/ByteBuffer.h"

#include <cstdint>

namespace playback::core::protocol {

std::optional<std::string>
adaptLevelChunkClientBiomeUpdate(std::string_view payload, bool targetIncludesClientBiomeUpdate) {
    format::ByteBuffer buf(payload);
    if (!buf.getVarInt() || !buf.getVarInt() || !buf.getVarInt() || !buf.getUnsignedVarInt()) return std::nullopt;

    auto const hasLimit = buf.getByte();
    if (!hasLimit || (hasLimit.value() != 0u && !buf.getVarInt())) return std::nullopt;
    if (!buf.getByte()) return std::nullopt; // CacheEnabled
    auto const cacheMetaCount = buf.getUnsignedVarInt();
    if (!cacheMetaCount) return std::nullopt;
    for (uint32_t i = 0; i < cacheMetaCount.value(); ++i) {
        if (!buf.getUnsignedInt64()) return std::nullopt;
    }

    auto const dataLen = buf.getUnsignedVarInt();
    if (!dataLen || dataLen.value() > payload.size() - buf.mReadPointer) return std::nullopt;
    buf.mReadPointer += dataLen.value();

    auto const remaining = payload.size() - static_cast<std::size_t>(buf.mReadPointer);
    if (remaining == 1u && !targetIncludesClientBiomeUpdate) {
        return std::string(payload.substr(0, payload.size() - 1u));
    }
    if (remaining == 0u && targetIncludesClientBiomeUpdate) return std::string(payload) + '\0';
    return std::nullopt;
}

} // namespace playback::core::protocol
