#pragma once

#include "IFrameWriter.h"

#include <array>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>

namespace playback::exporting {

namespace detail {

// Both writers publish closed scratch files. Ownership transfers even on a partial copy so the caller can roll it back.
[[nodiscard]] inline ExportError
publishWriterFile(std::filesystem::path const& scratch, std::filesystem::path const& output, bool& ownsOutput) {
    std::error_code ec;
    std::filesystem::create_hard_link(scratch, output, ec);
    if (!ec) {
        ownsOutput = true;
        return ExportError::None;
    }
    if (ec == std::errc::file_exists) return ExportError::OutputExists;

    // Filesystems without hard links still need an exclusive create. Keep that handle for the entire copy.
    std::ifstream input(scratch, std::ios::binary);
    if (!input) return ExportError::WriteFailed;
    std::string name;
    try {
        name = output.string();
        if (std::filesystem::path(name).native() != output.native()) return ExportError::WriteFailed;
    } catch (std::runtime_error const&) {
        return ExportError::WriteFailed;
    }
    auto* file = std::fopen(name.c_str(), "wbx");
    if (!file) return errno == EEXIST ? ExportError::OutputExists : ExportError::WriteFailed;
    ownsOutput = true;
    std::array<char, 64 * 1024> buffer;
    bool                        copied = true;
    while (input) {
        input.read(buffer.data(), buffer.size());
        auto const count = static_cast<size_t>(input.gcount());
        if (std::fwrite(buffer.data(), 1, count, file) != count) {
            copied = false;
            break;
        }
    }
    if (std::fclose(file) != 0 || !copied || !input.eof() || input.bad()) return ExportError::WriteFailed;
    return ExportError::None;
}

} // namespace detail

class FfmpegVideoWriter final : public IFrameWriter {
public:
    // Frames arrive at full supersampled size, so depth here costs several times what a normalized frame does.
    explicit FfmpegVideoWriter(uint32_t capacity = 2);
    ~FfmpegVideoWriter() override;

    FfmpegVideoWriter(FfmpegVideoWriter const&)            = delete;
    FfmpegVideoWriter& operator=(FfmpegVideoWriter const&) = delete;

    [[nodiscard]] static bool             isAvailable();
    [[nodiscard]] bool                    open(CompiledExportPlan const& plan) override;
    [[nodiscard]] FrameWriterSubmitResult trySubmit(visuals::CapturedFrame& frame) override;
    [[nodiscard]] bool                    requestFinish() override;
    void                                  requestCancel() override;
    void                                  wait() override;
    [[nodiscard]] FrameWriterStatus       status() const override;

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

} // namespace playback::exporting
