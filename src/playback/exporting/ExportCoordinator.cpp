#include "ExportCoordinator.h"

#include "ExportPlanCompiler.h"

#include "playback/audio/ExternalAudioMixer.h"
#include "playback/state/editing/models/EditorStateExt.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <system_error>
#include <utility>

namespace playback::exporting {

namespace {

bool hasPngExtension(std::filesystem::path const& path) {
    auto const ext = path.extension().u8string();
    if (ext.size() != 4) return false;
    auto const lower = [](char8_t ch) { return std::tolower(static_cast<unsigned char>(ch)); };
    return ext[0] == u8'.' && lower(ext[1]) == 'p' && lower(ext[2]) == 'n' && lower(ext[3]) == 'g';
}

uint64_t measureExportedOutputBytes(std::filesystem::path const& outputPath, ExportFormat format) {
    std::error_code ec;
    if (format == ExportFormat::PngSequence) {
        if (!std::filesystem::is_directory(outputPath, ec) || ec) return 0;
        uint64_t                            totalBytes = 0;
        std::filesystem::directory_iterator it(outputPath, ec);
        if (ec) return 0;
        for (std::filesystem::directory_iterator end; it != end; it.increment(ec)) {
            if (ec) return 0;
            std::error_code entryEc;
            if (!it->is_regular_file(entryEc) || entryEc) continue;
            if (!hasPngExtension(it->path())) continue;
            auto const size = it->file_size(entryEc);
            if (!entryEc) totalBytes += size;
        }
        if (ec) return 0;
        return totalBytes;
    }
    if (!std::filesystem::is_regular_file(outputPath, ec) || ec) return 0;
    auto const size = std::filesystem::file_size(outputPath, ec);
    return ec ? 0 : size;
}

} // namespace

struct ExportCoordinator::Impl {
    explicit Impl(ExportCoordinatorPorts injected) : ports(std::move(injected)) {}

    ExportCoordinatorPorts                ports;
    std::unique_ptr<IFrameWriter>         writer;
    std::optional<CompiledExportPlan>     compiledPlan;
    std::mutex                            operationMutex;
    mutable std::mutex                    mutex;
    ExportStatus                          currentStatus;
    ExportError                           pendingError{ExportError::None};
    std::string                           pendingMessage;
    bool                                  mDeferCompletionAck{};
    bool                                  requiresAudioPostProcess{};
    bool                                  mWriterReadyForCompletionAck{};
    bool                                  mWriterPublishedOutput{};
    bool                                  receiptAcknowledged{};
    std::chrono::steady_clock::time_point startedAt{};
    std::chrono::steady_clock::time_point pausedAt{};
    std::chrono::steady_clock::duration   pausedDuration{std::chrono::steady_clock::duration::zero()};

    void completeLocked(std::optional<std::uint64_t> finalBytesWritten = std::nullopt) {
        auto const now = std::chrono::steady_clock::now();
        if (pausedAt != std::chrono::steady_clock::time_point{}) {
            pausedDuration += now - pausedAt;
            pausedAt        = {};
        }
        if (startedAt != std::chrono::steady_clock::time_point{}) {
            currentStatus.elapsedSeconds =
                std::max(0.0, std::chrono::duration<double>(now - startedAt - pausedDuration).count());
        }
        currentStatus.outputBytes = finalBytesWritten
                                      ? *finalBytesWritten
                                      : measureExportedOutputBytes(currentStatus.outputPath, currentStatus.format);

        receiptAcknowledged          = mWriterReadyForCompletionAck;
        mWriterReadyForCompletionAck = false;
        currentStatus.state          = ExportState::Completed;
        currentStatus.error          = ExportError::None;
    }

    void setCancelledLocked() {
        mWriterReadyForCompletionAck = false;
        currentStatus.state          = ExportState::Cancelled;
        currentStatus.error          = ExportError::Cancelled;
        currentStatus.message        = "Export cancelled";
    }

    void setFailureLocked(ExportError error, std::string message) {
        mWriterReadyForCompletionAck = false;
        currentStatus.state          = ExportState::Faulted;
        currentStatus.error          = error;
        currentStatus.message        = std::move(message);
        pendingError                 = ExportError::None;
        pendingMessage.clear();
    }

    void requestFailureLocked(ExportError error, std::string message) {
        if (pendingError == ExportError::None) {
            pendingError   = error;
            pendingMessage = std::move(message);
        }
        currentStatus.state = writer ? ExportState::Cancelling : ExportState::Faulted;
        currentStatus.error = ExportError::None;
    }

    void refreshWriterStatusLocked() {
        if (!writer || mWriterReadyForCompletionAck || receiptAcknowledged) return;
        auto const writerStatus       = writer->status();
        currentStatus.format          = compiledPlan ? compiledPlan->settings.format : currentStatus.format;
        currentStatus.submittedFrames = writerStatus.submittedFrames;
        currentStatus.writtenFrames   = writerStatus.writtenFrames;
        currentStatus.latestFramePath = writerStatus.latestFramePath;
        if (writerStatus.state == FrameWriterState::Completed) mWriterPublishedOutput = true;

        if ((currentStatus.state == ExportState::Running || currentStatus.state == ExportState::Paused
             || currentStatus.state == ExportState::Finalizing)
            && writerStatus.error != ExportError::None) {
            requestFailureLocked(writerStatus.error, writerStatus.message);
            writer->requestCancel();
            return;
        }
        if (currentStatus.state == ExportState::Completed) {
            currentStatus.outputBytes = measureExportedOutputBytes(currentStatus.outputPath, currentStatus.format);
            return;
        }
        if (currentStatus.state == ExportState::Finalizing && writerStatus.state == FrameWriterState::Completed) {
            if (mDeferCompletionAck || requiresAudioPostProcess) {
                mWriterReadyForCompletionAck = true;
            } else {
                completeLocked();
            }
            return;
        }
        if (currentStatus.state != ExportState::Cancelling) return;

        if (writerStatus.state == FrameWriterState::Completed || writerStatus.state == FrameWriterState::Cancelled) {
            if (pendingError != ExportError::None) {
                setFailureLocked(pendingError, pendingMessage);
            } else {
                setCancelledLocked();
            }
        } else if (writerStatus.state == FrameWriterState::Faulted) {
            setFailureLocked(
                pendingError != ExportError::None ? pendingError : writerStatus.error,
                !pendingMessage.empty()
                    ? pendingMessage
                    : (writerStatus.message.empty() ? "The export writer failed" : writerStatus.message)
            );
        }
    }
};

ExportCoordinator::ExportCoordinator(ExportCoordinatorPorts ports) : mImpl(std::make_unique<Impl>(std::move(ports))) {}

ExportCoordinator::~ExportCoordinator() { reset(); }

bool ExportCoordinator::start(
    ExportSettings                               settings,
    state::editing::model::EditorStateExt const& project,
    std::optional<std::filesystem::path>         stagedVideoPath
) {
    std::scoped_lock              operationLock(mImpl->operationMutex);
    std::unique_ptr<IFrameWriter> previousWriter;
    {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->refreshWriterStatusLocked();
        if (isExportActive(mImpl->currentStatus.state)) return false;
        previousWriter = std::move(mImpl->writer);
        mImpl->compiledPlan.reset();
        mImpl->requiresAudioPostProcess     = false;
        mImpl->mWriterReadyForCompletionAck = false;
        mImpl->mWriterPublishedOutput       = false;
        mImpl->receiptAcknowledged          = false;
        mImpl->pendingError                 = ExportError::None;
        mImpl->pendingMessage.clear();
        mImpl->startedAt            = {};
        mImpl->pausedAt             = {};
        mImpl->pausedDuration       = std::chrono::steady_clock::duration::zero();
        mImpl->currentStatus        = {};
        mImpl->currentStatus.state  = ExportState::Preparing;
        mImpl->currentStatus.format = exportFormatForContainer(settings.container);
    }
    if (previousWriter) {
        previousWriter->requestCancel();
        previousWriter->wait();
    }

    auto compiled = ExportPlanCompiler::compile(settings, project);
    if (!compiled) {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->setFailureLocked(compiled.error, std::move(compiled.message));
        return false;
    }
    auto const finalPath      = findAvailableExportPath(compiled.plan->outputPath);
    compiled.plan->outputPath = stagedVideoPath.value_or(finalPath);
    auto const& planned       = compiled.plan->settings;
    bool const  requiresAudio =
        planned.audio || (planned.externalAudio && audio::external::hasPlayableExternalAudio(project.audioTracks));

    auto writer = mImpl->ports.makeWriter ? mImpl->ports.makeWriter(compiled.plan->settings.format) : nullptr;
    if (!writer) {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->setFailureLocked(ExportError::WriterUnavailable, "No export frame writer is available");
        return false;
    }
    if (stagedVideoPath) compiled.plan->settings.outputDirectory = stagedVideoPath->parent_path();
    if (!writer->open(*compiled.plan)) {
        auto const       writerStatus = writer->status();
        std::scoped_lock lock(mImpl->mutex);
        mImpl->setFailureLocked(
            writerStatus.error == ExportError::None ? ExportError::WriterUnavailable : writerStatus.error,
            writerStatus.message.empty() ? "Unable to open the export frame writer" : writerStatus.message
        );
        return false;
    }

    if (stagedVideoPath) compiled.plan->settings.outputDirectory = settings.outputDirectory;
    {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->compiledPlan                     = std::move(compiled.plan);
        mImpl->requiresAudioPostProcess         = requiresAudio;
        mImpl->writer                           = std::move(writer);
        mImpl->startedAt                        = std::chrono::steady_clock::now();
        mImpl->pausedAt                         = {};
        mImpl->pausedDuration                   = std::chrono::steady_clock::duration::zero();
        mImpl->currentStatus.state              = ExportState::Running;
        mImpl->currentStatus.format             = mImpl->compiledPlan->settings.format;
        mImpl->currentStatus.outputPath         = finalPath;
        mImpl->currentStatus.totalFrames        = mImpl->compiledPlan->frameCount;
        mImpl->currentStatus.requestedStartTick = mImpl->compiledPlan->requestedStartTick;
        mImpl->currentStatus.requestedEndTick   = mImpl->compiledPlan->requestedEndTick;
        mImpl->currentStatus.effectiveStartTick = mImpl->compiledPlan->effectiveStartTick;
        mImpl->currentStatus.effectiveEndTick   = mImpl->compiledPlan->effectiveEndTick;
        mImpl->currentStatus.outputWidth        = mImpl->compiledPlan->settings.resolutionX;
        mImpl->currentStatus.outputHeight       = mImpl->compiledPlan->settings.resolutionY;
        mImpl->currentStatus.outputFrameRate    = mImpl->compiledPlan->settings.frameRate;
        mImpl->currentStatus.outputContainer    = mImpl->compiledPlan->settings.container;
        mImpl->currentStatus.outputCodec        = mImpl->compiledPlan->settings.videoCodec;
    }
    return true;
}

FrameWriterSubmitResult ExportCoordinator::trySubmit(visuals::CapturedFrame& frame) {
    std::scoped_lock operationLock(mImpl->operationMutex);
    IFrameWriter*    writer = nullptr;
    bool             invalidTicket{};
    bool             hardCut{};
    bool             muteAudio{};
    {
        std::scoped_lock lock(mImpl->mutex);
        // A pause lands mid-frame; the frame already being captured is still accepted before the driver parks.
        bool const accepting =
            mImpl->currentStatus.state == ExportState::Running || mImpl->currentStatus.state == ExportState::Paused;
        if (!accepting || !mImpl->writer || !mImpl->compiledPlan) {
            return mImpl->currentStatus.state == ExportState::Faulted ? FrameWriterSubmitResult::Failed
                                                                      : FrameWriterSubmitResult::Closed;
        }
        auto const expected = mImpl->compiledPlan->frame(frame.ticket.frameIndex);
        if (!expected || frame.ticket.ptsNumerator != expected->ticket.ptsNumerator
            || frame.ticket.ptsDenominator != expected->ticket.ptsDenominator) {
            mImpl->requestFailureLocked(
                ExportError::InvalidFrame,
                "The captured frame ticket does not match the export plan"
            );
            invalidTicket = true;
        } else {
            hardCut   = expected->hardCut;
            muteAudio = expected->muteAudio;
        }
        writer = mImpl->writer.get();
    }
    if (invalidTicket) {
        writer->requestCancel();
        return FrameWriterSubmitResult::Failed;
    }

    auto const result = writer->trySubmit(frame);
    // Advance the export audio ledger exactly once per accepted frame (warm-up and extra renders never reach here).
    if (result == FrameWriterSubmitResult::Accepted && mImpl->ports.onFrameAccepted)
        mImpl->ports.onFrameAccepted(frame.ticket.frameIndex, hardCut, muteAudio);
    auto const writerStatus = writer->status();
    bool       writerFailed = result == FrameWriterSubmitResult::Failed || writerStatus.error != ExportError::None;
    {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->currentStatus.submittedFrames = writerStatus.submittedFrames;
        mImpl->currentStatus.writtenFrames   = writerStatus.writtenFrames;
        mImpl->currentStatus.latestFramePath = writerStatus.latestFramePath;
        if (writerFailed) {
            mImpl->requestFailureLocked(
                writerStatus.error == ExportError::None ? ExportError::WriteFailed : writerStatus.error,
                writerStatus.message.empty() ? "The export frame writer failed" : writerStatus.message
            );
        }
    }
    if (writerFailed) writer->requestCancel();
    return result;
}

bool ExportCoordinator::finish() {
    std::scoped_lock operationLock(mImpl->operationMutex);
    IFrameWriter*    writer = nullptr;
    bool             frameCountMismatch{};
    {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->refreshWriterStatusLocked();
        if (mImpl->currentStatus.state != ExportState::Running || !mImpl->writer || !mImpl->compiledPlan) return false;
        if (mImpl->currentStatus.submittedFrames != mImpl->compiledPlan->frameCount) {
            mImpl->requestFailureLocked(
                ExportError::FrameCountMismatch,
                "The export ended before all frames were submitted"
            );
            frameCountMismatch = true;
        } else {
            mImpl->currentStatus.state = ExportState::Finalizing;
        }
        writer = mImpl->writer.get();
    }
    if (frameCountMismatch) {
        writer->requestCancel();
        return false;
    }
    return writer->requestFinish();
}

void ExportCoordinator::setDeferCompletionAck(bool defer) noexcept {
    std::scoped_lock lock(mImpl->mutex);
    mImpl->mDeferCompletionAck = defer;
}

bool ExportCoordinator::isWriterReadyForCompletionAck() const noexcept {
    std::scoped_lock lock(mImpl->mutex);
    mImpl->refreshWriterStatusLocked();
    return mImpl->mWriterReadyForCompletionAck;
}

bool ExportCoordinator::hasWriterPublishedOutput() const noexcept {
    std::scoped_lock lock(mImpl->mutex);
    mImpl->refreshWriterStatusLocked();
    return mImpl->mWriterPublishedOutput;
}

bool ExportCoordinator::acknowledgeCompletion(
    std::optional<std::uint64_t>         finalBytesWritten,
    std::optional<std::filesystem::path> finalOutputPath
) {
    std::scoped_lock operationLock(mImpl->operationMutex);
    std::scoped_lock lock(mImpl->mutex);
    if (mImpl->currentStatus.state != ExportState::Finalizing || !mImpl->mWriterReadyForCompletionAck
        || mImpl->pendingError != ExportError::None)
        return false;
    if (finalOutputPath) {
        mImpl->currentStatus.outputPath = *finalOutputPath;
        if (mImpl->compiledPlan) mImpl->compiledPlan->outputPath = std::move(*finalOutputPath);
    }
    mImpl->completeLocked(finalBytesWritten);
    return true;
}

bool ExportCoordinator::failCompletion(ExportError error, std::string message) {
    std::scoped_lock operationLock(mImpl->operationMutex);
    std::scoped_lock lock(mImpl->mutex);
    if (mImpl->currentStatus.state != ExportState::Finalizing || !mImpl->mWriterReadyForCompletionAck
        || mImpl->pendingError != ExportError::None || error == ExportError::None)
        return false;
    mImpl->setFailureLocked(error, std::move(message));
    return true;
}

void ExportCoordinator::fail(ExportError error, std::string message) {
    std::scoped_lock operationLock(mImpl->operationMutex);
    IFrameWriter*    writer = nullptr;
    {
        std::scoped_lock lock(mImpl->mutex);
        if (mImpl->mWriterReadyForCompletionAck || !isExportActive(mImpl->currentStatus.state)) {
            mImpl->setFailureLocked(error, std::move(message));
            return;
        }
        mImpl->requestFailureLocked(error, std::move(message));
        writer = mImpl->writer.get();
    }
    if (writer) writer->requestCancel();
}

void ExportCoordinator::cancel() {
    std::scoped_lock operationLock(mImpl->operationMutex);
    IFrameWriter*    writer = nullptr;
    {
        std::scoped_lock lock(mImpl->mutex);
        if (!isExportActive(mImpl->currentStatus.state) || !mImpl->writer) return;
        if (mImpl->mWriterReadyForCompletionAck) {
            mImpl->setCancelledLocked();
            return;
        }
        if (mImpl->currentStatus.state == ExportState::Cancelling) return;
        mImpl->currentStatus.state   = ExportState::Cancelling;
        mImpl->currentStatus.error   = ExportError::None;
        mImpl->currentStatus.message = "Cancelling export";
        writer                       = mImpl->writer.get();
    }
    writer->requestCancel();
}

bool ExportCoordinator::pause() {
    std::scoped_lock operationLock(mImpl->operationMutex);
    std::scoped_lock lock(mImpl->mutex);
    mImpl->refreshWriterStatusLocked();
    if (!canPauseExport(mImpl->currentStatus.state) || !mImpl->writer) return false;
    mImpl->currentStatus.state = ExportState::Paused;
    mImpl->pausedAt            = std::chrono::steady_clock::now();
    return true;
}

bool ExportCoordinator::resume() {
    std::scoped_lock operationLock(mImpl->operationMutex);
    std::scoped_lock lock(mImpl->mutex);
    mImpl->refreshWriterStatusLocked();
    if (!canResumeExport(mImpl->currentStatus.state)) return false;
    if (mImpl->pausedAt != std::chrono::steady_clock::time_point{}) {
        mImpl->pausedDuration += std::chrono::steady_clock::now() - mImpl->pausedAt;
        mImpl->pausedAt        = {};
    }
    mImpl->currentStatus.state = ExportState::Running;
    return true;
}

bool ExportCoordinator::reset() {
    std::scoped_lock              operationLock(mImpl->operationMutex);
    std::unique_ptr<IFrameWriter> writer;
    bool                          published;
    {
        std::scoped_lock lock(mImpl->mutex);
        writer    = std::move(mImpl->writer);
        published = std::exchange(mImpl->mWriterPublishedOutput, false);
        mImpl->compiledPlan.reset();
        mImpl->requiresAudioPostProcess     = false;
        mImpl->mWriterReadyForCompletionAck = false;
        mImpl->receiptAcknowledged          = false;
        mImpl->pendingError                 = ExportError::None;
        mImpl->pendingMessage.clear();
        mImpl->startedAt      = {};
        mImpl->pausedAt       = {};
        mImpl->pausedDuration = std::chrono::steady_clock::duration::zero();
        mImpl->currentStatus  = {};
    }
    if (writer) {
        writer->requestCancel();
        writer->wait();
        published = published || writer->status().state == FrameWriterState::Completed;
    }
    return published;
}

ExportStatus ExportCoordinator::status() const {
    std::scoped_lock lock(mImpl->mutex);
    mImpl->refreshWriterStatusLocked();
    return mImpl->currentStatus;
}

std::optional<CompiledExportPlan> ExportCoordinator::plan() const {
    std::scoped_lock lock(mImpl->mutex);
    return mImpl->compiledPlan;
}

bool ExportCoordinator::isFormatAvailable(ExportFormat format) const {
    if (format == ExportFormat::PngSequence) return true;
    return mImpl->ports.isFormatAvailable && mImpl->ports.isFormatAvailable(format);
}

} // namespace playback::exporting
