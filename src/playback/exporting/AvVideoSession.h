#pragma once

#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/ExportTypes.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace playback::exporting {

struct AvVideoSessionConfig {
    std::filesystem::path outputPath;
    uint32_t              width{0};
    uint32_t              height{0};
    FrameRate             frameRate{60, 1};
    VideoEncoderPlan      plan;
};

class AvVideoSession {
public:
    AvVideoSession();
    ~AvVideoSession();

    AvVideoSession(AvVideoSession const&)            = delete;
    AvVideoSession& operator=(AvVideoSession const&) = delete;

    [[nodiscard]] bool open(AvVideoSessionConfig const& config, std::string& errorOut);
    [[nodiscard]] bool writeRgbaFrame(uint8_t const* rgba, uint32_t rowPitchBytes, std::string& errorOut);
    [[nodiscard]] bool finish(std::string& errorOut);
    void               abort() noexcept;

    [[nodiscard]] bool     isOpen() const noexcept;
    [[nodiscard]] uint64_t framesWritten() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

} // namespace playback::exporting
