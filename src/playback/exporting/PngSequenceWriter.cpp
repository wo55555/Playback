#include "PngSequenceWriter.h"

#include "EncoderCatalog.h"
#include "FrameWriterUtils.h"
#include "playback/ports/ImageCodec.h"
#include "playback/ports/PlatformHost.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

namespace playback::exporting {

namespace {

[[nodiscard]] std::filesystem::path framePath(std::filesystem::path const& directory, uint64_t frameIndex) {
    std::ostringstream name;
    name << "frame_" << std::setfill('0') << std::setw(6) << frameIndex << ".png";
    return directory / name.str();
}

std::filesystem::path createStageDirectory(std::filesystem::path const& output) {
    auto const      parent = output.parent_path();
    std::error_code ec;
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    if (ec) return {};
    auto const token = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 64; ++attempt) {
        auto candidate = parent / (".playback_png_stage_" + std::to_string(token) + "-" + std::to_string(attempt));
        if (candidate == output) continue;
        if (std::filesystem::create_directory(candidate, ec)) return candidate;
        if (ec && ec != std::errc::file_exists) break;
    }
    return {};
}

} // namespace

struct PngSequenceWriter::Impl {
    explicit Impl(uint32_t queueCapacity) : capacity(std::max<uint32_t>(1, queueCapacity)) {}

    ~Impl() {
        requestCancel();
        wait();
    }

    struct QueuedFrame {
        visuals::CapturedFrame frame;
        uint64_t               index{};
    };

    uint32_t                capacity;
    mutable std::mutex      mutex;
    std::condition_variable changed;
    std::deque<QueuedFrame> queue;
    std::filesystem::path   directory;
    FrameWriterState        state{FrameWriterState::Idle};
    bool                    outputExisted{};
    std::filesystem::path   mStageDir;
    uint64_t                submitted{};
    uint64_t                written{};
    uint64_t                nextFrameIndex{};
    uint32_t                frameWidth{};
    uint32_t                frameHeight{};
    uint32_t                targetWidth{};
    uint32_t                targetHeight{};
    bool                    requireAlpha{};
    ExportError             error{ExportError::None};
    std::string             message;
    std::filesystem::path   latestFramePath;
    std::thread             worker;

    // Exclusively claimed names, including partial writes and frames finished during cancellation.
    std::deque<std::filesystem::path> stagedNames;

    void requestCancel() {
        std::scoped_lock lock(mutex);
        if (state == FrameWriterState::Running || state == FrameWriterState::Finishing) {
            state = FrameWriterState::Cancelling;
            queue.clear();
            changed.notify_all();
        }
    }

    void wait() {
        if (worker.joinable()) worker.join();
    }

    void setFailureLocked(ExportError failure, std::string text) {
        if (error == ExportError::None) {
            error   = failure;
            message = std::move(text);
        }
        queue.clear();
        state = FrameWriterState::Cancelling;
    }

    void cleanupStage() {
        namespace fs = std::filesystem;
        std::error_code ec;
        for (auto const& name : stagedNames) {
            if (fs::symlink_status(mStageDir, ec).type() != fs::file_type::directory) break;
            auto const file = mStageDir / name;
            if (fs::symlink_status(file, ec).type() == fs::file_type::regular) fs::remove(file, ec);
        }
        if (fs::symlink_status(mStageDir, ec).type() == fs::file_type::directory) fs::remove(mStageDir, ec);
        stagedNames.clear();
        mStageDir.clear();
    }

    ExportError publishLocked() {
        namespace fs = std::filesystem;
        std::error_code ec;
        if (!fs::is_directory(fs::symlink_status(mStageDir, ec))) return ExportError::WriteFailed;
        if (!outputExisted) {
            if (!ports::publishDirectoryNoReplace(mStageDir, directory, ec)) {
                return ec == std::errc::file_exists ? ExportError::OutputExists : ExportError::WriteFailed;
            }
            stagedNames.clear();
        } else {
            if (!fs::is_directory(fs::symlink_status(directory, ec))) return ExportError::InvalidOutputPath;
            if (!fs::is_empty(directory, ec)) return ec ? ExportError::WriteFailed : ExportError::OutputExists;
            // Preserve the caller's directory. Never roll back a frame once its name is public.
            while (!stagedNames.empty()) {
                auto const src = mStageDir / stagedNames.front();
                auto const dst = directory / stagedNames.front();
                if (!fs::is_directory(fs::symlink_status(directory, ec))) return ExportError::InvalidOutputPath;
                if (!fs::is_directory(fs::symlink_status(mStageDir, ec))
                    || !fs::is_regular_file(fs::symlink_status(src, ec))) {
                    return ExportError::WriteFailed;
                }
                if (!ports::publishFileNoReplace(src, dst, ec)) {
                    return ec == std::errc::file_exists ? ExportError::OutputExists : ExportError::WriteFailed;
                }
                stagedNames.pop_front();
            }
            if (!fs::is_directory(fs::symlink_status(mStageDir, ec))) return ExportError::WriteFailed;
            fs::remove(mStageDir, ec);
            if (ec) return ExportError::WriteFailed;
        }
        mStageDir.clear();
        if (written) latestFramePath = framePath(directory, written - 1);
        return ExportError::None;
    }

    void workerLoop() {
        std::vector<uint8_t> rgba;
        std::vector<uint8_t> pngBytes;
        while (true) {
            QueuedFrame item;
            {
                std::unique_lock lock(mutex);
                changed.wait(lock, [this] {
                    return !queue.empty() || state == FrameWriterState::Finishing
                        || state == FrameWriterState::Cancelling;
                });
                if (state == FrameWriterState::Cancelling) {
                    queue.clear();
                    break;
                }
                if (queue.empty()) {
                    auto const result = publishLocked();
                    if (result != ExportError::None) {
                        setFailureLocked(result, "Unable to publish the PNG export sequence");
                        break;
                    }
                    state = FrameWriterState::Completed;
                    changed.notify_all();
                    return;
                }
                item = std::move(queue.front());
                queue.pop_front();
                changed.notify_all();
            }

            if (!detail::normalizeFrame(item.frame, targetWidth, targetHeight)) {
                std::scoped_lock lock(mutex);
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
                if (state != FrameWriterState::Cancelling) {
                    setFailureLocked(
                        ExportError::InvalidFrame,
                        "Transparent background was requested but the captured frame has no alpha; the export was "
                        "stopped"
                    );
                }
                break;
            }
            detail::copyPackedRgba(item.frame, rgba);
            auto const      output = framePath(mStageDir, item.index);
            std::error_code ec;
            bool            wroteFrame{};
            if (std::filesystem::is_directory(std::filesystem::symlink_status(mStageDir, ec))) {
                if (auto* file = ports::openExclusiveBinaryFile(output, ec)) {
                    std::unique_ptr<std::FILE, decltype(&std::fclose)> guard(file, &std::fclose);
                    stagedNames.push_back(output.filename());
                    pngBytes.clear();
                    auto* codec = ports::tryImageCodec();
                    try {
                        wroteFrame = codec
                                  && codec->encodeRgbaPngToBytes(
                                      item.frame.width,
                                      item.frame.height,
                                      rgba.data(),
                                      item.frame.width * 4,
                                      pngBytes,
                                      requireAlpha
                                  );
                    } catch (...) {
                        wroteFrame = false;
                    }
                    wroteFrame = wroteFrame && !pngBytes.empty()
                              && std::fwrite(pngBytes.data(), 1, pngBytes.size(), file) == pngBytes.size()
                              && std::fflush(file) == 0 && !std::ferror(file);
                    if (std::fclose(guard.release()) != 0) wroteFrame = false;
                }
            }
            bool const encoded = wroteFrame;

            std::scoped_lock lock(mutex);
            if (state == FrameWriterState::Cancelling) break;
            if (!encoded) {
                setFailureLocked(ExportError::WriteFailed, "Unable to write a PNG export frame");
                break;
            }
            ++written;
            changed.notify_all();
        }

        cleanupStage();

        {
            std::scoped_lock lock(mutex);
            latestFramePath.clear();
            state = error == ExportError::None ? FrameWriterState::Cancelled : FrameWriterState::Faulted;
            changed.notify_all();
        }
    }

    void resetForOpen() {
        std::scoped_lock lock(mutex);
        directory.clear();
        state         = FrameWriterState::Idle;
        outputExisted = false;
        submitted = written = nextFrameIndex = 0;
        frameWidth = frameHeight = 0;
        error                    = ExportError::None;
        message.clear();
        latestFramePath.clear();
        queue.clear();
    }
};

PngSequenceWriter::PngSequenceWriter(uint32_t capacity) : mImpl(std::make_unique<Impl>(capacity)) {}

PngSequenceWriter::~PngSequenceWriter() = default;

bool PngSequenceWriter::open(CompiledExportPlan const& plan) {
    mImpl->requestCancel();
    mImpl->wait();
    mImpl->resetForOpen();

    {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->directory = plan.outputPath;
        if (!mImpl->directory.has_filename()) mImpl->directory = mImpl->directory.parent_path();
        mImpl->targetWidth  = plan.settings.resolutionX;
        mImpl->targetHeight = plan.settings.resolutionY;
        mImpl->requireAlpha =
            plan.settings.transparentBackground && supportsAlpha(plan.settings.container, plan.settings.videoCodec);
    }

    std::error_code ec;
    auto const      type = std::filesystem::symlink_status(mImpl->directory, ec).type();
    if (mImpl->directory.empty() || (ec && type != std::filesystem::file_type::not_found)) {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->setFailureLocked(ExportError::InvalidOutputPath, "Unable to inspect the export output path");
        return false;
    }
    if (type != std::filesystem::file_type::not_found) {
        if (type != std::filesystem::file_type::directory) {
            std::scoped_lock lock(mImpl->mutex);
            mImpl->setFailureLocked(ExportError::InvalidOutputPath, "The export output path is not a directory");
            return false;
        }
        auto const entry = std::filesystem::directory_iterator(mImpl->directory, ec);
        if (ec || entry != std::filesystem::directory_iterator{}) {
            std::scoped_lock lock(mImpl->mutex);
            mImpl->setFailureLocked(ExportError::OutputExists, "The export output directory is not empty");
            return false;
        }
    }
    auto stage = createStageDirectory(mImpl->directory);
    if (stage.empty()) {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->setFailureLocked(ExportError::DirectoryCreateFailed, "Unable to create the PNG staging directory");
        return false;
    }

    {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->outputExisted = type == std::filesystem::file_type::directory;
        mImpl->mStageDir     = std::move(stage);
        mImpl->state         = FrameWriterState::Running;
    }
    mImpl->worker = std::thread([impl = mImpl.get()] { impl->workerLoop(); });
    return true;
}

FrameWriterSubmitResult PngSequenceWriter::trySubmit(visuals::CapturedFrame& frame) {
    std::scoped_lock lock(mImpl->mutex);
    if (mImpl->error != ExportError::None) return FrameWriterSubmitResult::Failed;
    if (mImpl->state != FrameWriterState::Running) return FrameWriterSubmitResult::Closed;
    if (!detail::validateFrame(frame)) {
        mImpl->setFailureLocked(ExportError::InvalidFrame, "The captured frame has invalid dimensions or pixels");
        mImpl->changed.notify_all();
        return FrameWriterSubmitResult::Failed;
    }
    if (frame.ticket.frameIndex != mImpl->nextFrameIndex) {
        mImpl->setFailureLocked(ExportError::FrameOutOfOrder, "Captured frames were submitted out of order");
        mImpl->changed.notify_all();
        return FrameWriterSubmitResult::Failed;
    }
    if (mImpl->frameWidth == 0) {
        mImpl->frameWidth  = frame.width;
        mImpl->frameHeight = frame.height;
    } else if (frame.width != mImpl->frameWidth || frame.height != mImpl->frameHeight) {
        ports::logError(
            "PNG export frame dimensions changed (frame={}, expected={}x{}, actual={}x{}, rowPitch={}, format={}, "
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
        mImpl->changed.notify_all();
        return FrameWriterSubmitResult::Failed;
    }
    if (mImpl->queue.size() >= mImpl->capacity) return FrameWriterSubmitResult::Backpressured;
    mImpl->queue.push_back({std::move(frame), mImpl->nextFrameIndex++});
    ++mImpl->submitted;
    mImpl->changed.notify_all();
    return FrameWriterSubmitResult::Accepted;
}

bool PngSequenceWriter::requestFinish() {
    std::scoped_lock lock(mImpl->mutex);
    if (mImpl->state == FrameWriterState::Finishing) return true;
    if (mImpl->state != FrameWriterState::Running) return false;
    mImpl->state = FrameWriterState::Finishing;
    mImpl->changed.notify_all();
    return true;
}

void PngSequenceWriter::requestCancel() { mImpl->requestCancel(); }

void PngSequenceWriter::wait() { mImpl->wait(); }

FrameWriterStatus PngSequenceWriter::status() const {
    std::scoped_lock lock(mImpl->mutex);
    return FrameWriterStatus{
        mImpl->state,
        mImpl->submitted,
        mImpl->written,
        mImpl->error,
        mImpl->message,
        mImpl->latestFramePath
    };
}

} // namespace playback::exporting
