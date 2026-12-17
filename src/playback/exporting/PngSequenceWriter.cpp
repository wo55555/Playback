#include "PngSequenceWriter.h"

#include "EncoderCatalog.h"
#include "ExportNaming.h"
#include "FfmpegVideoWriter.h"
#include "FrameWriterUtils.h"
#include "playback/ports/PlatformHost.h"
#include "playback/visuals/ReplayThumbnail.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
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

// The codec writes to disk. Fingerprint the scratch file before publishing it.
bool fingerprintFrame(auto& frame, uint64_t expectedSize = 0) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(frame.path, ec)) || ec) return false;
    auto const size = std::filesystem::file_size(frame.path, ec);
    if (ec || !size || (expectedSize && size != expectedSize)) return false;

    std::ifstream input(frame.path, std::ios::binary);
    if (!input) return false;
    std::array<char, 64 * 1024> buffer;
    while (input) {
        input.read(buffer.data(), buffer.size());
        frame.append(buffer.data(), static_cast<size_t>(input.gcount()));
        if (frame.sizeBytes > size) return false;
    }
    return input.eof() && !input.bad() && frame.sizeBytes == size;
}

} // namespace

void PngSequenceWriter::OwnedFrame::append(void const* data, size_t count) noexcept {
    auto const* bytes = static_cast<unsigned char const*>(data);
    for (size_t i = 0; i < count; ++i) {
        fnv1a64 = (fnv1a64 ^ bytes[i]) * 1099511628211ull;
    }
    sizeBytes += count;
}

bool PngSequenceWriter::OwnedFrame::matchesFile() const {
    OwnedFrame actual{path};
    return sizeBytes && fingerprintFrame(actual, sizeBytes) && actual.fnv1a64 == fnv1a64;
}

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
    bool                    mCreatedDirectory{false};
    std::vector<OwnedFrame> mOwnedFrames;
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

    void workerLoop() {
        std::vector<uint8_t> rgba;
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
                    mOwnedFrames.clear();
                    mCreatedDirectory = false;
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
            auto const output  = framePath(directory, item.index);
            auto const partial = reserveUniqueScratchPath(output, "part", ".png");
            ExportError result = ExportError::WriteFailed;
            if (partial) {
                OwnedFrame frame{*partial};
                bool const encoded = visuals::writeRgbaPng(
                    *partial,
                    item.frame.width,
                    item.frame.height,
                    rgba.data(),
                    item.frame.width * 4,
                    requireAlpha
                );
                if (encoded && fingerprintFrame(frame)) {
                    bool ownsFrame{};
                    result = detail::publishWriterFile(*partial, output, ownsFrame);
                    if (ownsFrame) mOwnedFrames.push_back({output, frame.sizeBytes, frame.fnv1a64});
                }
                std::error_code ec;
                std::filesystem::remove(*partial, ec);
                if (ec) {
                    mOwnedFrames.push_back(std::move(frame));
                    result = ExportError::WriteFailed;
                }
            }

            std::scoped_lock lock(mutex);
            if (state == FrameWriterState::Cancelling) break;
            if (result != ExportError::None) {
                setFailureLocked(
                    result,
                    result == ExportError::OutputExists ? "The PNG export frame already exists"
                                                        : "Unable to write a PNG export frame"
                );
                break;
            }
            ++written;
            latestFramePath = output;
            changed.notify_all();
        }

        std::error_code ec;
        for (auto const& frame : mOwnedFrames) {
            if (!frame.matchesFile()) {
                ports::logWarn("PNG cleanup skipped changed or unreadable frame: {}", frame.path.filename().string());
                continue;
            }
            std::filesystem::remove(frame.path, ec);
        }
        mOwnedFrames.clear();
        if (mCreatedDirectory) std::filesystem::remove(directory, ec);

        {
            std::scoped_lock lock(mutex);
            mCreatedDirectory = false;
            latestFramePath.clear();
            state = error == ExportError::None ? FrameWriterState::Cancelled : FrameWriterState::Faulted;
            changed.notify_all();
        }
    }

    void resetForOpen() {
        std::scoped_lock lock(mutex);
        directory.clear();
        state             = FrameWriterState::Idle;
        mCreatedDirectory = false;
        mOwnedFrames.clear();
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
        mImpl->directory    = plan.outputPath;
        mImpl->targetWidth  = plan.settings.resolutionX;
        mImpl->targetHeight = plan.settings.resolutionY;
        mImpl->requireAlpha =
            plan.settings.transparentBackground && supportsAlpha(plan.settings.container, plan.settings.videoCodec);
    }

    std::error_code ec;
    bool const      outputExists = std::filesystem::exists(mImpl->directory, ec);
    if (ec) {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->setFailureLocked(ExportError::InvalidOutputPath, "Unable to inspect the export output path");
        return false;
    }
    if (outputExists) {
        if (!std::filesystem::is_directory(mImpl->directory, ec) || ec) {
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
    } else if (!std::filesystem::create_directories(mImpl->directory, ec) || ec) {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->setFailureLocked(ExportError::DirectoryCreateFailed, "Unable to create the export output directory");
        return false;
    } else {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->mCreatedDirectory = true;
    }

    {
        std::scoped_lock lock(mImpl->mutex);
        mImpl->state = FrameWriterState::Running;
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
