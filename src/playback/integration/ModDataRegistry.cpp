#include "playback/integration/ModDataRegistry.h"

#include <algorithm>
#include <cstddef>
#include <utility>

namespace playback::integration {

namespace {

[[nodiscard]] bool isValidUtf8(std::string_view text) noexcept {
    size_t i = 0;
    while (i < text.size()) {
        auto const b0 = static_cast<uint8_t>(text[i]);
        if (b0 <= 0x7Fu) {
            ++i;
            continue;
        }
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1 >= text.size()) return false;
            auto const b1 = static_cast<uint8_t>(text[i + 1]);
            if ((b1 & 0xC0u) != 0x80u) return false;
            i += 2;
            continue;
        }
        if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (i + 2 >= text.size()) return false;
            auto const b1 = static_cast<uint8_t>(text[i + 1]);
            auto const b2 = static_cast<uint8_t>(text[i + 2]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return false;
            if (b0 == 0xE0u && b1 < 0xA0u) return false;
            if (b0 == 0xEDu && b1 >= 0xA0u) return false;
            i += 3;
            continue;
        }
        if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (i + 3 >= text.size()) return false;
            auto const b1 = static_cast<uint8_t>(text[i + 1]);
            auto const b2 = static_cast<uint8_t>(text[i + 2]);
            auto const b3 = static_cast<uint8_t>(text[i + 3]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) return false;
            if (b0 == 0xF0u && b1 < 0x90u) return false;
            if (b0 == 0xF4u && b1 > 0x8Fu) return false;
            i += 4;
            continue;
        }
        return false;
    }
    return true;
}

[[nodiscard]] std::optional<std::string_view> validateChannelName(char const* name) noexcept {
    if (!name) return std::nullopt;
    size_t len = 0;
    while (len <= PLAYBACK_MOD_DATA_MAX_NAME_LENGTH && name[len] != '\0') {
        ++len;
    }
    if (len == 0 || len > PLAYBACK_MOD_DATA_MAX_NAME_LENGTH) return std::nullopt;
    std::string_view const view(name, len);
    if (!isValidUtf8(view)) return std::nullopt;
    return view;
}

} // namespace

ModDataRegistry& ModDataRegistry::instance() noexcept {
    static ModDataRegistry registry;
    return registry;
}

uint32_t ModDataRegistry::registerChannel(PlaybackChannelDesc const& desc) {
    if (desc.structSize < sizeof(PlaybackChannelDesc)) return 0;
    if (desc.reserved0 != 0) return 0;
    if (desc.kind != PLAYBACK_CHANNEL_STATE && desc.kind != PLAYBACK_CHANNEL_EVENT) return 0;

    auto const nameView = validateChannelName(desc.name);
    if (!nameView) return 0;

    uint32_t handle = 0;
    std::vector<std::pair<int64_t, ActiveModState>> catchUpRecords;
    {
        std::scoped_lock lock(mMutex);
        if (mNameToHandle.find(*nameView) != mNameToHandle.end()) {
            return 0;
        }

        uint32_t candidate = mNextHandle;
        do {
            if (candidate == 0) candidate = 1;
            if (!mChannels.contains(candidate)) {
                handle      = candidate;
                mNextHandle = candidate + 1;
                if (mNextHandle == 0) mNextHandle = 1;
                break;
            }
            ++candidate;
        } while (candidate != mNextHandle);

        if (handle == 0) return 0;

        std::string name(*nameView);
        RegisteredChannel channel;
        channel.name     = name;
        channel.kind     = desc.kind;
        channel.version  = desc.version;
        channel.userData = desc.userData;
        channel.onRecord = desc.onRecord;
        channel.onReset  = desc.onReset;

        mChannels.emplace(handle, std::move(channel));
        mNameToHandle.emplace(name, handle);

        if (mReplayActive && desc.kind == PLAYBACK_CHANNEL_STATE && desc.onRecord != nullptr) {
            if (auto const stateIt = mActiveStates.find(name); stateIt != mActiveStates.end()) {
                catchUpRecords.reserve(stateIt->second.size());
                for (auto const& [actorId, activeState] : stateIt->second) {
                    catchUpRecords.emplace_back(actorId, activeState);
                }
            }
        }
    }

    if (!catchUpRecords.empty()) {
        std::sort(
            catchUpRecords.begin(),
            catchUpRecords.end(),
            [](auto const& a, auto const& b) { return a.first < b.first; }
        );
        struct CatchUpScopeGuard {
            std::atomic<uint32_t>& depth;

            explicit CatchUpScopeGuard(std::atomic<uint32_t>& d) noexcept : depth(d) {
                depth.fetch_add(1, std::memory_order_acq_rel);
            }
            ~CatchUpScopeGuard() { depth.fetch_sub(1, std::memory_order_acq_rel); }

            CatchUpScopeGuard(CatchUpScopeGuard const&)            = delete;
            CatchUpScopeGuard& operator=(CatchUpScopeGuard const&) = delete;
        } const catchUpGuard{mLateJoinCatchUpDepth};
        for (size_t i = 0; i < catchUpRecords.size(); ++i) {
            if (i > 0) {
                std::scoped_lock lock(mMutex);
                if (!mChannels.contains(handle)) break;
            }
            auto const& [actorId, activeState] = catchUpRecords[i];
            PlaybackRecord record{};
            record.structSize     = sizeof(PlaybackRecord);
            record.flags          = PLAYBACK_RECORD_BASELINE | PLAYBACK_RECORD_CATCH_UP;
            record.tick           = activeState.tick;
            record.actorRuntimeId = actorId;
            record.channelVersion = activeState.channelVersion;
            record.size           = static_cast<uint32_t>(activeState.bytes.size());
            record.data           = activeState.bytes.empty() ? nullptr : activeState.bytes.data();
            desc.onRecord(desc.userData, &record);
        }
    }

    return handle;
}

void ModDataRegistry::unregisterChannel(uint32_t handle) {
    if (handle == 0) return;
    std::scoped_lock lock(mMutex);
    auto const       it = mChannels.find(handle);
    if (it == mChannels.end()) return;
    mNameToHandle.erase(it->second.name);
    mChannels.erase(it);
}

std::optional<ModDataRegistry::RegisteredChannelInfo> ModDataRegistry::lookupChannel(uint32_t handle) const {
    if (handle == 0) return std::nullopt;
    std::scoped_lock lock(mMutex);
    auto const       it = mChannels.find(handle);
    if (it == mChannels.end()) return std::nullopt;
    return RegisteredChannelInfo{it->second.name, it->second.kind, it->second.version};
}

void ModDataRegistry::clearReplayStateAndNotify(bool keepReplayActive) {
    std::vector<ResetCallback> callbacks;
    {
        std::scoped_lock lock(mMutex);
        mReplayActive = keepReplayActive;
        mActiveStates.clear();
        callbacks.reserve(mChannels.size());
        for (auto const& [handle, channel] : mChannels) {
            (void)handle;
            if (channel.onReset != nullptr) {
                callbacks.push_back({channel.onReset, channel.userData});
            }
        }
    }

    for (auto const& callback : callbacks) {
        callback.fn(callback.userData);
    }
}

void ModDataRegistry::beginReplaySession() { clearReplayStateAndNotify(true); }

void ModDataRegistry::resetReplayChannels() {
    std::vector<ResetCallback> callbacks;
    {
        std::scoped_lock lock(mMutex);
        mActiveStates.clear();
        callbacks.reserve(mChannels.size());
        for (auto const& [handle, channel] : mChannels) {
            (void)handle;
            if (channel.onReset != nullptr) {
                callbacks.push_back({channel.onReset, channel.userData});
            }
        }
    }

    for (auto const& callback : callbacks) {
        callback.fn(callback.userData);
    }
}

void ModDataRegistry::endReplaySession() { clearReplayStateAndNotify(false); }

void ModDataRegistry::deliverModRecord(
    std::string_view         channelName,
    uint32_t                 channelKind,
    uint32_t                 channelVersion,
    int64_t                  tick,
    int64_t                  actorRuntimeId,
    uint32_t                 recordFlags,
    std::span<uint8_t const> payload
) {
    PlaybackRecordFn onRecord = nullptr;
    void*            userData = nullptr;
    {
        std::scoped_lock lock(mMutex);
        if (mReplayActive && channelKind == PLAYBACK_CHANNEL_STATE) {
            auto stateIt = mActiveStates.find(channelName);
            if (stateIt == mActiveStates.end()) {
                stateIt = mActiveStates.emplace(std::string(channelName), std::unordered_map<int64_t, ActiveModState>{})
                              .first;
            }
            ActiveModState state;
            state.tick           = tick;
            state.channelVersion = channelVersion;
            state.bytes.assign(payload.begin(), payload.end());
            stateIt->second.insert_or_assign(actorRuntimeId, std::move(state));
        }

        if (auto const nameIt = mNameToHandle.find(channelName); nameIt != mNameToHandle.end()) {
            if (auto const chanIt = mChannels.find(nameIt->second); chanIt != mChannels.end()) {
                onRecord = chanIt->second.onRecord;
                userData = chanIt->second.userData;
            }
        }
    }

    if (onRecord != nullptr) {
        PlaybackRecord record{};
        record.structSize     = sizeof(PlaybackRecord);
        record.flags          = recordFlags;
        record.tick           = tick;
        record.actorRuntimeId = actorRuntimeId;
        record.channelVersion = channelVersion;
        record.size           = static_cast<uint32_t>(payload.size());
        record.data           = payload.empty() ? nullptr : payload.data();
        onRecord(userData, &record);
    }
}

} // namespace playback::integration
