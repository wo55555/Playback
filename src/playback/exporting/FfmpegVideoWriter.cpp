#include "FfmpegVideoWriter.h"

#include "AvVideoSession.h"
#include "EncoderCatalog.h"
#include "EncoderDetection.h"
#include "FrameWriterUtils.h"
#include "playback/utils/PathUtf8.h"
#include "playback/media/AvSupport.h"
#include "playback/io/FilePublication.h"
#include "playback/utils/Log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace playback::exporting {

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
    std::deque<QueuedFrame>                            queue;
    std::deque<QueuedFrame>                            encodeQueue;
    bool                                               normalizeFinished{};
    std::filesystem::path                              mFinalPath;
    std::filesystem::path                              mScratchPath;
    std::unique_ptr<std::FILE, decltype(&std::fclose)> mScratchFile{nullptr, &std::fclose};
    FrameWriterState                                   state{FrameWriterState::Idle};
    uint64_t                                           submitted{};
    uint64_t                                           written{};
    uint64_t                                           nextFrameIndex{};
    uint32_t                                           frameWidth{};
    uint32_t                                           frameHeight{};
    uint32_t                                           targetWidth{};
    uint32_t                                           targetHeight{};
    bool                                               requireAlpha{};
    uint32_t                                           sourceWidth{};
    uint32_t                                           sourceHeight{};
    FrameRate                                          frameRate{60, 1};
    VideoEncoderPlan                                   encoderPlan;
    VideoEncoderPlan                                   softwareFallback;
    ExportError                                        error{ExportError::None};
    std::string                                        message;
    std::thread                                        worker;
    std::thread                                        normalizer;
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
        if (state != FrameWriterState::Running && state != FrameWriterState::Finishing) return;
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
            log::debug(
                game::activeContext(),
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

    bool openScratch(std::error_code& ec) {
        if (mFinalPath.native().find(std::filesystem::path::value_type{}) != std::filesystem::path::string_type::npos) {
            ec = std::make_error_code(std::errc::invalid_argument);
            return false;
        }
        static std::atomic<uint64_t> sequence{};
        auto const                   token = std::chrono::steady_clock::now().time_since_epoch().count();
        auto const                   base  = mFinalPath.parent_path() / mFinalPath.stem();
        for (int attempt = 0; attempt < 64; ++attempt) {
            auto const id         = sequence.fetch_add(1, std::memory_order_relaxed);
            auto       candidate  = base;
            candidate            += ".part." + std::to_string(token) + "-" + std::to_string(id);
            candidate            += mFinalPath.extension();
            mScratchFile.reset(io::openExclusiveBinaryFile(candidate, ec));
            if (mScratchFile) {
                mScratchPath = std::move(candidate);
                return true;
            }
            if (ec != std::errc::file_exists) break;
        }
        return false;
    }

    void cleanupScratch() {
        mScratchFile.reset(); // Cancellation before the first frame leaves ownership here.
        std::error_code ec;
        if (!mScratchPath.empty()) std::filesystem::remove(mScratchPath, ec);
        mScratchPath.clear();
    }

    void publishVideo() {
        std::scoped_lock lock(mutex);
        if (state != FrameWriterState::Finishing) return;

        std::error_code ec;
        if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(mScratchPath, ec))) {
            setFailureLocked(ExportError::WriteFailed, "The encoded video scratch file is missing or invalid");
        } else if (io::publishFileNoReplace(mScratchPath, mFinalPath, ec)) {
            state = FrameWriterState::Completed;
            // Publication consumes the source. Don't unlink a new occupant of the old name.
            mScratchPath.clear();
        } else if (ec == std::errc::file_exists) {
            setFailureLocked(ExportError::OutputExists, "The video export output already exists");
        } else {
            setFailureLocked(ExportError::WriteFailed, "Unable to commit the encoded video file");
        }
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

            bool const       normalized = detail::normalizeFrame(item.frame, targetWidth, targetHeight);
            std::scoped_lock lock(mutex);
            // Cancellation can finish on the encoder thread while normalization runs outside the lock.
            if (state != FrameWriterState::Running && state != FrameWriterState::Finishing) {
                visuals::framePixelBufferPool().release(std::move(item.frame.pixels));
                break;
            }
            if (!normalized) {
                visuals::framePixelBufferPool().release(std::move(item.frame.pixels));
                setFailureLocked(
                    ExportError::InvalidFrame,
                    "The captured frame could not be normalized to the export resolution"
                );
                break;
            }
            if (requireAlpha && !item.frame.alphaKeyed) {
                visuals::framePixelBufferPool().release(std::move(item.frame.pixels));
                setFailureLocked(
                    ExportError::InvalidFrame,
                    "Transparent background was requested but the captured frame has no alpha; the export was stopped"
                );
                break;
            }
            encodeQueue.emplace_back(std::move(item));
            changed.notify_all();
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
                sessionConfig.exclusiveOutputFile = mScratchFile.release();
                bool opened = session.open(sessionConfig, openError);
                if (!opened && !softwareFallback.encoderName.empty()) {
                    log::warn(
                        game::activeContext(),
                        "Auto-selected hardware encoder {} failed to open ({}); retrying with software encoder {}",
                        encoderPlan.encoderName,
                        openError,
                        softwareFallback.encoderName
                    );
                    // Each open consumes its file handle and may have written a partial header.
                    session.abort();
                    cleanupScratch();
                    std::error_code ec;
                    if (openScratch(ec)) {
                        sessionConfig.outputPath          = mScratchPath;
                        sessionConfig.exclusiveOutputFile = mScratchFile.release();
                        sessionConfig.plan                = std::move(softwareFallback);
                        opened                            = session.open(sessionConfig, openError);
                    } else {
                        openError = "Cannot reserve video scratch file for software retry: " + ec.message();
                    }
                }
                if (!opened) {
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
            log::debug(
                game::activeContext(),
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
        frameRate        = plan.settings.frameRate;
        encoderPlan      = {};
        softwareFallback = {};
        targetWidth      = plan.settings.resolutionX;
        targetHeight     = plan.settings.resolutionY;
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
    if (plan.settings.encoder == ExportEncoderBackend::Auto
        && backendOfEncoder(encoderName) != ExportEncoderBackend::Software) {
        auto const software = encoderNameFor(plan.settings.videoCodec, ExportEncoderBackend::Software);
        if (*software) mImpl->softwareFallback = buildVideoEncoderPlan(plan.settings, software);
    }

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
    if (!mImpl->openScratch(ec)) {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->error   = ExportError::WriteFailed;
        mImpl->message = "Cannot reserve video scratch file: " + ec.message();
        mImpl->state   = FrameWriterState::Faulted;
        return false;
    }
    {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->state = FrameWriterState::Running;
    }
    log::debug(
        game::activeContext(),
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
        log::error(
            game::activeContext(),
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
