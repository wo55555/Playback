#pragma once

#include "IFrameWriter.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>

namespace playback::exporting {

class PngSequenceWriter final : public IFrameWriter {
public:
    explicit PngSequenceWriter(uint32_t capacity = 8);
    ~PngSequenceWriter() override;

    PngSequenceWriter(PngSequenceWriter const&)            = delete;
    PngSequenceWriter& operator=(PngSequenceWriter const&) = delete;

    [[nodiscard]] bool                    open(CompiledExportPlan const& plan) override;
    [[nodiscard]] FrameWriterSubmitResult trySubmit(visuals::CapturedFrame& frame) override;
    [[nodiscard]] bool                    requestFinish() override;
    void                                  requestCancel() override;
    void                                  wait() override;
    [[nodiscard]] FrameWriterStatus       status() const override;

private:
    struct OwnedFrame {
        std::filesystem::path path;
        uint64_t              sizeBytes{};
        uint64_t              fnv1a64{14695981039346656037ull};

        void               append(void const* data, std::size_t count) noexcept;
        [[nodiscard]] bool matchesFile() const;
    };

    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

} // namespace playback::exporting
