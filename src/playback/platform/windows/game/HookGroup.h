#pragma once

#include "playback/utils/Log.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace playback::game {

struct HookSlot {
    char const* name{};
    bool (*hook)(){};
    bool (*unhook)(){};
    bool installed{};
};

template <typename HookType>
[[nodiscard]] inline HookSlot makeHookSlot(char const* name) noexcept {
    return HookSlot{
        name,
        []() { return HookType::hook() == 0; },
        []() { return static_cast<bool>(HookType::unhook()); },
        false,
    };
}

class HookGroup {
public:
    HookGroup() = default;
    explicit HookGroup(std::initializer_list<HookSlot> slots) : mSlots(slots) {}
    explicit HookGroup(std::vector<HookSlot> slots) : mSlots(std::move(slots)) {}

    // Factory return only: move before publishing the group to callbacks.
    HookGroup(HookGroup&& other) noexcept
    : mSlots(std::move(other.mSlots)), mCleanupPending(other.mCleanupPending), mStopping(other.mStopping.load()) {}

    struct CallLease {
        CallLease(CallLease const&) = delete;
        CallLease& operator=(CallLease const&) = delete;
        ~CallLease() {
            if (mGroup) mGroup->mActiveCalls.fetch_sub(1, std::memory_order_release);
        }
        explicit operator bool() const noexcept { return mGroup != nullptr; }

    private:
        friend class HookGroup;
        explicit CallLease(HookGroup& group) noexcept {
            if (group.mStopping.load(std::memory_order_acquire)) return;
            group.mActiveCalls.fetch_add(1, std::memory_order_relaxed);
            // Pair with the stop fence so admission and drain cannot both miss each other.
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (group.mStopping.load(std::memory_order_acquire)) {
                group.mActiveCalls.fetch_sub(1, std::memory_order_release);
                return;
            }
            mGroup = &group;
        }
        HookGroup* mGroup{};
    };

    [[nodiscard]] CallLease tryEnter() noexcept { return CallLease(*this); }

    [[nodiscard]] bool waitForActiveCalls(std::chrono::milliseconds timeout = std::chrono::milliseconds{1000}) const noexcept {
        auto const start = std::chrono::steady_clock::now();
        while (mActiveCalls.load(std::memory_order_acquire)) {
            if (std::chrono::steady_clock::now() - start >= timeout) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        return true;
    }

    void add(HookSlot slot) {
        std::lock_guard lifecycle(mLifecycle);
        std::lock_guard lock(mMutex);
        mSlots.push_back(slot);
    }

    template <typename HookType>
    void add(char const* name) {
        add(makeHookSlot<HookType>(name));
    }

    // Installs all slots symmetrically; on any failure, rolls back every slot installed in reverse order.
    bool install(char const* logPrefix) {
        return installSlots(logPrefix, true);
    }

    // Attempts to install all slots without rolling back already-installed ones on individual failure.
    bool installAll(char const* logPrefix) {
        return installSlots(logPrefix, false);
    }

    [[nodiscard]] bool uninstall(std::chrono::milliseconds drainTimeout = std::chrono::milliseconds{1000}) {
        std::lock_guard lifecycle(mLifecycle);
        return uninstallLocked(drainTimeout);
    }

    [[nodiscard]] bool anyInstalled() const noexcept {
        std::lock_guard lock(mMutex);
        for (auto const& slot : mSlots) {
            if (slot.installed) return true;
        }
        return false;
    }

    [[nodiscard]] bool allInstalled() const noexcept {
        std::lock_guard lock(mMutex);
        for (auto const& slot : mSlots) {
            if (!slot.installed) return false;
        }
        return !mSlots.empty();
    }

    [[nodiscard]] bool empty() const noexcept {
        std::lock_guard lock(mMutex);
        return mSlots.empty();
    }

private:
    bool installSlots(char const* logPrefix, bool rollback) {
        std::lock_guard lifecycle(mLifecycle);
        if (mCleanupPending || mActiveCalls.load(std::memory_order_acquire) != 0) {
            playback::log::warn(game::activeContext(), "{}: cannot install while cleanup or callbacks are pending", logPrefix);
            return false;
        }
        mStopping.store(false, std::memory_order_release);
        bool allOk = true;
        for (auto& slot : mSlots) {
            if (slot.installed || !slot.hook) continue;
            if (slot.hook()) {
                std::lock_guard lock(mMutex);
                slot.installed = true;
                continue;
            }
            playback::log::warn(game::activeContext(), "{}: failed to hook {}", logPrefix, slot.name ? slot.name : "<unnamed>");
            allOk = false;
            if (rollback) {
                (void)uninstallLocked(std::chrono::milliseconds{1000});
                break;
            }
        }
        return allOk;
    }

    bool uninstallLocked(std::chrono::milliseconds timeout) {
        mStopping.store(true, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        bool allOk = true;
        for (auto it = mSlots.rbegin(); it != mSlots.rend(); ++it) {
            if (!it->installed) continue;
            if (it->unhook && it->unhook()) {
                std::lock_guard lock(mMutex);
                it->installed = false;
            } else {
                playback::log::warn(game::activeContext(), "Failed to unhook {}", it->name ? it->name : "<unnamed>");
                allOk = false;
            }
        }
        bool const drained = waitForActiveCalls(timeout);
        if (!drained) playback::log::warn(game::activeContext(), "Timed out draining hook callbacks");
        mCleanupPending = !allOk || !drained;
        return !mCleanupPending;
    }

    // Writers take both locks. Callbacks may query state, but must not mutate the group.
    std::mutex mLifecycle;
    mutable std::mutex mMutex;
    std::vector<HookSlot> mSlots;
    bool mCleanupPending{}; // Protected by mLifecycle; only a successful uninstall clears it.
    std::atomic<bool> mStopping{false};
    std::atomic<std::uint32_t> mActiveCalls{0};
};

} // namespace playback::game
