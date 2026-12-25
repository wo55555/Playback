#include "PlayerSkinService.h"

namespace playback::core::protocol {

bool isZeroPlayerUuid(PlayerUuid const& uuid) noexcept { return uuid == PlayerUuid{}; }

bool isValidSkinRgbaDimensions(std::uint32_t width, std::uint32_t height, std::size_t byteCount) noexcept {
    return width >= 1 && width <= kMaxReplaySkinDimension && height >= 1 && height <= kMaxReplaySkinDimension
        && static_cast<std::uint64_t>(width) * height * 4ULL == byteCount;
}

bool hasUsablePlayerSkinWirePayload(std::span<std::uint8_t const> payload, bool usesTwoLeadingStrings) noexcept {
    if (payload.size() <= PlayerUuid{}.size()) return false;
    payload = payload.subspan(PlayerUuid{}.size());

    auto readLength = [&](std::uint32_t& value) {
        value = 0;
        for (unsigned shift = 0; shift < 35; shift += 7) {
            if (payload.empty()) return false;
            auto const byte = payload.front();
            if (shift == 28 && byte > 0x0fu) return false;
            payload = payload.subspan(1);
            value |= static_cast<std::uint32_t>(byte & 0x7fu) << shift;
            if ((byte & 0x80u) == 0) return value <= payload.size();
        }
        return false;
    };

    // Older layouts include the account ID between the skin ID and resource patch.
    std::uint32_t length;
    for (int fields = usesTwoLeadingStrings ? 2 : 3; fields > 0; --fields) {
        if (!readLength(length)) return false;
        payload = payload.subspan(length);
    }

    if (payload.size() < 8) return false;
    auto readDimension = [&] {
        std::uint32_t value = 0;
        for (unsigned i = 0; i < 4; ++i) value |= static_cast<std::uint32_t>(payload[i]) << (8 * i);
        payload = payload.subspan(4);
        return value;
    };
    auto const width  = readDimension();
    auto const height = readDimension();
    return readLength(length) && isValidSkinRgbaDimensions(width, height, length);
}

} // namespace playback::core::protocol
