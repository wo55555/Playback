#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace playback::visuals {

// Shared with the GPU downsample shader through its constant buffer (matches AlphaKey::AlphaKeyTolerance).
inline constexpr uint8_t kAlphaKeyTolerance = 0;

enum class FramePixelFormat : uint8_t { Rgba8, Bgra8 };
enum class FrameColorSpace : uint8_t { SdrSrgb };

struct FrameTicket {
    uint64_t frameIndex{};
    int64_t  ptsNumerator{};
    int64_t  ptsDenominator{1};
};

struct FrameSubmission {
    uint32_t         width{};
    uint32_t         height{};
    uint32_t         sampleCount{1};
    FramePixelFormat pixelFormat{FramePixelFormat::Rgba8};
    void*            exportResource{};
    void*            commandQueue{};
    void*            completionFence{};
    uint64_t         completionFenceValue{};
    uint32_t         sourceState{};
};

struct CapturedFrame {
    FrameTicket            ticket;
    FrameSubmission        submission;
    uint32_t               width{};
    uint32_t               height{};
    uint32_t               rowPitch{};
    FramePixelFormat       pixelFormat{FramePixelFormat::Rgba8};
    FrameColorSpace        colorSpace{FrameColorSpace::SdrSrgb};
    // 0xRRGGBB; pixels of this colour become transparent before any downsampling.
    std::optional<uint32_t> alphaKey;
    // The backend already applied alphaKey, so the pixels carry real alpha.
    bool                   alphaKeyed{};
    std::vector<std::byte> pixels;
};

} // namespace playback::visuals
