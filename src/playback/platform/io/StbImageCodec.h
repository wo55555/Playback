#pragma once

#include "playback/ports/ImageCodec.h"

#include <cstdint>
#include <filesystem>
#include <span>
#include <vector>

namespace playback::platform::io {

struct DecodedRgbaImage {
    uint32_t             width{};
    uint32_t             height{};
    std::vector<uint8_t> rgba;
};

[[nodiscard]] bool encodeRgbaPngToMemory(
    uint32_t              width,
    uint32_t              height,
    uint8_t const*        rgba,
    uint32_t              rowPitch,
    std::vector<uint8_t>& pngOut,
    bool                  keepAlpha = true
);

[[nodiscard]] bool encodeRgbaPngToFile(
    std::filesystem::path const& output,
    uint32_t                     width,
    uint32_t                     height,
    uint8_t const*               rgba,
    uint32_t                     rowPitch,
    bool                         keepAlpha = true
);

[[nodiscard]] bool decodePngToRgba(
    std::span<uint8_t const> png,
    DecodedRgbaImage&        output,
    uint32_t                 maxDimension = 0,
    uint32_t                 maxOutWidth  = 0,
    uint32_t                 maxOutHeight = 0
);

class StbImageCodec final : public ports::IImageCodec {
public:
    [[nodiscard]] bool encodeRgbaPngToMemory(
        uint32_t              width,
        uint32_t              height,
        uint8_t const*        rgba,
        uint32_t              rowPitch,
        std::vector<uint8_t>& pngOut,
        bool                  keepAlpha = true
    ) const override;

    [[nodiscard]] bool encodeRgbaPngToFile(
        std::filesystem::path const& output,
        uint32_t                     width,
        uint32_t                     height,
        uint8_t const*               rgba,
        uint32_t                     rowPitch,
        bool                         keepAlpha = true
    ) const override;

    [[nodiscard]] bool decodePngToRgba(
        std::span<uint8_t const> png,
        ports::DecodedRgbaImage& output,
        uint32_t                 maxDimension = 0,
        uint32_t                 maxOutWidth  = 0,
        uint32_t                 maxOutHeight = 0
    ) const override;
};

} // namespace playback::platform::io
