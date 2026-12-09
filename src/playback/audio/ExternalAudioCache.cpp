#include "ExternalAudioCache.h"
#include "ExternalAudioMixer.h"
#include "WavDecode.h"

#include "playback/utils/FfmpegLocator.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

namespace playback::audio::external {

namespace {

std::optional<std::filesystem::path> utf8ToPath(std::string const& utf8) {
    if (utf8.empty()) return std::nullopt;
    int const wideLen =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (wideLen <= 0) return std::nullopt;
    std::wstring wide(static_cast<size_t>(wideLen), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8,
            MB_ERR_INVALID_CHARS,
            utf8.data(),
            static_cast<int>(utf8.size()),
            wide.data(),
            wideLen
        )
        <= 0) {
        return std::nullopt;
    }
    return std::filesystem::path(std::move(wide));
}

std::string pathToUtf8(std::filesystem::path const& path) {
    std::wstring const& wide = path.native();
    if (wide.empty()) return {};
    int const utf8Len =
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (utf8Len <= 0) return {};
    std::string utf8(static_cast<size_t>(utf8Len), '\0');
    if (WideCharToMultiByte(
            CP_UTF8,
            0,
            wide.data(),
            static_cast<int>(wide.size()),
            utf8.data(),
            utf8Len,
            nullptr,
            nullptr
        )
        <= 0) {
        return {};
    }
    return utf8;
}

std::shared_ptr<DecodedAudioAsset> makeFailedAsset(std::string const& utf8Path, std::string errorMessage) {
    auto asset          = std::make_shared<DecodedAudioAsset>();
    asset->state        = AudioLoadState::Failed;
    asset->filePath     = utf8Path;
    asset->errorMessage = std::move(errorMessage);
    return asset;
}

// File IO stays here. Container parse, PCM decode, resample, and peak envelope live in WavDecode.
WavDecodeOutcome tryDecodeWav(std::filesystem::path const& filePath, DecodedAudioAsset& asset) {
    std::ifstream file(filePath, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        return {WavDecodeStatus::Failed, "Unable to open audio file"};
    }

    std::streamoff const endPos = file.tellg();
    if (endPos < 0) {
        return {WavDecodeStatus::Failed, "Unable to query audio file size"};
    }
    auto const fileSize = static_cast<uint64_t>(endPos);
    if (fileSize > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        return {WavDecodeStatus::Failed, "Unable to query audio file size"};
    }

    file.seekg(0, std::ios::beg);
    std::vector<std::byte> bytes(static_cast<size_t>(fileSize));
    if (fileSize > 0 && !file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
        return {WavDecodeStatus::Failed, "Failed to read file header"};
    }
    return decodeWavBytes(bytes, asset);
}

std::mutex            gFfmpegDirMutex;
std::filesystem::path gFfmpegSearchDir;

std::optional<std::string> decodeViaFfmpeg(std::filesystem::path const& filePath, DecodedAudioAsset& asset) {
    std::filesystem::path searchDir;
    {
        std::lock_guard lock(gFfmpegDirMutex);
        searchDir = gFfmpegSearchDir;
    }
    auto const ffmpegOpt = utils::locateFfmpeg(searchDir);
    if (!ffmpegOpt) {
        return "ffmpeg.exe not found for non-WAV audio decoding";
    }
    auto const& ffmpeg = *ffmpegOpt;

    SECURITY_ATTRIBUTES sa{};
    sa.nLength        = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE stdoutRead  = nullptr;
    HANDLE stdoutWrite = nullptr;
    if (!CreatePipe(&stdoutRead, &stdoutWrite, &sa, 0)) {
        return "Failed to create stdout pipe for ffmpeg";
    }
    if (!SetHandleInformation(stdoutRead, HANDLE_FLAG_INHERIT, 0)) {
        CloseHandle(stdoutRead);
        CloseHandle(stdoutWrite);
        return "Failed to configure stdout pipe inheritance";
    }

    HANDLE nulHandle = CreateFileW(
        L"NUL",
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        &sa,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr
    );

    STARTUPINFOW startup{};
    startup.cb         = sizeof(startup);
    startup.dwFlags    = STARTF_USESTDHANDLES;
    startup.hStdInput  = nulHandle != INVALID_HANDLE_VALUE ? nulHandle : GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = stdoutWrite;
    startup.hStdError  = nulHandle != INVALID_HANDLE_VALUE ? nulHandle : GetStdHandle(STD_ERROR_HANDLE);

    std::wstring command  = utils::quoteWindowsArg(ffmpeg.wstring());
    command              += L" -v error -nostdin -i " + utils::quoteWindowsArg(filePath.wstring());
    command              += L" -vn -sn -dn -f f32le -ac 2 -ar 48000 pipe:1";

    std::vector<wchar_t> cmdBuf(command.begin(), command.end());
    cmdBuf.push_back(L'\0');

    PROCESS_INFORMATION processInfo{};
    BOOL const          created = CreateProcessW(
        ffmpeg.c_str(),
        cmdBuf.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &startup,
        &processInfo
    );

    CloseHandle(stdoutWrite);
    if (nulHandle != INVALID_HANDLE_VALUE) CloseHandle(nulHandle);

    if (!created) {
        CloseHandle(stdoutRead);
        return "Failed to launch ffmpeg process";
    }

    std::array<uint8_t, 65536> readBuf{};
    std::array<uint8_t, 4>     tail{};
    size_t                     tailCount     = 0;
    bool                       limitExceeded = false;
    bool                       readFailed    = false;

    for (;;) {
        DWORD      bytesRead = 0;
        BOOL const ok = ReadFile(stdoutRead, readBuf.data(), static_cast<DWORD>(readBuf.size()), &bytesRead, nullptr);
        if (!ok) {
            DWORD const err = GetLastError();
            if (err != ERROR_BROKEN_PIPE) {
                readFailed = true;
            }
            break;
        }
        if (bytesRead == 0) break;

        size_t offset = 0;
        if (tailCount > 0) {
            size_t const needed = std::min<size_t>(4 - tailCount, bytesRead);
            std::memcpy(tail.data() + tailCount, readBuf.data(), needed);
            tailCount += needed;
            offset    += needed;
            if (tailCount == 4) {
                float sample = 0.0f;
                std::memcpy(&sample, tail.data(), sizeof(sample));
                asset.pcmInterleaved.push_back(sanitizeSample(sample));
                tailCount = 0;
            }
        }

        size_t const remaining     = bytesRead - offset;
        size_t const alignedFloats = remaining / 4;
        for (size_t i = 0; i < alignedFloats; ++i) {
            float sample = 0.0f;
            std::memcpy(&sample, readBuf.data() + offset + i * 4, sizeof(sample));
            asset.pcmInterleaved.push_back(sanitizeSample(sample));
        }

        size_t const leftover = remaining % 4;
        if (leftover > 0) {
            std::memcpy(tail.data(), readBuf.data() + offset + alignedFloats * 4, leftover);
            tailCount = leftover;
        }

        if (asset.pcmInterleaved.size() / DecodedAudioAsset::Channels > MaxDecodedFrames) {
            limitExceeded = true;
            TerminateProcess(processInfo.hProcess, 1);
            break;
        }
    }

    CloseHandle(stdoutRead);

    DWORD const waitResult = WaitForSingleObject(processInfo.hProcess, 30'000);
    DWORD       exitCode   = 1;
    if (waitResult == WAIT_OBJECT_0) {
        GetExitCodeProcess(processInfo.hProcess, &exitCode);
    } else {
        TerminateProcess(processInfo.hProcess, 1);
    }
    CloseHandle(processInfo.hProcess);
    CloseHandle(processInfo.hThread);

    if (limitExceeded) {
        asset.pcmInterleaved.clear();
        return "Audio duration exceeds maximum decoded frame limit";
    }
    if (readFailed) {
        asset.pcmInterleaved.clear();
        return "Error reading decoded PCM stream from ffmpeg";
    }
    if (waitResult != WAIT_OBJECT_0) {
        asset.pcmInterleaved.clear();
        return "ffmpeg decode timed out";
    }
    if (exitCode != 0) {
        asset.pcmInterleaved.clear();
        return "ffmpeg failed to decode audio file (exit code " + std::to_string(exitCode) + ")";
    }

    finalizeDecodedAsset(asset);
    return std::nullopt;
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
    CacheKey    key;
    std::string utf8Path;
    uint64_t    generation{0};
};

class AudioCacheManager {
public:
    ~AudioCacheManager() { shutdown(); }

    std::shared_ptr<DecodedAudioAsset const> getOrRequest(std::string const& utf8Path) {
        CacheKey const key = buildCacheKey(utf8Path);

        std::lock_guard lock(mMutex);
        if (auto it = mCache.find(key); it != mCache.end()) {
            return it->second;
        }

        auto pending      = std::make_shared<DecodedAudioAsset>();
        pending->state    = AudioLoadState::Pending;
        pending->filePath = utf8Path;
        mCache.emplace(key, pending);

        if (!mWorker.joinable()) {
            mStopRequested = false;
            mWorker        = std::thread(&AudioCacheManager::workerLoop, this);
        }

        mQueue.push_back(DecodeTask{key, utf8Path, mGeneration});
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
        std::thread threadToJoin;
        {
            std::lock_guard lock(mMutex);
            mStopRequested = true;
            ++mGeneration;
            mQueue.clear();
            mCache.clear();
            threadToJoin = std::move(mWorker);
        }
        mCv.notify_all();
        if (threadToJoin.joinable()) {
            threadToJoin.join();
        }
    }

private:
    void workerLoop() {
        for (;;) {
            DecodeTask task;
            {
                std::unique_lock lock(mMutex);
                mCv.wait(lock, [this]() { return mStopRequested || !mQueue.empty(); });
                if (mStopRequested) return;
                task = std::move(mQueue.front());
                mQueue.pop_front();
            }

            auto decoded = loadAudioFileSync(task.utf8Path);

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
    std::unordered_map<CacheKey, std::shared_ptr<DecodedAudioAsset const>, CacheKeyHash> mCache;
    std::deque<DecodeTask>                                                               mQueue;
    std::thread                                                                          mWorker;
    uint64_t                                                                             mGeneration{0};
    bool                                                                                 mStopRequested{false};
};

AudioCacheManager& cacheManager() {
    static AudioCacheManager instance;
    return instance;
}

} // namespace

void setFfmpegSearchDirectory(std::filesystem::path directory) {
    std::lock_guard lock(gFfmpegDirMutex);
    gFfmpegSearchDir = std::move(directory);
}

std::shared_ptr<DecodedAudioAsset const> loadAudioFileSync(std::string const& utf8Path) {
    auto const maybePath = utf8ToPath(utf8Path);
    if (!maybePath) {
        return makeFailedAsset(utf8Path, "Invalid UTF-8 audio file path");
    }

    std::error_code ec;
    if (!std::filesystem::is_regular_file(*maybePath, ec)) {
        return makeFailedAsset(utf8Path, "Audio file does not exist");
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

    if (auto ffmpegErr = decodeViaFfmpeg(*maybePath, *asset); ffmpegErr.has_value()) {
        return makeFailedAsset(utf8Path, std::move(*ffmpegErr));
    }
    return asset;
}

std::shared_ptr<DecodedAudioAsset const> getOrRequestAudioAsset(std::string const& utf8Path) {
    return cacheManager().getOrRequest(utf8Path);
}

void clearAudioCache() { cacheManager().clear(); }

void shutdownAudioCache() { cacheManager().shutdown(); }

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
