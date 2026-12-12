#pragma once

#include <cstdint>

namespace playback::exporting {

// The solid sky clears to the exact key, so only bit-exact samples become transparent. Shared with the GPU downsample
// shader through its constant buffer.
inline constexpr uint32_t AlphaKeyTolerance = 0;

[[nodiscard]] constexpr bool matchesAlphaKey(uint8_t red, uint8_t green, uint8_t blue, uint32_t key) noexcept {
    auto const within = [](uint32_t value, uint32_t target) {
        return (value > target ? value - target : target - value) <= AlphaKeyTolerance;
    };
    return within(red, (key >> 16) & 0xFF) && within(green, (key >> 8) & 0xFF) && within(blue, key & 0xFF);
}

// Sums of the opaque samples in one output footprint; key samples add nothing.
struct AlphaKeySum {
    uint32_t red{};
    uint32_t green{};
    uint32_t blue{};
    uint32_t opaque{};
    uint32_t samples{};

    constexpr void add(uint8_t r, uint8_t g, uint8_t b, uint32_t key) noexcept {
        ++samples;
        if (matchesAlphaKey(r, g, b, key)) return;
        red   += r;
        green += g;
        blue  += b;
        ++opaque;
    }

    // Straight alpha: the colour averages only the opaque samples, so edges carry no key-coloured fringe.
    constexpr void resolve(uint8_t* rgba) const noexcept {
        if (opaque == 0 || samples == 0) {
            rgba[0] = rgba[1] = rgba[2] = rgba[3] = 0;
            return;
        }
        auto const half = opaque / 2;
        rgba[0]         = static_cast<uint8_t>((red + half) / opaque);
        rgba[1]         = static_cast<uint8_t>((green + half) / opaque);
        rgba[2]         = static_cast<uint8_t>((blue + half) / opaque);
        rgba[3]         = static_cast<uint8_t>((opaque * 255u + samples / 2) / samples);
    }
};

// Keys and box-averages output rows [firstRow, lastRow) into packed RGBA. Each output pixel covers the source rectangle
// it maps to, so integer SSAA factors use exact blocks and equal sizes key one sample per pixel.
inline void keyDownsampleRows(
    uint8_t const* source,
    uint32_t       sourceWidth,
    uint32_t       sourceHeight,
    uint32_t       sourceRowPitch,
    bool           bgra,
    uint32_t       key,
    uint8_t*       destination,
    uint32_t       targetWidth,
    uint32_t       targetHeight,
    uint32_t       firstRow,
    uint32_t       lastRow
) noexcept {
    uint32_t const redIndex  = bgra ? 2 : 0;
    uint32_t const blueIndex = bgra ? 0 : 2;
    for (uint32_t y = firstRow; y < lastRow; ++y) {
        auto const top    = static_cast<uint64_t>(y) * sourceHeight / targetHeight;
        auto const bottom = static_cast<uint64_t>(y + 1) * sourceHeight / targetHeight;
        auto*      out    = destination + static_cast<uint64_t>(y) * targetWidth * 4;
        for (uint32_t x = 0; x < targetWidth; ++x, out += 4) {
            auto const  left  = static_cast<uint64_t>(x) * sourceWidth / targetWidth;
            auto const  right = static_cast<uint64_t>(x + 1) * sourceWidth / targetWidth;
            AlphaKeySum sum;
            for (auto sourceY = top; sourceY < (bottom > top ? bottom : top + 1); ++sourceY) {
                auto const* pixel = source + sourceY * sourceRowPitch + left * 4;
                for (auto sourceX = left; sourceX < (right > left ? right : left + 1); ++sourceX, pixel += 4) {
                    sum.add(pixel[redIndex], pixel[1], pixel[blueIndex], key);
                }
            }
            sum.resolve(out);
        }
    }
}

} // namespace playback::exporting
