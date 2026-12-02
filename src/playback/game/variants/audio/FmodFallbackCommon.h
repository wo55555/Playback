#pragma once

#include "playback/game/sym/GameSymbols.h"
#include "playback/game/variants/audio/AudioHooksVariant.h"
#include "playback/ports/PlatformHost.h"
#include "playback/profiles/TargetProfile.h"

#include "ll/api/memory/Hook.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace playback::game::variants::detail {

using StreamPauseFallbackFn = uint64_t (*)(void* soundSystem, uint64_t key);

inline std::atomic<SkipStreamPauseWaitCallback> gSkipStreamPauseWaitFallback{nullptr};
inline void*                                    gStreamPauseFallbackTarget{};
inline ll::memory::FuncPtr                      gStreamPauseFallbackOriginal{};
inline bool                                     gStreamPauseFallbackInstalled{};

inline uint64_t streamPauseFallbackDetour(void* soundSystem, uint64_t key) {
    auto const cb = gSkipStreamPauseWaitFallback.load(std::memory_order_acquire);
    if (cb && cb()) return 0;
    return reinterpret_cast<StreamPauseFallbackFn>(gStreamPauseFallbackOriginal)(soundSystem, key);
}

// The RVAs belong to one game build; the vtable slot must point at the function, otherwise this is another build.
inline void* resolveSoundSystemSlot(uintptr_t vtableRva, size_t slotIndex, uintptr_t fnRva, char const* name) {
    if (vtableRva == 0 || fnRva == 0) return nullptr;
    auto const      image   = game::sym::verifiedGameImage();
    uintptr_t const slotRva = vtableRva + slotIndex * sizeof(void*);
    if (!image.base || slotRva + sizeof(void*) > image.size || fnRva >= image.size) {
        ports::logWarn("Export audio hooks: {} RVA is outside this game image", name);
        return nullptr;
    }
    uintptr_t const slot = *reinterpret_cast<uintptr_t const*>(image.base + slotRva);
    if (slot != image.base + fnRva) {
        ports::logWarn(
            "Export audio hooks: {} vtable slot mismatch (slot rva=0x{:X}); unsupported game build",
            name,
            slot - image.base
        );
        return nullptr;
    }
    return reinterpret_cast<void*>(slot);
}

// Resolves the Ore UI stream pause target according to the active target profile's lookup strategy.
inline void* resolveStreamPause(profiles::AudioHooksProfile const& cfg) {
    switch (cfg.streamPauseLookup) {
    case profiles::StreamPauseLookup::None:
        return nullptr;
    case profiles::StreamPauseLookup::VtableSlot:
        return resolveSoundSystemSlot(
            cfg.soundSystemFmodVtableRva,
            cfg.streamPauseSlot,
            cfg.streamPauseRva,
            "stream pause"
        );
    case profiles::StreamPauseLookup::JumpThunk: {
        auto const image = game::sym::verifiedGameImage();
        if (!image.base || cfg.streamPauseSiteRva + 9 > image.size || cfg.streamPauseRva >= image.size) {
            return nullptr;
        }
        auto const*                      thunk = reinterpret_cast<uint8_t const*>(image.base + cfg.streamPauseSiteRva);
        constexpr std::array<uint8_t, 5> Expected{0x48, 0x83, 0xC1, 0x18, 0xE9};
        if (std::memcmp(thunk, Expected.data(), Expected.size()) != 0) {
            ports::logWarn("Export audio hooks: stream pause thunk bytes differ; unsupported game build");
            return nullptr;
        }
        int32_t rel = 0;
        std::memcpy(&rel, thunk + 5, sizeof(rel));
        uintptr_t const target = image.base + cfg.streamPauseSiteRva + 9 + intptr_t(rel);
        if (target != image.base + cfg.streamPauseRva) {
            ports::logWarn("Export audio hooks: stream pause thunk target mismatch (rva=0x{:X})", target - image.base);
            return nullptr;
        }
        return reinterpret_cast<void*>(target);
    }
    case profiles::StreamPauseLookup::DirectCallSite: {
        auto const image = game::sym::verifiedGameImage();
        if (!image.base || cfg.streamPauseSiteRva + 12 > image.size || cfg.streamPauseRva >= image.size) {
            return nullptr;
        }
        auto const*                      site = reinterpret_cast<uint8_t const*>(image.base + cfg.streamPauseSiteRva);
        constexpr std::array<uint8_t, 8> Expected{0x48, 0x83, 0xC1, 0x18, 0x48, 0x8B, 0x13, 0xE8};
        if (std::memcmp(site, Expected.data(), Expected.size()) != 0) {
            ports::logWarn("Export audio hooks: stream pause call site bytes differ; unsupported game build");
            return nullptr;
        }
        int32_t rel = 0;
        std::memcpy(&rel, site + 8, sizeof(rel));
        uintptr_t const target = image.base + cfg.streamPauseSiteRva + 12 + intptr_t(rel);
        if (target != image.base + cfg.streamPauseRva) {
            ports::logWarn("Export audio hooks: stream pause call target mismatch (rva=0x{:X})", target - image.base);
            return nullptr;
        }
        return reinterpret_cast<void*>(target);
    }
    }
    return nullptr;
}

inline SoundSystemFmodTargets resolveSoundSystemFmodTargetsFallback() {
    auto const& audioCfg = profiles::activeTargetProfile().audioHooks;
    return SoundSystemFmodTargets{
        resolveSoundSystemSlot(
            audioCfg.soundSystemFmodVtableRva,
            audioCfg.updateFloatSlot,
            audioCfg.updateFloatRva,
            "update(float)"
        ),
        resolveSoundSystemSlot(
            audioCfg.soundSystemFmodVtableRva,
            audioCfg.enableSlot,
            audioCfg.enableRva,
            "enable"
        ),
        resolveSoundSystemSlot(
            audioCfg.soundSystemFmodVtableRva,
            audioCfg.setOutputDeviceSlot,
            audioCfg.setOutputDeviceRva,
            "setOutputDevice"
        ),
        resolveStreamPause(audioCfg),
    };
}

inline void setSkipStreamPauseWaitCallbackFallback(SkipStreamPauseWaitCallback callback) noexcept {
    gSkipStreamPauseWaitFallback.store(callback, std::memory_order_release);
}

inline bool installStreamPauseHookFallback(void* target) {
    if (gStreamPauseFallbackInstalled) return true;
    if (!target) {
        ports::logWarn("Export audio hooks: {} not found", "stream pause");
        return false;
    }
    if (ll::memory::hook(
            target,
            ll::memory::toFuncPtr(&streamPauseFallbackDetour),
            &gStreamPauseFallbackOriginal,
            ll::memory::HookPriority::Normal
        )
        != 0) {
        ports::logWarn("Export audio hooks: unable to hook {}", "stream pause");
        return false;
    }
    gStreamPauseFallbackTarget    = target;
    gStreamPauseFallbackInstalled = true;
    return true;
}

inline void uninstallStreamPauseHookFallback() {
    if (gStreamPauseFallbackInstalled
        && ll::memory::unhook(gStreamPauseFallbackTarget, ll::memory::toFuncPtr(&streamPauseFallbackDetour))) {
        gStreamPauseFallbackInstalled = false;
    }
}

} // namespace playback::game::variants::detail
