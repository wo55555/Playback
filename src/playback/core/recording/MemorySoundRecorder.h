#pragma once

#include "playback/core/format/AsyncArchiveWriter.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace playback::core::recording {

// Thread-safe collector and content-hash deduplicator for in-memory sound events.
class MemorySoundRecorder final {
public:
    static constexpr size_t kMaxSoundNameLength      = 65536;
    static constexpr size_t kMaxPendingSoundsPerTick = 4096;

    MemorySoundRecorder()  = default;
    ~MemorySoundRecorder() = default;

    MemorySoundRecorder(MemorySoundRecorder const&)            = delete;
    MemorySoundRecorder& operator=(MemorySoundRecorder const&) = delete;
    MemorySoundRecorder(MemorySoundRecorder&&)                 = delete;
    MemorySoundRecorder& operator=(MemorySoundRecorder&&)      = delete;

    void record(
        std::string_view             soundName,
        char const*                  data,
        size_t                       dataSize,
        bool                         is3D,
        float                        minDistance,
        float                        maxDistance,
        float                        volume,
        float                        pitch,
        bool                         useLegacyMaxDistance,
        bool                         isTTS,
        std::function<bool()> const& stillRecording = []() { return true; }
    );

    [[nodiscard]] std::vector<core::format::AsyncArchiveWriter::MemorySoundEvent> takePending();

    void discardPending();

    void clear();

private:
    std::mutex                                                      mMutex;
    std::vector<core::format::AsyncArchiveWriter::MemorySoundEvent> mPending;
    std::unordered_set<uint64_t>                                    mSavedHashes;
};

} // namespace playback::core::recording
