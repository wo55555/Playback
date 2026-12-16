#pragma once

#include "FrameTap.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string_view>
#include <vector>

namespace playback::visuals {

inline constexpr uint32_t kReplayThumbnailWidth  = 640;
inline constexpr uint32_t kReplayThumbnailHeight = 360;

class ReplayThumbnailCaptureProvider {
public:
    virtual ~ReplayThumbnailCaptureProvider() = default;

    virtual void               requestReplayThumbnailCapture()                          = 0;
    [[nodiscard]] virtual bool saveReplayThumbnail(std::filesystem::path const& output) = 0;
    virtual void requestReplayThumbnailCapture(uint64_t /*sessionId*/) { requestReplayThumbnailCapture(); }
    virtual void cancelReplayThumbnailCapture(uint64_t /*sessionId*/) {}
    [[nodiscard]] virtual bool saveReplayThumbnail(uint64_t /*sessionId*/, std::filesystem::path const& output) {
        return saveReplayThumbnail(output);
    }
};

struct ReplayThumbnailPixels {
    uint32_t             width{};
    uint32_t             height{};
    std::vector<uint8_t> rgba;
};

class ReplayThumbnailLoader {
public:
    ReplayThumbnailLoader();
    ~ReplayThumbnailLoader();

    void                                                       beginFrame();
    void                                                       endFrame();
    void                                                       reset();
    void                                                       stop();
    [[nodiscard]] std::shared_ptr<ReplayThumbnailPixels const> request(std::filesystem::path const& path);

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

// keepAlpha false writes 24-bit RGB without the alpha channel.
[[nodiscard]] bool writeRgbaPng(
    std::filesystem::path const& output,
    uint32_t                     width,
    uint32_t                     height,
    uint8_t const*               rgba,
    uint32_t                     rowPitch,
    bool                         keepAlpha = true
);

[[nodiscard]] bool writeReplayThumbnailPng(
    std::filesystem::path const& output,
    uint32_t                     width,
    uint32_t                     height,
    uint8_t const*               rgba,
    uint32_t                     rowPitch
);

[[nodiscard]] bool writeReplayThumbnailPng(
    std::filesystem::path const& output,
    CapturedFrame const&         frame,
    uint32_t                     targetWidth,
    uint32_t                     targetHeight
);

[[nodiscard]] bool decodeReplayThumbnailPng(std::string_view png, ReplayThumbnailPixels& output);

} // namespace playback::visuals
