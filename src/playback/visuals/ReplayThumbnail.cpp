#include "ReplayThumbnail.h"

#include "playback/io/ReplayLibrary.h"
#include "playback/platform/common/StbImageCodec.h"

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

namespace playback::visuals {

namespace {

constexpr uint32_t MaxThumbnailDimension = 4096;
constexpr size_t   MaxThumbnailPngBytes  = 16 * 1024 * 1024;
constexpr uint32_t MaxDecodedWidth       = 640;
constexpr uint32_t MaxDecodedHeight      = 360;
constexpr size_t   MaxQueuedThumbnails   = 64;
constexpr size_t   MaxDecodedThumbnails  = 16;

} // namespace

struct ReplayThumbnailLoader::Impl {
    struct Request {
        std::filesystem::path path;
        uint64_t              generation;
        uint64_t              frame;
        bool                  cancelled{};
    };

    struct Cached {
        std::filesystem::path                        path;
        std::shared_ptr<ReplayThumbnailPixels const> pixels;
        uint64_t                                     frame;
        bool                                         consumed;
    };

    std::mutex                                   mutex;
    std::condition_variable                      changed;
    std::deque<Request>                          queued;
    std::optional<Request>                       active;
    std::vector<Cached>                          cache;
    std::shared_ptr<ReplayThumbnailPixels const> failure = std::make_shared<ReplayThumbnailPixels>();
    uint64_t                                     generation{};
    uint64_t                                     frame{};
    bool                                         frameOpen{};
    bool                                         stopRequested{};
    std::thread                                  worker;

    Impl() { cache.reserve(MaxDecodedThumbnails); }

    auto replaceable() {
        return std::find_if(cache.begin(), cache.end(), [](auto const& entry) { return entry.consumed; });
    }

    bool hasCacheSpace() { return cache.size() < MaxDecodedThumbnails || replaceable() != cache.end(); }

    void run() {
        std::unique_lock lock(mutex);
        while (!stopRequested) {
            changed.wait(lock, [&] {
                return stopRequested || (!frameOpen && !queued.empty() && hasCacheSpace());
            });
            if (stopRequested) break;
            active = std::move(queued.front());
            queued.pop_front();
            lock.unlock();

            std::shared_ptr<ReplayThumbnailPixels const> pixels = failure;
            try {
                auto png     = io::ReplayLibrary::readThumbnailPng(active->path);
                auto decoded = std::make_shared<ReplayThumbnailPixels>();
                if (decodeReplayThumbnailPng(png, *decoded)) pixels = std::move(decoded);
            } catch (...) {
                pixels = failure;
            }

            lock.lock();
            // Finish visibility collection before accepting a result from an earlier frame.
            changed.wait(lock, [&] {
                return stopRequested || active->generation != generation || active->cancelled
                    || (!frameOpen && hasCacheSpace());
            });
            if (!stopRequested && active->generation == generation && !active->cancelled
                && active->frame == frame) {
                if (cache.size() == MaxDecodedThumbnails) cache.erase(replaceable());
                bool const consumed = pixels == failure;
                cache.push_back({std::move(active->path), std::move(pixels), active->frame, consumed});
            }
            active.reset();
        }
    }
};

ReplayThumbnailLoader::ReplayThumbnailLoader() : mImpl(std::make_unique<Impl>()) {}

ReplayThumbnailLoader::~ReplayThumbnailLoader() { stop(); }

void ReplayThumbnailLoader::beginFrame() {
    std::lock_guard lock(mImpl->mutex);
    ++mImpl->frame;
    mImpl->frameOpen = true;
    if (!mImpl->worker.joinable()) {
        mImpl->stopRequested = false;
        mImpl->worker        = std::thread([impl = mImpl.get()] { impl->run(); });
    }
}

void ReplayThumbnailLoader::endFrame() {
    {
        std::lock_guard lock(mImpl->mutex);
        std::erase_if(mImpl->queued, [&](auto const& entry) { return entry.frame != mImpl->frame; });
        if (mImpl->active && mImpl->active->frame != mImpl->frame) mImpl->active->cancelled = true;
        for (auto& entry : mImpl->cache) {
            if (entry.frame != mImpl->frame) entry.consumed = true;
        }
        mImpl->frameOpen = false;
    }
    mImpl->changed.notify_all();
}

void ReplayThumbnailLoader::reset() {
    {
        std::lock_guard lock(mImpl->mutex);
        ++mImpl->generation;
        mImpl->queued.clear();
        mImpl->cache.clear();
        mImpl->frameOpen = false;
    }
    mImpl->changed.notify_all();
}

void ReplayThumbnailLoader::stop() {
    {
        std::lock_guard lock(mImpl->mutex);
        mImpl->stopRequested = true;
    }
    mImpl->changed.notify_all();
    if (mImpl->worker.joinable()) mImpl->worker.join();
    reset();
}

std::shared_ptr<ReplayThumbnailPixels const> ReplayThumbnailLoader::request(std::filesystem::path const& path) {
    std::lock_guard lock(mImpl->mutex);
    auto            found =
        std::find_if(mImpl->cache.begin(), mImpl->cache.end(), [&](auto const& entry) { return entry.path == path; });
    if (found != mImpl->cache.end()) {
        auto pixels     = found->pixels;
        found->frame    = mImpl->frame;
        found->consumed = true;
        std::rotate(found, found + 1, mImpl->cache.end());
        mImpl->changed.notify_all();
        return pixels;
    }
    if (mImpl->active && mImpl->active->generation == mImpl->generation && !mImpl->active->cancelled
        && mImpl->active->path == path) {
        mImpl->active->frame = mImpl->frame;
        return nullptr;
    }
    for (auto& entry : mImpl->queued) {
        if (entry.path == path) {
            entry.frame = mImpl->frame;
            return nullptr;
        }
    }
    if (mImpl->queued.size() < MaxQueuedThumbnails) {
        mImpl->queued.push_back({path, mImpl->generation, mImpl->frame});
    }
    return nullptr;
}

bool writeRgbaPng(
    std::filesystem::path const& output,
    uint32_t                     width,
    uint32_t                     height,
    uint8_t const*               rgba,
    uint32_t                     rowPitch,
    bool                         keepAlpha
) {
    if (width == 0 || height == 0 || !rgba || rowPitch < static_cast<uint64_t>(width) * 4) return false;
    return platform::common::encodeRgbaPngToFile(output, width, height, rgba, rowPitch, keepAlpha);
}

bool writeReplayThumbnailPng(
    std::filesystem::path const& output,
    uint32_t                     width,
    uint32_t                     height,
    uint8_t const*               rgba,
    uint32_t                     rowPitch
) {
    return writeRgbaPng(output, width, height, rgba, rowPitch);
}

bool writeReplayThumbnailPng(
    std::filesystem::path const& output,
    CapturedFrame const&         frame,
    uint32_t                     targetWidth,
    uint32_t                     targetHeight
) {
    if (frame.width == 0 || frame.height == 0 || frame.rowPitch < frame.width * 4 || targetWidth == 0
        || targetHeight == 0) {
        return false;
    }
    auto const requiredBytes = static_cast<uint64_t>(frame.rowPitch) * frame.height;
    if (requiredBytes > frame.pixels.size()) return false;

    auto const targetBytes = static_cast<uint64_t>(targetWidth) * targetHeight * 4;
    if (targetBytes > std::numeric_limits<size_t>::max()) return false;
    std::vector<uint8_t> rgba(static_cast<size_t>(targetBytes));
    for (uint32_t y = 0; y < targetHeight; ++y) {
        auto const  sourceY = static_cast<uint32_t>((static_cast<uint64_t>(y) * frame.height) / targetHeight);
        auto const* row =
            reinterpret_cast<uint8_t const*>(frame.pixels.data()) + static_cast<size_t>(sourceY) * frame.rowPitch;
        for (uint32_t x = 0; x < targetWidth; ++x) {
            auto const  sourceX = static_cast<uint32_t>((static_cast<uint64_t>(x) * frame.width) / targetWidth);
            auto const* source  = row + static_cast<size_t>(sourceX) * 4;
            auto*       target  = rgba.data() + (static_cast<size_t>(y) * targetWidth + x) * 4;
            if (frame.pixelFormat == FramePixelFormat::Bgra8) {
                target[0] = source[2];
                target[1] = source[1];
                target[2] = source[0];
                target[3] = source[3];
            } else {
                std::memcpy(target, source, 4);
            }
        }
    }
    return writeRgbaPng(output, targetWidth, targetHeight, rgba.data(), targetWidth * 4);
}

bool decodeReplayThumbnailPng(std::string_view png, ReplayThumbnailPixels& output) {
    output = {};
    if (png.empty() || png.size() > MaxThumbnailPngBytes) return false;

    platform::common::DecodedRgbaImage decoded;
    std::span<uint8_t const> const     bytes(reinterpret_cast<uint8_t const*>(png.data()), png.size());
    if (!platform::common::decodePngToRgba(bytes, decoded, MaxThumbnailDimension, MaxDecodedWidth, MaxDecodedHeight)) {
        return false;
    }

    output.width  = decoded.width;
    output.height = decoded.height;
    output.rgba   = std::move(decoded.rgba);
    return true;
}

} // namespace playback::visuals
