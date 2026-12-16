#include "playback/ports/ImageCodec.h"

#include <atomic>

namespace playback::ports {

namespace {

class NullImageCodec final : public IImageCodec {
public:
    [[nodiscard]] bool encodeRgbaPngToMemory(
        uint32_t,
        uint32_t,
        uint8_t const*,
        uint32_t,
        std::vector<uint8_t>& pngOut,
        bool
    ) const override {
        pngOut.clear();
        return false;
    }

    [[nodiscard]] bool encodeRgbaPngToFile(
        std::filesystem::path const&,
        uint32_t,
        uint32_t,
        uint8_t const*,
        uint32_t,
        bool
    ) const override {
        return false;
    }

    [[nodiscard]] bool
    decodePngToRgba(std::span<uint8_t const>, DecodedRgbaImage& output, uint32_t, uint32_t, uint32_t) const override {
        output = {};
        return false;
    }
};

std::atomic<IImageCodec*> gImageCodec{nullptr};

} // namespace

void setImageCodec(IImageCodec* codec) noexcept { gImageCodec.store(codec, std::memory_order_release); }

bool hasImageCodec() noexcept { return gImageCodec.load(std::memory_order_acquire) != nullptr; }

IImageCodec* tryImageCodec() noexcept { return gImageCodec.load(std::memory_order_acquire); }

IImageCodec& imageCodec() noexcept {
    if (auto* codec = gImageCodec.load(std::memory_order_acquire)) {
        return *codec;
    }
    static NullImageCodec fallback;
    return fallback;
}

} // namespace playback::ports
