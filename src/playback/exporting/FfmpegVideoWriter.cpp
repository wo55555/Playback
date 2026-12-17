#include "FfmpegVideoWriter.h"

#include "AvVideoSession.h"
#include "EncoderCatalog.h"
#include "EncoderDetection.h"
#include "ExportNaming.h"
#include "FrameWriterUtils.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/media/AvSupport.h"
#include "playback/ports/PlatformHost.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace playback::exporting {

namespace {

bool copyToReservedPart(std::filesystem::path const& scratch, std::filesystem::path const& part) {
    std::error_code ec;
    auto const      expected = std::filesystem::file_size(scratch, ec);
    if (ec || !expected) return false;
    std::ifstream input(scratch, std::ios::binary);
    std::ofstream output(part, std::ios::binary | std::ios::app);
    if (!input || !output) return false;
    std::array<char, 64 * 1024> buffer;
    std::uintmax_t              copied{};
    while (input) {
        input.read(buffer.data(), buffer.size());
        auto const count = input.gcount();
        if (!output.write(buffer.data(), count)) return false;
        copied += static_cast<std::uintmax_t>(count);
    }
    output.flush();
    output.close();
    return input.eof() && !input.bad() && output && copied == expected
        && std::filesystem::file_size(part, ec) == expected && !ec;
}

} // namespace

struct FfmpegVideoWriter::Impl {
    explicit Impl(uint32_t queueCapacity) : capacity(std::max<uint32_t>(1, queueCapacity)) {}

    ~Impl() {
        requestCancel();
        wait();
    }

    // Normalized frames are output-sized, so depth here is cheap compared to the submit queue.
    static constexpr uint32_t EncodeCapacity = 24;

    uint32_t                capacity;
    mutable std::mutex      mutex;
    std::condition_variable changed;
    struct QueuedFrame {
        visuals::CapturedFrame frame;
    };
    std::deque<QueuedFrame> queue;
    std::deque<QueuedFrame> encodeQueue;
    bool                    normalizeFinished{};
    std::filesystem::path   mFinalPath;
    std::filesystem::path   mScratchPath;
    bool                    mOwnsScratch{};
    FrameWriterState        state{FrameWriterState::Idle};
    uint64_t                submitted{};
    uint64_t                written{};
    uint64_t                nextFrameIndex{};
    uint32_t                frameWidth{};
    uint32_t                frameHeight{};
    uint32_t                targetWidth{};
    uint32_t                targetHeight{};
    bool                    requireAlpha{};
    uint32_t                sourceWidth{};
    uint32_t                sourceHeight{};
    FrameRate               frameRate{60, 1};
    VideoEncoderPlan        encoderPlan;
    ExportError             error{ExportError::None};
    std::string             message;
    std::thread             worker;
    std::thread             normalizer;
    // Starved microseconds tell which stage is the bottleneck; instantaneous depth alone cannot.
    uint64_t normalizeStarvedMicros{};
    uint64_t normalizeBlockedMicros{};
    uint64_t encodeStarvedMicros{};
    uint64_t normalizeDepthSum{};
    uint64_t encodeDepthSum{};
    uint64_t normalizeDepthPeak{};
    uint64_t encodeDepthPeak{};
    uint64_t depthSamples{};

    void recycleQueuesLocked() {
        for (auto& item : queue) visuals::framePixelBufferPool().release(std::move(item.frame.pixels));
        for (auto& item : encodeQueue) visuals::framePixelBufferPool().release(std::move(item.frame.pixels));
        queue.clear();
        encodeQueue.clear();
    }

    void setFailureLocked(ExportError failure, std::string text) {
        if (error == ExportError::None) {
            error   = failure;
            message = std::move(text);
        }
        recycleQueuesLocked();
        state = FrameWriterState::Cancelling;
        changed.notify_all();
    }

    void requestCancel() {
        bool     requested{};
        uint64_t submittedCopy{};
        uint64_t writtenCopy{};
        {
            std::scoped_lock lock(mutex);
            if (state == FrameWriterState::Running || state == FrameWriterState::Finishing) {
                state = FrameWriterState::Cancelling;
                recycleQueuesLocked();
                changed.notify_all();
                requested     = true;
                submittedCopy = submitted;
                writtenCopy   = written;
            }
        }
        if (requested) {
            ports::logDebug(
                "FFmpeg video writer cancellation requested ({} submitted, {} written)",
                submittedCopy,
                writtenCopy
            );
        }
    }

    void wait() {
        if (normalizer.joinable()) normalizer.join();
        if (worker.joinable()) worker.join();
    }

    void cleanupScratch() {
        std::error_code ec;
        if (std::exchange(mOwnsScratch, false)) std::filesystem::remove(mScratchPath, ec);
    }

    void publishVideo() {
        namespace fs = std::filesystem;
        std::unique_lock lock(mutex);
        if (state != FrameWriterState::Finishing) return;

        std::error_code ec;
        fs::create_hard_link(mScratchPath, mFinalPath, ec);
        if (!ec) {
            state = FrameWriterState::Completed;
            return;
        }
        if (ec == std::errc::file_exists || fs::exists(fs::symlink_status(mFinalPath, ec))) {
            setFailureLocked(ExportError::OutputExists, "The video export output already exists");
            return;
        }

        // Only the private copy can be slow. Cancellation can win until the final link/rename.
        lock.unlock();
        auto const part   = reserveUniqueScratchPath(mFinalPath.parent_path() / ".playback_part_", "copy", ".tmp");
        bool const copied = part && copyToReservedPart(mScratchPath, *part);
        lock.lock();
        bool renamed{};
        if (state == FrameWriterState::Finishing) {
            if (!copied) {
                setFailureLocked(ExportError::WriteFailed, "Unable to stage the encoded video file");
            } else {
                fs::create_hard_link(*part, mFinalPath, ec);
                if (ec && ec != std::errc::file_exists) {
                    auto const type = fs::symlink_status(mFinalPath, ec).type();
                    if (type == fs::file_type::not_found) {
                        fs::rename(*part, mFinalPath, ec);
                        renamed = !ec;
                    } else if (!ec) {
                        ec = std::make_error_code(std::errc::file_exists);
                    }
                }
                if (!ec) {
                    state = FrameWriterState::Completed;
                } else if (ec == std::errc::file_exists) {
                    setFailureLocked(ExportError::OutputExists, "The video export output already exists");
                } else {
                    setFailureLocked(ExportError::WriteFailed, "Unable to commit the encoded video file");
                }
            }
        }
        lock.unlock();
        if (part && !renamed) fs::remove(*part, ec);
    }

    // Downsampling a supersampled frame costs more than the encode write, so it runs ahead of the encoder.
    void normalizeLoop() {
        while (true) {
            QueuedFrame item;
            {
                std::unique_lock lock(mutex);
                auto const       waitStart = std::chrono::steady_clock::now();
                bool             blocked{};
                changed.wait(lock, [this, &blocked] {
                    if (state != FrameWriterState::Running && state != FrameWriterState::Finishing) return true;
                    if (encodeQueue.size() >= EncodeCapacity) {
                        blocked = true;
                        return false;
                    }
                    return !queue.empty() || state == FrameWriterState::Finishing;
                });
                auto const waited = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - waitStart)
                        .count()
                );
                // Blocked means the encoder is behind; starved means no capture has arrived yet.
                if (blocked) {
                    normalizeBlockedMicros += waited;
                } else {
                    normalizeStarvedMicros += waited;
                }
                if (state != FrameWriterState::Running && state != FrameWriterState::Finishing) break;
                if (queue.empty()) break;
                item = std::move(queue.front());
                queue.pop_front();
                changed.notify_all();
            }

            bool const normalized = detail::normalizeFrame(item.frame, targetWidth, targetHeight);
            if (!normalized) {
                std::scoped_lock lock(mutex);
                visuals::framePixelBufferPool().release(std::move(item.frame.pixels));
                if (state != FrameWriterState::Cancelling) {
                    setFailureLocked(
                        ExportError::InvalidFrame,
                        "The captured frame could not be normalized to the export resolution"
                    );
                }
                break;
            }
            if (requireAlpha && !item.frame.alphaKeyed) {
                std::scoped_lock lock(mutex);
                visuals::framePixelBufferPool().release(std::move(item.frame.pixels));
                if (state != FrameWriterState::Cancelling) {
                    setFailureLocked(
                        ExportError::InvalidFrame,
                        "Transparent background was requested but the captured frame has no alpha; the export was "
                        "stopped"
                    );
                }
                break;
            }

            {
                std::scoped_lock lock(mutex);
                if (state == FrameWriterState::Cancelling) {
                    visuals::framePixelBufferPool().release(std::move(item.frame.pixels));
                    break;
                }
                encodeQueue.emplace_back(std::move(item));
                changed.notify_all();
            }
        }

        std::scoped_lock lock(mutex);
        normalizeFinished = true;
        changed.notify_all();
    }

    void workerLoop() {
        AvVideoSession       session;
        std::vector<uint8_t> rgba;
        while (true) {
            visuals::CapturedFrame item;
            {
                std::unique_lock lock(mutex);
                auto const       waitStart = std::chrono::steady_clock::now();
                changed.wait(lock, [this] {
                    return !encodeQueue.empty() || normalizeFinished || state == FrameWriterState::Cancelling;
                });
                encodeStarvedMicros += static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - waitStart)
                        .count()
                );
                if (state == FrameWriterState::Cancelling) {
                    recycleQueuesLocked();
                    break;
                }
                if (encodeQueue.empty()) {
                    if (normalizeFinished) break;
                    continue;
                }
                item = std::move(encodeQueue.front().frame);
                encodeQueue.pop_front();
                // Sampled where both depths are known under one lock, so the two levels stay comparable.
                normalizeDepthSum  += queue.size();
                encodeDepthSum     += encodeQueue.size();
                normalizeDepthPeak  = std::max<uint64_t>(normalizeDepthPeak, queue.size());
                encodeDepthPeak     = std::max<uint64_t>(encodeDepthPeak, encodeQueue.size());
                ++depthSamples;
                changed.notify_all();
            }

            if (!session.isOpen()) {
                AvVideoSessionConfig sessionConfig;
                sessionConfig.outputPath = mScratchPath;
                sessionConfig.width      = item.width;
                sessionConfig.height     = item.height;
                sessionConfig.frameRate  = frameRate;
                sessionConfig.plan       = encoderPlan;

                std::string openError;
                if (!session.open(sessionConfig, openError)) {
                    std::scoped_lock lock(mutex);
                    visuals::framePixelBufferPool().release(std::move(item.pixels));
                    if (state != FrameWriterState::Cancelling) {
                        setFailureLocked(
                            ExportError::WriterUnavailable,
                            openError.empty() ? "Unable to open in-process video encoder session" : std::move(openError)
                        );
                    }
                    break;
                }
            }

            // Normalization already produced tightly packed RGBA, so the extra staging copy is skipped.
            size_t const   packedRowPitch = static_cast<size_t>(item.width) * 4;
            uint8_t const* frameBytes     = nullptr;
            uint32_t       frameRowPitch  = 0;
            if (item.pixelFormat == visuals::FramePixelFormat::Rgba8 && item.rowPitch == packedRowPitch) {
                frameBytes    = reinterpret_cast<uint8_t const*>(item.pixels.data());
                frameRowPitch = item.rowPitch;
            } else {
                detail::copyPackedRgba(item, rgba);
                frameBytes    = rgba.data();
                frameRowPitch = item.width * 4u;
            }

            std::string writeError;
            bool const  encoded = session.writeRgbaFrame(frameBytes, frameRowPitch, writeError);
            {
                std::scoped_lock lock(mutex);
                visuals::framePixelBufferPool().release(std::move(item.pixels));
                if (!encoded) {
                    if (state != FrameWriterState::Cancelling) {
                        setFailureLocked(
                            ExportError::WriteFailed,
                            writeError.empty() ? "Failed to encode video frame" : std::move(writeError)
                        );
                    }
                    break;
                }
                ++written;
                changed.notify_all();
                if (state == FrameWriterState::Cancelling) break;
            }
        }

        bool finishing{};
        {
            std::scoped_lock lock(mutex);
            finishing = state == FrameWriterState::Finishing;
        }

        if (finishing && session.isOpen()) {
            std::string finishError;
            if (!session.finish(finishError)) {
                std::scoped_lock lock(mutex);
                if (state != FrameWriterState::Cancelling) {
                    setFailureLocked(
                        ExportError::WriteFailed,
                        finishError.empty() ? "FFmpeg failed to finalize the video" : std::move(finishError)
                    );
                }
            } else {
                publishVideo();
            }
        } else {
            session.abort();
        }
        cleanupScratch();

        {
            std::scoped_lock lock(mutex);
            if (state != FrameWriterState::Completed) {
                state = error == ExportError::None ? FrameWriterState::Cancelled : FrameWriterState::Faulted;
            }
            auto const samples = std::max<uint64_t>(1, depthSamples);
            ports::logDebug(
                "Export writer stage profile: frames={}, submitQueue(cap={}, avg={:.2f}, peak={}), "
                "encodeQueue(cap={}, avg={:.2f}, peak={}), normalizeStarvedMs={}, normalizeBlockedMs={}, "
                "encodeStarvedMs={}",
                written,
                capacity,
                static_cast<double>(normalizeDepthSum) / static_cast<double>(samples),
                normalizeDepthPeak,
                EncodeCapacity,
                static_cast<double>(encodeDepthSum) / static_cast<double>(samples),
                encodeDepthPeak,
                normalizeStarvedMicros / 1000,
                normalizeBlockedMicros / 1000,
                encodeStarvedMicros / 1000
            );
            changed.notify_all();
        }
    }

    void resetForOpen(CompiledExportPlan const& plan) {
        std::scoped_lock lock(mutex);
        mFinalPath = plan.outputPath;
        mScratchPath.clear();
        frameRate    = plan.settings.frameRate;
        encoderPlan  = {};
        targetWidth  = plan.settings.resolutionX;
        targetHeight = plan.settings.resolutionY;
        requireAlpha =
            plan.settings.transparentBackground && supportsAlpha(plan.settings.container, plan.settings.videoCodec);
        state     = FrameWriterState::Idle;
        submitted = written = nextFrameIndex = 0;
        frameWidth = frameHeight = 0;
        sourceWidth = sourceHeight = 0;
        error                      = ExportError::None;
        message.clear();
        normalizeFinished      = false;
        normalizeStarvedMicros = normalizeBlockedMicros = encodeStarvedMicros = 0;
        normalizeDepthSum = encodeDepthSum = normalizeDepthPeak = encodeDepthPeak = depthSamples = 0;
        recycleQueuesLocked();
    }
};

FfmpegVideoWriter::FfmpegVideoWriter(uint32_t capacity) : mImpl(std::make_unique<Impl>(capacity)) {}

FfmpegVideoWriter::~FfmpegVideoWriter() = default;

bool FfmpegVideoWriter::isAvailable() {
    return !resolveEncoder(ExportVideoCodec::H264, ExportEncoderBackend::Auto, encoderCapabilitiesOrSoftware()).empty();
}

bool FfmpegVideoWriter::open(CompiledExportPlan const& plan) {
    mImpl->requestCancel();
    mImpl->wait();
    mImpl->resetForOpen(plan);

    bool const alpha =
        plan.settings.transparentBackground && supportsAlpha(plan.settings.container, plan.settings.videoCodec);
    auto const caps        = detectedEncoderCapabilities().value_or(encoderCapabilitiesOrSoftware());
    auto const encoderName = resolveEncoder(plan.settings.videoCodec, plan.settings.encoder, caps, alpha);
    if (encoderName.empty() || !media::hasAvEncoder(encoderName)) {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->error   = ExportError::WriterUnavailable;
        mImpl->message = encoderName.empty()
                           ? "No usable video encoder is available for the chosen export settings"
                           : "The selected video encoder is unavailable in libavcodec: " + encoderName;
        mImpl->state   = FrameWriterState::Faulted;
        return false;
    }
    mImpl->encoderPlan = buildVideoEncoderPlan(plan.settings, encoderName);

    auto const      parent = mImpl->mFinalPath.parent_path();
    std::error_code ec;
    if (!parent.empty() && !std::filesystem::create_directories(parent, ec) && ec) {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->error   = ExportError::DirectoryCreateFailed;
        mImpl->message = "Unable to create the video export directory";
        mImpl->state   = FrameWriterState::Faulted;
        return false;
    }
    if (std::filesystem::symlink_status(mImpl->mFinalPath, ec).type() != std::filesystem::file_type::not_found) {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->error   = ec ? ExportError::InvalidOutputPath : ExportError::OutputExists;
        mImpl->message = ec ? "Unable to inspect the video output path" : "The video export output already exists";
        mImpl->state   = FrameWriterState::Faulted;
        return false;
    }
    std::string scratchError;
    auto        scratch = reserveUniqueScratchPath(
        mImpl->mFinalPath,
        "part",
        core::util::pathToUtf8(mImpl->mFinalPath.extension()),
        &scratchError
    );
    if (!scratch) {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->error   = ExportError::WriteFailed;
        mImpl->message = std::move(scratchError);
        mImpl->state   = FrameWriterState::Faulted;
        return false;
    }
    {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->mScratchPath = std::move(*scratch);
        mImpl->mOwnsScratch = true;
        mImpl->state        = FrameWriterState::Running;
    }
    ports::logDebug(
        "In-process FFmpeg video writer opened: encoder={}, muxer={}, output={}",
        mImpl->encoderPlan.encoderName,
        mImpl->encoderPlan.muxerName,
        core::util::pathToUtf8(mImpl->mFinalPath)
    );
    mImpl->worker     = std::thread([impl = mImpl.get()] { impl->workerLoop(); });
    mImpl->normalizer = std::thread([impl = mImpl.get()] { impl->normalizeLoop(); });
    return true;
}

FrameWriterSubmitResult FfmpegVideoWriter::trySubmit(visuals::CapturedFrame& frame) {
    std::scoped_lock lock(mImpl->mutex);
    if (mImpl->error != ExportError::None) return FrameWriterSubmitResult::Failed;
    if (mImpl->state != FrameWriterState::Running) return FrameWriterSubmitResult::Closed;
    if (!detail::validateFrame(frame)) {
        mImpl->setFailureLocked(ExportError::InvalidFrame, "The captured frame has invalid dimensions or pixels");
        return FrameWriterSubmitResult::Failed;
    }
    if (frame.ticket.frameIndex != mImpl->nextFrameIndex) {
        mImpl->setFailureLocked(ExportError::FrameOutOfOrder, "Captured frames were submitted out of order");
        return FrameWriterSubmitResult::Failed;
    }
    // The worker normalizes to the target resolution, so the encoder size comes from the plan, not the capture.
    if (mImpl->frameWidth == 0) {
        mImpl->frameWidth   = mImpl->targetWidth != 0 ? mImpl->targetWidth : frame.width;
        mImpl->frameHeight  = mImpl->targetHeight != 0 ? mImpl->targetHeight : frame.height;
        mImpl->sourceWidth  = frame.width;
        mImpl->sourceHeight = frame.height;
    } else if (frame.width != mImpl->sourceWidth || frame.height != mImpl->sourceHeight) {
        ports::logError(
            "FFmpeg export frame dimensions changed (frame={}, expected={}x{}, actual={}x{}, rowPitch={}, format={}, "
            "source={}x{}, samples={}, resource=0x{:X})",
            frame.ticket.frameIndex,
            mImpl->frameWidth,
            mImpl->frameHeight,
            frame.width,
            frame.height,
            frame.rowPitch,
            static_cast<int>(frame.pixelFormat),
            frame.submission.width,
            frame.submission.height,
            frame.submission.sampleCount,
            reinterpret_cast<uintptr_t>(frame.submission.exportResource)
        );
        mImpl->setFailureLocked(ExportError::InvalidFrame, "Captured frame dimensions changed during export");
        return FrameWriterSubmitResult::Failed;
    }
    if (mImpl->queue.size() >= mImpl->capacity) return FrameWriterSubmitResult::Backpressured;
    mImpl->queue.push_back({std::move(frame)});
    ++mImpl->nextFrameIndex;
    ++mImpl->submitted;
    mImpl->changed.notify_all();
    return FrameWriterSubmitResult::Accepted;
}

bool FfmpegVideoWriter::requestFinish() {
    std::scoped_lock lock(mImpl->mutex);
    if (mImpl->state == FrameWriterState::Finishing) return true;
    if (mImpl->state != FrameWriterState::Running) return false;
    mImpl->state = FrameWriterState::Finishing;
    mImpl->changed.notify_all();
    return true;
}

void FfmpegVideoWriter::requestCancel() { mImpl->requestCancel(); }

void FfmpegVideoWriter::wait() { mImpl->wait(); }

FrameWriterStatus FfmpegVideoWriter::status() const {
    std::scoped_lock lock(mImpl->mutex);
    return FrameWriterStatus{mImpl->state, mImpl->submitted, mImpl->written, mImpl->error, mImpl->message, {}};
}

} // namespace playback::exporting
