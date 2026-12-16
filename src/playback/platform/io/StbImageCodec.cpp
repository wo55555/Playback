#include "StbImageCodec.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <utility>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#elif defined(_MSC_VER)
#pragma warning(push, 0)
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#endif

#define STBI_NO_STDIO
#define STBI_ONLY_PNG
#define STB_IMAGE_IMPLEMENTATION
#if __has_include(<stb_image.h>)
#include <stb_image.h>
#elif __has_include(<stb/stb_image.h>)
#include <stb/stb_image.h>
#else
#error "stb_image.h was not found in include paths"
#endif

#define STBI_WRITE_NO_STDIO
#define STB_IMAGE_WRITE_IMPLEMENTATION
#if __has_include(<stb_image_write.h>)
#include <stb_image_write.h>
#elif __has_include(<stb/stb_image_write.h>)
#include <stb/stb_image_write.h>
#else
#error "stb_image_write.h was not found in include paths"
#endif

#define STB_IMAGE_RESIZE_IMPLEMENTATION
#if __has_include(<stb_image_resize2.h>)
#include <stb_image_resize2.h>
#elif __has_include(<stb/stb_image_resize2.h>)
#include <stb/stb_image_resize2.h>
#else
#error "stb_image_resize2.h was not found in include paths"
#endif

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace playback::platform::io {

namespace {

[[nodiscard]] bool
validateRgbaEncodeArgs(uint32_t width, uint32_t height, uint8_t const* rgba, uint32_t rowPitch, int& strideOut) {
    if (width == 0 || height == 0 || !rgba) return false;

    constexpr auto maxInt      = static_cast<uint64_t>(std::numeric_limits<int>::max());
    uint64_t const minRowPitch = static_cast<uint64_t>(width) * 4;
    uint64_t const effective   = rowPitch == 0 ? minRowPitch : static_cast<uint64_t>(rowPitch);
    if (effective < minRowPitch) return false;
    if (width > maxInt || height > maxInt || effective > maxInt) return false;

    // stbi_write_png_to_mem computes (x * 4 + 1) * y in signed int.
    uint64_t const filterBytes = (minRowPitch + 1) * static_cast<uint64_t>(height);
    if (filterBytes > maxInt) return false;

    strideOut = static_cast<int>(effective);
    return true;
}

[[nodiscard]] std::vector<uint8_t>
packRgbaToRgb(uint32_t width, uint32_t height, uint8_t const* rgba, int strideBytes) {
    size_t const         rowBytes = static_cast<size_t>(width) * 3;
    std::vector<uint8_t> rgb(rowBytes * static_cast<size_t>(height));
    for (uint32_t y = 0; y < height; ++y) {
        auto const* src = rgba + static_cast<size_t>(y) * static_cast<size_t>(strideBytes);
        auto*       dst = rgb.data() + static_cast<size_t>(y) * rowBytes;
        for (uint32_t x = 0; x < width; ++x, src += 4, dst += 3) {
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
        }
    }
    return rgb;
}

[[nodiscard]] std::pair<uint32_t, uint32_t>
computeScaledDimensions(uint32_t width, uint32_t height, uint32_t maxOutWidth, uint32_t maxOutHeight) {
    bool const hasWidthLimit  = maxOutWidth > 0 && width > maxOutWidth;
    bool const hasHeightLimit = maxOutHeight > 0 && height > maxOutHeight;
    if (!hasWidthLimit && !hasHeightLimit) return {width, height};

    if (maxOutWidth > 0 && maxOutHeight > 0) {
        if (static_cast<uint64_t>(width) * maxOutHeight > static_cast<uint64_t>(height) * maxOutWidth) {
            auto const scaledHeight =
                static_cast<uint32_t>(std::max<uint64_t>(1, (static_cast<uint64_t>(height) * maxOutWidth) / width));
            return {maxOutWidth, scaledHeight};
        }
        auto const scaledWidth =
            static_cast<uint32_t>(std::max<uint64_t>(1, (static_cast<uint64_t>(width) * maxOutHeight) / height));
        return {scaledWidth, maxOutHeight};
    }

    if (hasWidthLimit) {
        auto const scaledHeight =
            static_cast<uint32_t>(std::max<uint64_t>(1, (static_cast<uint64_t>(height) * maxOutWidth) / width));
        return {maxOutWidth, scaledHeight};
    }

    auto const scaledWidth =
        static_cast<uint32_t>(std::max<uint64_t>(1, (static_cast<uint64_t>(width) * maxOutHeight) / height));
    return {scaledWidth, maxOutHeight};
}

} // namespace

bool encodeRgbaPngToMemory(
    uint32_t              width,
    uint32_t              height,
    uint8_t const*        rgba,
    uint32_t              rowPitch,
    std::vector<uint8_t>& pngOut,
    bool                  keepAlpha
) {
    pngOut.clear();
    int strideBytes = 0;
    if (!validateRgbaEncodeArgs(width, height, rgba, rowPitch, strideBytes)) return false;

    std::vector<uint8_t> rgbBuffer;
    void const*          pixelData   = rgba;
    int                  channels    = 4;
    int                  pixelStride = strideBytes;
    if (!keepAlpha) {
        rgbBuffer   = packRgbaToRgb(width, height, rgba, strideBytes);
        pixelData   = rgbBuffer.data();
        channels    = 3;
        pixelStride = static_cast<int>(width * 3);
    }

    struct MemoryWriteContext {
        std::vector<uint8_t>* buffer{};
        bool                  ok{true};
    };

    MemoryWriteContext ctx{&pngOut, true};
    auto const         writeCallback = [](void* context, void* data, int size) {
        auto* state = static_cast<MemoryWriteContext*>(context);
        if (!state || !state->buffer || !state->ok || !data || size < 0) {
            if (state) state->ok = false;
            return;
        }
        if (size == 0) return;
        auto const* bytes = static_cast<uint8_t const*>(data);
        state->buffer->insert(state->buffer->end(), bytes, bytes + size);
    };

    int const encoded = stbi_write_png_to_func(
        writeCallback,
        &ctx,
        static_cast<int>(width),
        static_cast<int>(height),
        channels,
        pixelData,
        pixelStride
    );
    if (encoded == 0 || !ctx.ok || pngOut.empty()) {
        pngOut.clear();
        return false;
    }
    return true;
}

bool encodeRgbaPngToFile(
    std::filesystem::path const& output,
    uint32_t                     width,
    uint32_t                     height,
    uint8_t const*               rgba,
    uint32_t                     rowPitch,
    bool                         keepAlpha
) {
    int strideBytes = 0;
    if (output.empty() || !validateRgbaEncodeArgs(width, height, rgba, rowPitch, strideBytes)) return false;

    std::vector<uint8_t> rgbBuffer;
    void const*          pixelData   = rgba;
    int                  channels    = 4;
    int                  pixelStride = strideBytes;
    if (!keepAlpha) {
        rgbBuffer   = packRgbaToRgb(width, height, rgba, strideBytes);
        pixelData   = rgbBuffer.data();
        channels    = 3;
        pixelStride = static_cast<int>(width * 3);
    }

    std::ofstream file(output, std::ios::binary | std::ios::trunc);
    if (!file.is_open()) return false;

    struct FileWriteContext {
        std::ofstream* stream{};
        bool           ok{true};
    };

    FileWriteContext ctx{&file, true};
    auto const       writeCallback = [](void* context, void* data, int size) {
        auto* state = static_cast<FileWriteContext*>(context);
        if (!state || !state->stream || !state->ok || !data || size < 0) {
            if (state) state->ok = false;
            return;
        }
        if (size == 0) return;
        state->stream->write(static_cast<char const*>(data), static_cast<std::streamsize>(size));
        if (!*state->stream) state->ok = false;
    };

    int const encoded = stbi_write_png_to_func(
        writeCallback,
        &ctx,
        static_cast<int>(width),
        static_cast<int>(height),
        channels,
        pixelData,
        pixelStride
    );
    if (encoded == 0 || !ctx.ok) return false;

    file.flush();
    return static_cast<bool>(file);
}

bool decodePngToRgba(
    std::span<uint8_t const> png,
    DecodedRgbaImage&        output,
    uint32_t                 maxDimension,
    uint32_t                 maxOutWidth,
    uint32_t                 maxOutHeight
) {
    output = {};
    if (png.empty() || png.size() > static_cast<size_t>(std::numeric_limits<int>::max())) return false;

    int const pngBytes   = static_cast<int>(png.size());
    int       infoWidth  = 0;
    int       infoHeight = 0;
    int       infoComp   = 0;
    if (stbi_info_from_memory(png.data(), pngBytes, &infoWidth, &infoHeight, &infoComp) == 0) return false;
    if (infoWidth <= 0 || infoHeight <= 0) return false;

    auto const headerWidth  = static_cast<uint32_t>(infoWidth);
    auto const headerHeight = static_cast<uint32_t>(infoHeight);
    if (maxDimension != 0 && (headerWidth > maxDimension || headerHeight > maxDimension)) return false;

    uint64_t const rawPixelBytes = static_cast<uint64_t>(headerWidth) * headerHeight * 4;
    if (rawPixelBytes > std::numeric_limits<size_t>::max()) return false;

    int                                       decodedWidth    = 0;
    int                                       decodedHeight   = 0;
    int                                       decodedChannels = 0;
    std::unique_ptr<stbi_uc, void (*)(void*)> decoded(
        stbi_load_from_memory(png.data(), pngBytes, &decodedWidth, &decodedHeight, &decodedChannels, STBI_rgb_alpha),
        stbi_image_free
    );
    if (!decoded || decodedWidth <= 0 || decodedHeight <= 0) return false;

    auto const srcWidth  = static_cast<uint32_t>(decodedWidth);
    auto const srcHeight = static_cast<uint32_t>(decodedHeight);
    if (maxDimension != 0 && (srcWidth > maxDimension || srcHeight > maxDimension)) return false;

    auto const [targetWidth, targetHeight] = computeScaledDimensions(srcWidth, srcHeight, maxOutWidth, maxOutHeight);
    uint64_t const targetBytes             = static_cast<uint64_t>(targetWidth) * targetHeight * 4;
    if (targetBytes > std::numeric_limits<size_t>::max()) return false;

    DecodedRgbaImage result{targetWidth, targetHeight, std::vector<uint8_t>(static_cast<size_t>(targetBytes))};
    if (targetWidth == srcWidth && targetHeight == srcHeight) {
        std::memcpy(result.rgba.data(), decoded.get(), result.rgba.size());
        output = std::move(result);
        return true;
    }

    constexpr auto maxInt = static_cast<uint32_t>(std::numeric_limits<int>::max());
    if (srcWidth > maxInt || srcHeight > maxInt || targetWidth > maxInt || targetHeight > maxInt) return false;

    unsigned char* const resized = stbir_resize_uint8_srgb(
        decoded.get(),
        static_cast<int>(srcWidth),
        static_cast<int>(srcHeight),
        0,
        result.rgba.data(),
        static_cast<int>(targetWidth),
        static_cast<int>(targetHeight),
        0,
        STBIR_RGBA
    );
    if (!resized) return false;

    output = std::move(result);
    return true;
}

bool StbImageCodec::encodeRgbaPngToMemory(
    uint32_t              width,
    uint32_t              height,
    uint8_t const*        rgba,
    uint32_t              rowPitch,
    std::vector<uint8_t>& pngOut,
    bool                  keepAlpha
) const {
    return platform::io::encodeRgbaPngToMemory(width, height, rgba, rowPitch, pngOut, keepAlpha);
}

bool StbImageCodec::encodeRgbaPngToFile(
    std::filesystem::path const& output,
    uint32_t                     width,
    uint32_t                     height,
    uint8_t const*               rgba,
    uint32_t                     rowPitch,
    bool                         keepAlpha
) const {
    return platform::io::encodeRgbaPngToFile(output, width, height, rgba, rowPitch, keepAlpha);
}

bool StbImageCodec::decodePngToRgba(
    std::span<uint8_t const> png,
    ports::DecodedRgbaImage& output,
    uint32_t                 maxDimension,
    uint32_t                 maxOutWidth,
    uint32_t                 maxOutHeight
) const {
    output = {};
    DecodedRgbaImage decoded;
    if (!platform::io::decodePngToRgba(png, decoded, maxDimension, maxOutWidth, maxOutHeight)) {
        return false;
    }
    output.width  = decoded.width;
    output.height = decoded.height;
    output.rgba   = std::move(decoded.rgba);
    return true;
}

} // namespace playback::platform::io
