#include "playback/exporting/AlphaKey.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/TransparentBackground.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace playback::exporting;

int gFailureCount = 0;

void check(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL line " << line << ": " << expr << '\n';
    ++gFailureCount;
}

#define CHECK(cond) check((cond), #cond, __LINE__)

constexpr uint32_t Key = 0x00FF00;

using Pixel = std::array<uint8_t, 4>;

// Source pixels are given as RGBA; bgra stores them swizzled the way a B8G8R8A8 swap chain would.
std::vector<Pixel> keyDownsample(
    std::vector<Pixel> const& source,
    uint32_t                  width,
    uint32_t                  height,
    uint32_t                  targetWidth,
    uint32_t                  targetHeight,
    bool                      bgra = false
) {
    std::vector<uint8_t> bytes;
    for (auto const& pixel : source) {
        if (bgra) bytes.insert(bytes.end(), {pixel[2], pixel[1], pixel[0], pixel[3]});
        else bytes.insert(bytes.end(), pixel.begin(), pixel.end());
    }
    std::vector<uint8_t> output(static_cast<size_t>(targetWidth) * targetHeight * 4, 0xCD);
    keyDownsampleRows(
        bytes.data(),
        width,
        height,
        width * 4,
        bgra,
        Key,
        output.data(),
        targetWidth,
        targetHeight,
        0,
        targetHeight
    );
    std::vector<Pixel> pixels;
    for (size_t i = 0; i < output.size(); i += 4)
        pixels.push_back({output[i], output[i + 1], output[i + 2], output[i + 3]});
    return pixels;
}

constexpr Pixel Sky{0, 255, 0, 255};
constexpr Pixel Red{200, 10, 20, 255};
constexpr Pixel Blue{10, 20, 240, 255};

void testKeyMatch() {
    CHECK(matchesAlphaKey(0, 255, 0, Key));
    CHECK(!matchesAlphaKey(6, 229, 1, Key));
    CHECK(!matchesAlphaKey(0, 254, 0, Key));
    CHECK(!matchesAlphaKey(1, 255, 0, Key));
    CHECK(matchesAlphaKey(0x12, 0x34, 0x56, 0x123456));
    CHECK(AlphaKeyTolerance == 0);
}

void testFullResolutionIsHardAlpha() {
    auto const out = keyDownsample(
        {
            Sky,
            Red,
            Pixel{6, 229, 1, 255},
            Sky
    },
        2,
        2,
        2,
        2
    );
    CHECK((out[0] == Pixel{0, 0, 0, 0}));
    CHECK((out[1] == Red));
    CHECK((out[2] == Pixel{6, 229, 1, 255}));
    CHECK((out[3] == Pixel{0, 0, 0, 0}));
}

void testSsaaFootprints() {
    // 2x: one output pixel per 2x2 block.
    auto const allSky = keyDownsample({Sky, Sky, Sky, Sky}, 2, 2, 1, 1);
    CHECK((allSky[0] == Pixel{0, 0, 0, 0}));

    auto const allRed = keyDownsample({Red, Red, Red, Red}, 2, 2, 1, 1);
    CHECK((allRed[0] == Red));

    // The colour ignores the key samples, so an edge is red at partial alpha instead of a red-green mix.
    auto const edge = keyDownsample({Sky, Red, Red, Red}, 2, 2, 1, 1);
    CHECK((edge[0] == Pixel{200, 10, 20, 191}));
    auto const half = keyDownsample({Sky, Red, Sky, Red}, 2, 2, 1, 1);
    CHECK((half[0] == Pixel{200, 10, 20, 128}));
    auto const quarter = keyDownsample({Sky, Sky, Sky, Blue}, 2, 2, 1, 1);
    CHECK((quarter[0] == Pixel{10, 20, 240, 64}));

    auto const mixed = keyDownsample({Sky, Red, Blue, Sky}, 2, 2, 1, 1);
    CHECK((mixed[0] == Pixel{105, 15, 130, 128}));

    // 3x and a non-square layout keep each block separate.
    std::vector<Pixel> wide(6 * 3, Sky);
    wide[3]           = Red;
    auto const blocks = keyDownsample(wide, 6, 3, 2, 1);
    CHECK((blocks[0] == Pixel{0, 0, 0, 0}));
    CHECK((blocks[1] == Pixel{200, 10, 20, 28}));
}

void testBgraSource() {
    auto const out = keyDownsample({Sky, Red, Red, Red}, 2, 2, 1, 1, true);
    CHECK((out[0] == Pixel{200, 10, 20, 191}));
    // A BGRA pixel whose raw bytes read 00 FF 00 is still the key.
    auto const sky = keyDownsample({Sky}, 1, 1, 1, 1, true);
    CHECK((sky[0] == Pixel{0, 0, 0, 0}));
}

void testDecisionTable() {
    using B = TransparentBackgroundBlock;
    CHECK(transparentBackgroundBlock({true, true, true}) == B::None);
    CHECK(transparentBackgroundBlock({false, true, true}) == B::Renderer);
    CHECK(transparentBackgroundBlock({false, false, false}) == B::Renderer);
    CHECK(transparentBackgroundBlock({true, false, true}) == B::SkyInactive);
    CHECK(transparentBackgroundBlock({true, false, false}) == B::SkyInactive);
    CHECK(transparentBackgroundBlock({true, true, false}) == B::FormatWithoutAlpha);

    CHECK(transparentKeyColor(false, 0x123456) == DefaultTransparentKeyColor);
    CHECK(transparentKeyColor(true, 0x123456) == 0x123456);
    CHECK(transparentKeyColor(true, 0xFF00FF00u) == 0x00FF00);
}

void testAlphaEncodeArgs() {
    auto joined = [](std::vector<std::string> const& args) {
        std::string text;
        for (auto const& arg : args) text += (text.empty() ? "" : " ") + arg;
        return text;
    };

    ExportSettings prores;
    prores.container             = ExportContainer::Mov;
    prores.videoCodec            = ExportVideoCodec::ProRes;
    prores.transparentBackground = true;
    CHECK(
        joined(buildVideoEncodeArgs(prores, "prores_ks"))
        == "-c:v prores_ks -profile:v 4 -pix_fmt yuva444p10le -movflags +faststart"
    );
    prores.container = ExportContainer::Mkv;
    CHECK(joined(buildVideoEncodeArgs(prores, "prores_ks")) == "-c:v prores_ks -profile:v 4 -pix_fmt yuva444p10le");

    ExportSettings vp9;
    vp9.container             = ExportContainer::WebM;
    vp9.videoCodec            = ExportVideoCodec::Vp9;
    vp9.transparentBackground = true;
    auto const vp9Args        = joined(buildVideoEncodeArgs(vp9, "libvpx-vp9"));
    CHECK(vp9Args.starts_with("-c:v libvpx-vp9 "));
    CHECK(vp9Args.ends_with(" -pix_fmt yuva420p"));
    // The bundled libvpx keeps the alpha plane with alt-ref frames on, so -auto-alt-ref is not needed.
    CHECK(vp9Args.find("-auto-alt-ref") == std::string::npos);

    ExportSettings png;
    png.container             = ExportContainer::PngSequence;
    png.videoCodec            = ExportVideoCodec::Png;
    png.transparentBackground = true;
    CHECK(joined(buildVideoEncodeArgs(png, "png")) == "-c:v png -pix_fmt rgba");

    // Formats without alpha keep their opaque pixel format even when the option is on.
    ExportSettings h264;
    h264.transparentBackground = true;
    CHECK(!supportsAlpha(h264.container, h264.videoCodec));
    CHECK(joined(buildVideoEncodeArgs(h264, "libx264")).find("yuva") == std::string::npos);
}

} // namespace

void runTransparentExportTests() {
    gFailureCount = 0;
    testKeyMatch();
    testFullResolutionIsHardAlpha();
    testSsaaFootprints();
    testBgraSource();
    testDecisionTable();
    testAlphaEncodeArgs();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " TransparentExport test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}
