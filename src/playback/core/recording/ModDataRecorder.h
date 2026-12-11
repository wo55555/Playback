#pragma once

#include "playback/core/format/ModDataCodec.h"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace playback::core::recording {

// Thread-safe recorder for custom mod channel dictionaries, state baselines, and per-tick data records.
class ModDataRecorder {
public:
    static constexpr std::size_t kMaxChannelNameLength     = 256;
    static constexpr std::size_t kMaxPayloadSize           = 65536;
    static constexpr std::size_t kMaxPendingRecordsPerTick = 8192;
    static constexpr uint32_t    kChannelKindState         = 0;

    struct FlushedModBatch {
        std::vector<core::format::ModChannelDictEntry> dictEntries;
        std::vector<core::format::ModDataEntry>        entries;
    };

    [[nodiscard]] bool record(
        std::string_view         channelName,
        uint32_t                 kind,
        uint32_t                 version,
        int64_t                  actorRuntimeId,
        int64_t                  localPlayerRuntimeId,
        std::span<uint8_t const> payload
    );

    void                          notifyChunkOpened();
    void                          notifyChunkClosed();
    void                          resetChunkDictionary();
    [[nodiscard]] FlushedModBatch buildSnapshotBaselines();
    [[nodiscard]] FlushedModBatch takePendingBatch();
    void                          clear();

private:
    struct ModChannelKey {
        std::string name;
        uint32_t    kind{};
        uint32_t    version{};

        bool operator==(ModChannelKey const&) const = default;
    };

    struct ModChannelKeyHash {
        [[nodiscard]] std::size_t operator()(ModChannelKey const& key) const noexcept {
            std::size_t h  = std::hash<std::string>{}(key.name);
            h             ^= std::hash<uint32_t>{}(key.kind) + 0x9e3779b9u + (h << 6) + (h >> 2);
            h             ^= std::hash<uint32_t>{}(key.version) + 0x9e3779b9u + (h << 6) + (h >> 2);
            return h;
        }
    };

    struct ModStateBaselineKey {
        std::string channelName;
        bool        isLocalPlayer{};
        int64_t     actorRuntimeId{};

        bool operator==(ModStateBaselineKey const&) const = default;
    };

    struct ModStateBaselineKeyHash {
        [[nodiscard]] std::size_t operator()(ModStateBaselineKey const& key) const noexcept {
            std::size_t h  = std::hash<std::string>{}(key.channelName);
            h             ^= std::hash<bool>{}(key.isLocalPlayer) + 0x9e3779b9u + (h << 6) + (h >> 2);
            h             ^= std::hash<int64_t>{}(key.actorRuntimeId) + 0x9e3779b9u + (h << 6) + (h >> 2);
            return h;
        }
    };

    struct ModStateBaselineValue {
        uint32_t             version{};
        std::vector<uint8_t> payload;
    };

    struct PendingModRecord {
        ModChannelKey        channel;
        bool                 isLocalPlayer{};
        int64_t              actorRuntimeId{};
        std::vector<uint8_t> payload;
    };

    [[nodiscard]] std::optional<uint16_t>
    resolveChannelIdLocked(ModChannelKey const& key, std::vector<core::format::ModChannelDictEntry>& dictEntries);

    std::mutex                                                                              mMutex;
    bool                                                                                    mChunkOpen{false};
    std::unordered_map<ModStateBaselineKey, ModStateBaselineValue, ModStateBaselineKeyHash> mStateBaselines;
    std::unordered_map<ModChannelKey, uint16_t, ModChannelKeyHash>                          mChunkChannelIds;
    uint16_t                                                                                mNextChunkChannelId{1};
    std::vector<PendingModRecord>                                                           mPendingRecords;
};

} // namespace playback::core::recording
