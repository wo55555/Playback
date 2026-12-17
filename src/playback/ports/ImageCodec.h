#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace playback::ports {

struct DecodedRgbaImage {
    uint32_t             width{};
    uint32_t             height{};
    std::vector<uint8_t> rgba;
};

class IImageCodec {
public:
    virtual ~IImageCodec() = default;

    [[nodiscard]] virtual bool encodeRgbaPngToFile(
        std::filesystem::path const& output,
        uint32_t                     width,
        uint32_t                     height,
        uint8_t const*               rgba,
        uint32_t                     rowPitch,
        bool                         keepAlpha = true
    ) const = 0;

    [[nodiscard]] virtual bool encodeRgbaPngToBytes(
        uint32_t              width,
        uint32_t              height,
        uint8_t const*        rgba,
        uint32_t              rowPitch,
        std::vector<uint8_t>& outPng,
        bool                  keepAlpha = true
    ) const {
        (void)width;
        (void)height;
        (void)rgba;
        (void)rowPitch;
        outPng.clear();
        (void)keepAlpha;
        return false;
    }

    [[nodiscard]] virtual bool decodePngToRgba(
        std::span<uint8_t const> png,
        DecodedRgbaImage&        output,
        uint32_t                 maxDimension = 0,
        uint32_t                 maxOutWidth  = 0,
        uint32_t                 maxOutHeight = 0
    ) const = 0;
};

void setImageCodec(IImageCodec* codec) noexcept;

[[nodiscard]] bool hasImageCodec() noexcept;

[[nodiscard]] IImageCodec* tryImageCodec() noexcept;

[[nodiscard]] IImageCodec& imageCodec() noexcept;

} // namespace playback::ports
