#include "ExternalAudioCache.h"
#include "ExternalAudioMixer.h"
#include "WavDecode.h"

#include "playback/core/util/PathUtf8.h"
#include "playback/ports/AudioFileDecoder.h"

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <fstream>
#include <mutex>
#include <optional>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

namespace playback::audio::external {

namespace {

constexpr uint64_t kMaxExternalAudioFileBytes = 512ULL * 1024ULL * 1024ULL;

bool isValidNonEmptyUtf8(std::string_view utf8) noexcept {
    if (utf8.empty()) return false;
    size_t i = 0;
    while (i < utf8.size()) {
        auto const b0 = static_cast<unsigned char>(utf8[i]);
        if (b0 <= 0x7F) {
            i += 1;
        } else if (b0 >= 0xC2 && b0 <= 0xDF) {
            if (i + 1 >= utf8.size()) return false;
            auto const b1 = static_cast<unsigned char>(utf8[i + 1]);
            if ((b1 & 0xC0) != 0x80) return false;
            i += 2;
        } else if (b0 >= 0xE0 && b0 <= 0xEF) {
            if (i + 2 >= utf8.size()) return false;
            auto const b1 = static_cast<unsigned char>(utf8[i + 1]);
            auto const b2 = static_cast<unsigned char>(utf8[i + 2]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
            if (b0 == 0xE0 && b1 < 0xA0) return false;
            if (b0 == 0xED && b1 >= 0xA0) return false;
            i += 3;
        } else if (b0 >= 0xF0 && b0 <= 0xF4) {
            if (i + 3 >= utf8.size()) return false;
            auto const b1 = static_cast<unsigned char>(utf8[i + 1]);
            auto const b2 = static_cast<unsigned char>(utf8[i + 2]);
            auto const b3 = static_cast<unsigned char>(utf8[i + 3]);
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return false;
            if (b0 == 0xF0 && b1 < 0x90) return false;
            if (b0 == 0xF4 && b1 >= 0x90) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

std::optional<std::filesystem::path> utf8ToPath(std::string const& utf8) {
    if (!isValidNonEmptyUtf8(utf8)) return std::nullopt;
    return core::util::utf8ToPath(utf8);
}

std::string pathToUtf8(std::filesystem::path const& path) { return core::util::pathToUtf8(path); }

std::shared_ptr<DecodedAudioAsset> makeFailedAsset(std::string const& utf8Path, std::string errorMessage) {
    auto asset          = std::make_shared<DecodedAudioAsset>();
    asset->state        = AudioLoadState::Failed;
    asset->filePath     = utf8Path;
    asset->errorMessage = std::move(errorMessage);
    return asset;
}

// File IO stays here. Container parse, PCM decode, resample, and peak envelope live in WavDecode.
WavDecodeOutcome tryDecodeWav(std::filesystem::path const& filePath, DecodedAudioAsset& asset) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(filePath, ec)) {
        return {WavDecodeStatus::Failed, "Audio file does not exist or is not a regular file"};
    }
    auto const fileSize = std::filesystem::file_size(filePath, ec);
    if (ec) {
        return {WavDecodeStatus::Failed, "Unable to query audio file size"};
    }
    if (fileSize > kMaxExternalAudioFileBytes) {
        return {WavDecodeStatus::Failed, "Audio file exceeds the 512 MiB size limit"};
    }

    std::ifstream file(filePath, std::ios::binary);
    if (!file.is_open()) {
        return {WavDecodeStatus::Failed, "Unable to open audio file"};
    }
    // Read only the checked snapshot size, even if the file grows during the read.
    std::vector<std::byte> bytes(static_cast<size_t>(fileSize));
    if (fileSize > 0 && !file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        return {WavDecodeStatus::Failed, "Failed to read audio file"};
    }
    if (file.peek() != std::ifstream::traits_type::eof()) {
        return {WavDecodeStatus::Failed, "Audio file grew while reading"};
    }
    return decodeWavBytes(bytes, asset);
}

struct CacheKey {
    std::string normalizedPath;
    bool        exists{false};
    uint64_t    fileSize{0};
    int64_t     mtimeTicks{0};

    bool operator==(CacheKey const&) const noexcept = default;
};

struct CacheKeyHash {
    size_t operator()(CacheKey const& key) const noexcept {
        size_t h  = std::hash<std::string>{}(key.normalizedPath);
        h        ^= std::hash<bool>{}(key.exists) + 0x9e3779b9U + (h << 6) + (h >> 2);
        h        ^= std::hash<uint64_t>{}(key.fileSize) + 0x9e3779b9U + (h << 6) + (h >> 2);
        h        ^= std::hash<int64_t>{}(key.mtimeTicks) + 0x9e3779b9U + (h << 6) + (h >> 2);
        return h;
    }
};

CacheKey buildCacheKey(std::string const& utf8Path) {
    CacheKey   key;
    auto const maybePath = utf8ToPath(utf8Path);
    if (!maybePath) {
        key.normalizedPath = utf8Path;
        return key;
    }

    std::error_code ec;
    auto            absPath = std::filesystem::absolute(*maybePath, ec);
    auto            norm    = (ec ? *maybePath : absPath).lexically_normal();
    key.normalizedPath      = pathToUtf8(norm);
    if (key.normalizedPath.empty()) key.normalizedPath = utf8Path;

    if (std::filesystem::is_regular_file(norm, ec)) {
        key.exists   = true;
        auto const s = std::filesystem::file_size(norm, ec);
        if (!ec) key.fileSize = s;
        auto const t = std::filesystem::last_write_time(norm, ec);
        if (!ec) key.mtimeTicks = t.time_since_epoch().count();
    }
    return key;
}

struct DecodeTask {
    CacheKey                           key;
    std::shared_ptr<DecodedAudioAsset> failure;
    uint64_t                           generation{0};
};

} // namespace

class ExternalAudioCache::Impl {
public:
    void startup() {
        std::unique_lock lock(mMutex);
        mShutdownCv.wait(lock, [this] { return !mShuttingDown; });
        if (mLifecycleOpen) return;
        mStopRequested = false;
        mLifecycleOpen = true;
    }

    std::shared_ptr<DecodedAudioAsset const> getOrRequest(std::string const& utf8Path) {
        {
            std::lock_guard lock(mMutex);
            if (mShuttingDown || !mLifecycleOpen) {
                return makeFailedAsset(utf8Path, "Audio cache is shut down");
            }
        }
        // Keep filesystem queries outside the lock, then recheck before admitting work.
        CacheKey const key = buildCacheKey(utf8Path);

        std::lock_guard lock(mMutex);
        if (mShuttingDown || !mLifecycleOpen) {
            return makeFailedAsset(utf8Path, "Audio cache is shut down");
        }
        if (auto it = mCache.find(key); it != mCache.end()) {
            return it->second;
        }

        auto pending      = std::make_shared<DecodedAudioAsset>();
        pending->state    = AudioLoadState::Pending;
        pending->filePath = utf8Path;
        // Reserve a failure result before dispatch: even bad_alloc must be publishable.
        auto failure = makeFailedAsset(utf8Path, "Unexpected audio decode failure");

        if (!mWorker.joinable()) {
            mWorker = std::thread(&Impl::workerLoop, this);
        }

        mQueue.push_back(DecodeTask{key, std::move(failure), mGeneration});
        try {
            mCache.emplace(key, pending);
        } catch (...) {
            mQueue.pop_back();
            throw;
        }
        mCv.notify_one();
        return pending;
    }

    void clear() {
        std::lock_guard lock(mMutex);
        ++mGeneration;
        mQueue.clear();
        mCache.clear();
    }

    void shutdown() {
        std::unique_lock lock(mMutex);
        if (mShuttingDown) {
            mShutdownCv.wait(lock, [this] { return !mShuttingDown; });
            return;
        }
        if (!mLifecycleOpen) return;

        mShuttingDown  = true;
        mLifecycleOpen = false;
        mStopRequested = true;
        mQueue.clear();
        ++mGeneration;
        mCv.notify_all();
        std::thread threadToJoin = std::move(mWorker);
        lock.unlock();
        if (threadToJoin.joinable()) {
            threadToJoin.join();
        }
        lock.lock();
        mCache.clear();
        mShuttingDown = false;
        mShutdownCv.notify_all();
    }

private:
    void workerLoop() {
        for (;;) {
            DecodeTask                               task;
            std::shared_ptr<DecodedAudioAsset const> decoded;
            try {
                std::unique_lock lock(mMutex);
                mCv.wait(lock, [this]() { return mStopRequested || !mQueue.empty(); });
                if (mStopRequested) return;
                task = std::move(mQueue.front());
                mQueue.pop_front();
                lock.unlock();

                decoded = loadAudioFileSync(task.failure->filePath);
            } catch (std::exception const& e) {
                if (!task.failure) return;
                try {
                    task.failure->errorMessage = e.what();
                } catch (...) {
                    // Keep the preallocated message if reporting the error also fails.
                }
                decoded = std::move(task.failure);
            } catch (...) {
                if (!task.failure) return;
                decoded = std::move(task.failure);
            }

            std::lock_guard lock(mMutex);
            if (mStopRequested || task.generation != mGeneration) {
                continue;
            }
            if (auto it = mCache.find(task.key); it != mCache.end()) {
                it->second = std::move(decoded);
            }
        }
    }

    std::mutex                                                                           mMutex;
    std::condition_variable                                                              mCv;
    std::condition_variable                                                              mShutdownCv;
    std::unordered_map<CacheKey, std::shared_ptr<DecodedAudioAsset const>, CacheKeyHash> mCache;
    std::deque<DecodeTask>                                                               mQueue;
    std::thread                                                                          mWorker;
    uint64_t                                                                             mGeneration{0};
    bool                                                                                 mStopRequested{false};
    bool                                                                                 mShuttingDown{false};
    bool                                                                                 mLifecycleOpen{true};
};

ExternalAudioCache::ExternalAudioCache() : mImpl(std::make_unique<Impl>()) {}

ExternalAudioCache::~ExternalAudioCache() { shutdown(); }

ExternalAudioCache& ExternalAudioCache::instance() {
    // Explicit shutdown on disable; never join the worker during static destruction.
    static auto* sInstance = new ExternalAudioCache();
    return *sInstance;
}

void ExternalAudioCache::startup() { mImpl->startup(); }

void ExternalAudioCache::shutdown() { mImpl->shutdown(); }

void ExternalAudioCache::clear() { mImpl->clear(); }

std::shared_ptr<DecodedAudioAsset const> ExternalAudioCache::getOrRequest(std::string const& utf8Path) {
    return mImpl->getOrRequest(utf8Path);
}

std::shared_ptr<DecodedAudioAsset const> loadAudioFileSync(std::string const& utf8Path) {
    auto const maybePath = utf8ToPath(utf8Path);
    if (!maybePath) {
        return makeFailedAsset(utf8Path, "Invalid UTF-8 audio file path");
    }

    auto asset      = std::make_shared<DecodedAudioAsset>();
    asset->filePath = utf8Path;

    WavDecodeOutcome const wavResult = tryDecodeWav(*maybePath, *asset);
    if (wavResult.status == WavDecodeStatus::Ok) {
        return asset;
    }
    if (wavResult.status == WavDecodeStatus::Failed) {
        return makeFailedAsset(utf8Path, wavResult.errorMessage);
    }

    auto* decoder = ports::tryAudioFileDecoder();
    if (!decoder) {
        return makeFailedAsset(utf8Path, "Platform audio decoder unavailable");
    }
    ports::DecodedPcmStream stream;
    if (auto decodeErr = decoder->decodeFile(*maybePath, stream, MaxDecodedFrames); decodeErr.has_value()) {
        return makeFailedAsset(utf8Path, std::move(*decodeErr));
    }
    if (auto normErr = normalizePcmToDecodedAsset(stream.pcmInterleaved, stream.sampleRate, stream.channels, *asset);
        normErr.has_value()) {
        return makeFailedAsset(utf8Path, std::move(*normErr));
    }
    return asset;
}

std::shared_ptr<DecodedAudioAsset const> getOrRequestAudioAsset(std::string const& utf8Path) {
    return ExternalAudioCache::instance().getOrRequest(utf8Path);
}

void clearAudioCache() { ExternalAudioCache::instance().clear(); }

void startupAudioCache() { ExternalAudioCache::instance().startup(); }

void shutdownAudioCache() { ExternalAudioCache::instance().shutdown(); }

bool mixExternalAudioForExport(
    exporting::CompiledExportPlan const&                  plan,
    std::vector<state::editing::model::AudioTrack> const& tracks,
    std::filesystem::path const&                          gameAudioSidecarWav,
    std::filesystem::path const&                          outputWavPath
) {
    return mixExternalAudioForExportWithLoader(
        plan,
        tracks,
        gameAudioSidecarWav,
        outputWavPath,
        [](std::string const& path) { return loadAudioFileSync(path); }
    );
}

} // namespace playback::audio::external
