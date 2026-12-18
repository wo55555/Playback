#pragma once

#include "playback/utils/Log.h"

#include <initializer_list>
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

    void add(HookSlot slot) { mSlots.push_back(slot); }

    template <typename HookType>
    void add(char const* name) {
        mSlots.push_back(makeHookSlot<HookType>(name));
    }

    // Installs all slots symmetrically; on any failure, rolls back every slot installed in reverse order.
    bool install(char const* logPrefix) {
        bool allOk = true;
        for (auto& slot : mSlots) {
            if (!slot.installed && slot.hook != nullptr) {
                slot.installed = slot.hook();
                if (!slot.installed) {
                    playback::log::warn(game::activeContext(), "{}: failed to hook {}", logPrefix, slot.name ? slot.name : "<unnamed>");
                    allOk = false;
                    break;
                }
            }
        }
        if (!allOk) {
            (void)uninstall();
        }
        return allOk;
    }

    // Attempts to install all slots without rolling back already-installed ones on individual failure.
    bool installAll(char const* logPrefix) {
        bool allOk = true;
        for (auto& slot : mSlots) {
            if (!slot.installed && slot.hook != nullptr) {
                slot.installed = slot.hook();
                if (!slot.installed) {
                    playback::log::warn(game::activeContext(), "{}: failed to hook {}", logPrefix, slot.name ? slot.name : "<unnamed>");
                    allOk = false;
                }
            }
        }
        return allOk;
    }

    [[nodiscard]] bool uninstall() {
        bool allOk = true;
        for (auto it = mSlots.rbegin(); it != mSlots.rend(); ++it) {
            if (!it->installed) continue;
            if (it->unhook && it->unhook()) {
                it->installed = false;
            } else {
                playback::log::warn(game::activeContext(), "Failed to unhook {}", it->name ? it->name : "<unnamed>");
                allOk = false;
            }
        }
        return allOk;
    }

    [[nodiscard]] bool anyInstalled() const noexcept {
        for (auto const& slot : mSlots) {
            if (slot.installed) return true;
        }
        return false;
    }

    [[nodiscard]] bool allInstalled() const noexcept {
        for (auto const& slot : mSlots) {
            if (!slot.installed) return false;
        }
        return !mSlots.empty();
    }

    [[nodiscard]] bool empty() const noexcept { return mSlots.empty(); }

private:
    std::vector<HookSlot> mSlots;
};

} // namespace playback::game
