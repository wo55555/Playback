#pragma once

#include "playback/CompatApi.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace playback::integration {

class ModDataRegistry {
public:
    struct RegisteredChannelInfo {
        std::string name;
        uint32_t    kind{};
        uint32_t    version{};
    };

    ModDataRegistry() = default;

    ModDataRegistry(ModDataRegistry const&)            = delete;
    ModDataRegistry& operator=(ModDataRegistry const&) = delete;

    [[nodiscard]] static ModDataRegistry& instance() noexcept;

    [[nodiscard]] uint32_t registerChannel(PlaybackChannelDesc const& desc);
    void                   unregisterChannel(uint32_t handle);

    [[nodiscard]] std::optional<RegisteredChannelInfo> lookupChannel(uint32_t handle) const;
    [[nodiscard]] bool isDeliveringLateJoinCatchUp() const noexcept {
        return mLateJoinCatchUpDepth.load(std::memory_order_acquire) != 0;
    }

    void beginReplaySession();
    void resetReplayChannels();
    void endReplaySession();

    void deliverModRecord(
        std::string_view           channelName,
        uint32_t                   channelKind,
        uint32_t                   channelVersion,
        int64_t                    tick,
        int64_t                    actorRuntimeId,
        uint32_t                   recordFlags,
        std::span<uint8_t const>   payload
    );

private:
    struct TransparentStringHash {
        using is_transparent = void;

        [[nodiscard]] size_t operator()(std::string_view sv) const noexcept {
            return std::hash<std::string_view>{}(sv);
        }
        [[nodiscard]] size_t operator()(std::string const& s) const noexcept {
            return std::hash<std::string_view>{}(s);
        }
    };

    struct RegisteredChannel {
        std::string      name;
        uint32_t         kind{};
        uint32_t         version{};
        void*            userData{};
        PlaybackRecordFn onRecord{};
        PlaybackResetFn  onReset{};
    };

    struct ActiveModState {
        int64_t              tick{};
        uint32_t             channelVersion{};
        std::vector<uint8_t> bytes;
    };

    struct ResetCallback {
        PlaybackResetFn fn{};
        void*           userData{};
    };

    void clearReplayStateAndNotify(bool keepReplayActive);

    mutable std::mutex                                                                 mMutex;
    uint32_t                                                                           mNextHandle{1};
    std::unordered_map<uint32_t, RegisteredChannel>                                    mChannels;
    std::unordered_map<std::string, uint32_t, TransparentStringHash, std::equal_to<>> mNameToHandle;
    bool                                                                               mReplayActive{false};
    std::atomic<uint32_t>                                                              mLateJoinCatchUpDepth{0};
    std::unordered_map<
        std::string,
        std::unordered_map<int64_t, ActiveModState>,
        TransparentStringHash,
        std::equal_to<>>
        mActiveStates;
};

} // namespace playback::integration
