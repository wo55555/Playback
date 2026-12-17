#pragma once

#include "IFrameWriter.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace playback::exporting {

struct ExportCoordinatorPorts {
    using WriterFactory = std::function<std::unique_ptr<IFrameWriter>(ExportFormat)>;

    WriterFactory                                                          makeWriter;
    std::function<bool(ExportFormat)>                                      isFormatAvailable;
    std::function<void(uint64_t frameIndex, bool hardCut, bool muteAudio)> onFrameAccepted;
};

class ExportCoordinator {
public:
    using WriterFactory = ExportCoordinatorPorts::WriterFactory;

    explicit ExportCoordinator(ExportCoordinatorPorts ports);
    ~ExportCoordinator();

    ExportCoordinator()                                    = delete;
    ExportCoordinator(ExportCoordinator const&)            = delete;
    ExportCoordinator& operator=(ExportCoordinator const&) = delete;

    // Only the writer and the in-flight plan use the private path. Status always names the public destination.
    [[nodiscard]] bool start(
        ExportSettings                               settings,
        state::editing::model::EditorStateExt const& project,
        std::optional<std::filesystem::path>         stagedVideoPath = std::nullopt
    );
    [[nodiscard]] FrameWriterSubmitResult trySubmit(visuals::CapturedFrame& frame);
    [[nodiscard]] bool                    finish(); // Requests asynchronous finalization.
    void                                  fail(ExportError error, std::string message);
    void                                  cancel();

    // Audio jobs always need acknowledgement. This option extends the barrier to silent jobs across starts.
    void               setDeferCompletionAck(bool defer) noexcept;
    [[nodiscard]] bool isWriterReadyForCompletionAck() const noexcept;
    // Publication survives cancellation or failure of the export's completion barrier.
    [[nodiscard]] bool hasWriterPublishedOutput() const noexcept;
    bool               acknowledgeCompletion(
                      std::optional<std::uint64_t>         finalBytesWritten = std::nullopt,
                      std::optional<std::filesystem::path> finalOutputPath   = std::nullopt
                  );
    bool failCompletion(ExportError error, std::string message);

    // Only flips the state; the driver stops starting frames and the writer simply waits for more input.
    [[nodiscard]] bool pause();
    [[nodiscard]] bool resume();
    // Returns the publication receipt, including a writer that completed while reset waited.
    bool reset();

    [[nodiscard]] ExportStatus                      status() const;
    [[nodiscard]] std::optional<CompiledExportPlan> plan() const;
    // PNG sequences are always available. Every other format defers to the injected probe.
    [[nodiscard]] bool isFormatAvailable(ExportFormat format) const;

private:
    struct Impl;
    std::unique_ptr<Impl> mImpl;
};

} // namespace playback::exporting
