#include "playback/platform/android/mc/ClientInternal.h"

#include "playback/audio/AudioHooks.h"
#include "playback/platform/android/audio/AndroidAudioHooks.h"
#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/utils/Log.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <utility>

namespace playback::platform::android {

using namespace detail;

// Sound capture and non-real-time updates

SoundSystemFmodTargets AndroidGameRuntime::soundSystemFmodTargets() const noexcept {
    std::lock_guard lock(mLifecycleMutex);
    auto const&     a = mAnchors;
    if (!mInitialized || mStopping.load(std::memory_order_acquire) || !a.mcpeFound || !a.loadBias) return {};
    // Live anchors already include the loaded image's bias.
    auto target = [&](uintptr_t va) -> uintptr_t { return isCodePtrInImage(va, a) ? mc::stripTag(va) : 0; };
    return {
        target(a.ssfUpdateVa),
        target(a.ssfUpdateThunkVa),
        target(a.ssfEnableVa),
        target(a.ssfSetOutputDeviceVa),
        target(a.ssfStreamPauseVa),
        target(a.ssfLoadFromMemoryVa),
        a.ssfFmodSystemOff,
        a.ssfEnabledOff,
    };
}

bool AndroidGameRuntime::onSsfLoadFromMemory(void* ssf, void const* corePath, char const* data, uint64_t size) {
    DetourDepthGuard depthGuard(mActiveDetours);
    auto const       orig = reinterpret_cast<SsfLoadFromMemoryFn>(loadOrigPtr(mOrigSsfLoadFromMemory));
    if (!orig) return false;
    auto const session = worldSessionId();
    bool const loaded  = orig(ssf, corePath, data, size);
    auto const* cleanPath = reinterpret_cast<std::string const*>(mc::stripTag(corePath));
    if (!session || !isSanePtr(cleanPath) || mStopping.load() || mReplayIsolationActive.load()) return loaded;
    try {
        // Core::Path starts with a libc++ string. Own both borrowed inputs until playAt.
        constexpr size_t maxBytes     = 16u * 1024u * 1024u;
        constexpr size_t maxPathBytes = 4096u;
        auto const& path = *cleanPath;
        if (path.empty() || path.size() > maxPathBytes) return loaded;
        std::lock_guard lock(mMemorySoundRecordMutex);
        if (!mMemorySoundRecordCallback || session != worldSessionId()) return loaded;
        std::erase_if(mPendingMemorySounds, [&](auto const& item) {
            return item.session != session || (item.system == ssf && item.path == path);
        });
        if (!loaded || !data || !size || size > maxBytes - path.size()) return loaded;
        size_t total = static_cast<size_t>(size) + path.size();
        for (auto const& item : mPendingMemorySounds) total += item.bytes.size() + item.path.size();
        while (total > maxBytes || mPendingMemorySounds.size() >= 64) {
            auto const& oldest = mPendingMemorySounds.front();
            total -= oldest.bytes.size() + oldest.path.size();
            mPendingMemorySounds.pop_front();
        }
        auto const* bytes = reinterpret_cast<uint8_t const*>(data);
        mPendingMemorySounds.push_back({ssf, session, path, {bytes, bytes + size}});
    } catch (...) {
        playback::log::warn(game::activeContext(), "AndroidGameRuntime: memory sound buffering failed");
    }
    return loaded;
}

uint64_t AndroidGameRuntime::onSsfPlayAt(
    void* ssf, void const* soundPath, void const* soundEvent, void const* eventName, uint64_t soundHandle,
    float x, float y, float z, float volume, float pitch, bool is3D, float minDistance, float maxDistance,
    bool useLegacyMaxDistance, bool isTTS, SsfServerSoundHandleOpt serverSoundHandle, int32_t loopCount,
    float volumeBase
) {
    DetourDepthGuard depthGuard(mActiveDetours);
    auto const orig = reinterpret_cast<SsfPlayAtFn>(loadOrigPtr(mOrigSsfPlayAt));
    if (!orig) return UINT64_MAX;
    auto const* cleanPath = reinterpret_cast<std::string const*>(mc::stripTag(soundPath));
    if (!mStopping.load() && isSanePtr(cleanPath)) {
        try {
            PendingMemorySound sound;
            MemorySoundRecordCallback cb;
            {
                std::lock_guard lock(mMemorySoundRecordMutex);
                auto& pending = mPendingMemorySounds;
                auto const it = std::find_if(pending.begin(), pending.end(), [&](auto const& item) {
                    return item.system == ssf && item.path == *cleanPath;
                });
                if (it != pending.end()) {
                    sound = std::move(*it);
                    pending.erase(it);
                    if (sound.session == worldSessionId() && !mReplayIsolationActive.load())
                        cb = mMemorySoundRecordCallback;
                }
            }
            if (cb) {
                // The shared Windows event stores the spatial flag and distances, but has no XYZ fields.
                game::MemorySoundEvent capture{
                    {}, sound.path, sound.bytes, is3D, minDistance, maxDistance, volume, pitch, useLegacyMaxDistance, isTTS
                };
                capture.guard.sessionId = sound.session;
                cb(capture);
            }
        } catch (...) {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: memory sound recording callback failed");
        }
    }
    return orig(
        ssf, soundPath, soundEvent, eventName, soundHandle, x, y, z, volume, pitch, is3D, minDistance, maxDistance,
        useLegacyMaxDistance, isTTS, serverSoundHandle, loopCount, volumeBase
    );
}

bool AndroidGameRuntime::setFmodNrtHooksEnabled(bool enable) {
    if (!enable) {
        mFmodGateUpdateFloat.store(false, std::memory_order_release);
        mFmodGateSystemUpdate.store(false, std::memory_order_release);
        mFmodSkipStreamPauseWait.store(false, std::memory_order_release);
        std::lock_guard lock(mFmodNrtMutex);
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
        if (mHookOwner) {
            mHookOwner->ssfStreamPauseHook.reset();
            mHookOwner->ssfUpdateThunkHook.reset();
            mHookOwner->ssfUpdateHook.reset();
        }
#endif
        mSsfStreamPauseHooked.store(false, std::memory_order_release);
        mSsfUpdateThunkHooked.store(false, std::memory_order_release);
        mSsfUpdateHooked.store(false, std::memory_order_release);
        mFmodNrtHooked.store(false, std::memory_order_release);
        return true;
    }

    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }

    std::lock_guard lock(mFmodNrtMutex);
    if (mFmodNrtHooked.load(std::memory_order_acquire)) {
        return true;
    }

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    AndroidGameAnchors anchorsCopy;
    bool               initialized = false;
    {
        std::lock_guard lifecycleLock(mLifecycleMutex);
        initialized = mInitialized;
        anchorsCopy = mDetourAnchors;
    }
    if (!initialized || mStopping.load(std::memory_order_acquire) || !mHookOwner) {
        return false;
    }

    auto rollback = [&]() {
        mHookOwner->ssfStreamPauseHook.reset();
        mHookOwner->ssfUpdateThunkHook.reset();
        mHookOwner->ssfUpdateHook.reset();
        mSsfStreamPauseHooked.store(false, std::memory_order_release);
        mSsfUpdateThunkHooked.store(false, std::memory_order_release);
        mSsfUpdateHooked.store(false, std::memory_order_release);
        mFmodNrtHooked.store(false, std::memory_order_release);
    };

    bool const updateOk = mSsfUpdateHooked.load(std::memory_order_acquire)
                       || installDetour(
                              anchorsCopy.ssfUpdateVa,
                              anchorsCopy,
                              hookEntry<&ssfUpdateDetour>(),
                              mOrigSsfUpdate,
                              mHookOwner->ssfUpdateHook,
                              mSsfUpdateHooked,
                              "SoundSystemFMOD::update"
                       );
    bool const thunkOk = mSsfUpdateThunkHooked.load(std::memory_order_acquire)
                      || installDetour(
                             anchorsCopy.ssfUpdateThunkVa,
                             anchorsCopy,
                             hookEntry<&ssfUpdateThunkDetour>(),
                             mOrigSsfUpdateThunk,
                             mHookOwner->ssfUpdateThunkHook,
                             mSsfUpdateThunkHooked,
                             "SoundSystemFMOD::updateThunk"
                      );
    bool const streamPauseOk = mSsfStreamPauseHooked.load(std::memory_order_acquire)
                            || installDetour(
                                   anchorsCopy.ssfStreamPauseVa,
                                   anchorsCopy,
                                   hookEntry<&ssfStreamPauseDetour>(),
                                   mOrigSsfStreamPause,
                                   mHookOwner->ssfStreamPauseHook,
                                   mSsfStreamPauseHooked,
                                   "SoundSystemFMOD::streamPause"
                            );

    if (updateOk && thunkOk && streamPauseOk) {
        mFmodNrtHooked.store(true, std::memory_order_release);
        playback::log::info(game::activeContext(), "AndroidGameRuntime: installed SoundSystemFMOD NRT hooks");
        return true;
    }

    playback::log::warn(
        game::activeContext(),
        "AndroidGameRuntime: FMOD NRT hooks incomplete (update={}, updateThunk={}, streamPause={}); rolling back",
        updateOk,
        thunkOk,
        streamPauseOk
    );
    rollback();
    return false;
#else
    playback::log::warn(
        game::activeContext(),
        "AndroidGameRuntime: FMOD NRT hooks unavailable without preloader hook backend"
    );
    return false;
#endif
}

bool AndroidGameRuntime::isFmodNrtHooksInstalled() const noexcept {
    playback::audio::hooks::FmodCallScope scope;
    return scope && playback::audio::hooks::origUpdateFn() != nullptr
        && playback::audio::hooks::origUpdateFloatFn() != nullptr;
}

void AndroidGameRuntime::setFmodGateUpdateFloat(bool gate) noexcept {
    mFmodGateUpdateFloat.store(gate, std::memory_order_release);
}

void AndroidGameRuntime::setFmodGateSystemUpdate(bool gate) noexcept {
    mFmodGateSystemUpdate.store(gate, std::memory_order_release);
}

void AndroidGameRuntime::setFmodSkipStreamPauseWait(bool skip) noexcept {
    mFmodSkipStreamPauseWait.store(skip, std::memory_order_release);
}

void* AndroidGameRuntime::currentSoundSystemFmod() const noexcept {
    return mSoundSystemFmod.load(std::memory_order_acquire);
}

void* AndroidGameRuntime::currentFmodSystem() const noexcept { return mFmodSystem.load(std::memory_order_acquire); }

bool AndroidGameRuntime::isSoundSystemFmodEnabled() const noexcept {
    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }
    void* const   ssf = mSoundSystemFmod.load(std::memory_order_acquire);
    int32_t const off = mDetourAnchors.ssfEnabledOff;
    if (!isSanePtr(ssf) || off < 0) {
        return false;
    }
    return readField<uint8_t>(ssf, off) != 0u;
}

bool AndroidGameRuntime::driveSoundSystemFmodUpdate(float dt) noexcept {
    TrampolineLease lease;
    if (mStopping.load(std::memory_order_acquire)) {
        return false;
    }
    void* const ssf  = mSoundSystemFmod.load(std::memory_order_acquire);
    auto const  orig = reinterpret_cast<SsfUpdateFn>(loadOrigPtr(mOrigSsfUpdate));
    if (!isSanePtr(ssf) || orig == nullptr) {
        return false;
    }
    FmodDriveScopeGuard const driveGuard;
    orig(ssf, dt);
    return true;
}

int AndroidGameRuntime::driveFmodSystemUpdate() noexcept {
    TrampolineLease lease;
    if (mStopping.load(std::memory_order_acquire)) {
        return -1;
    }
    void* const ssf  = mSoundSystemFmod.load(std::memory_order_acquire);
    auto const  orig = reinterpret_cast<SsfUpdateThunkFn>(loadOrigPtr(mOrigSsfUpdateThunk));
    if (!isSanePtr(ssf) || orig == nullptr) {
        return -1;
    }
    FmodDriveScopeGuard const driveGuard;
    return orig(ssf);
}

void AndroidGameRuntime::captureSoundSystemFmod(void* ssf) noexcept {
    if (!isSanePtr(ssf)) {
        return;
    }
    mSoundSystemFmod.store(ssf, std::memory_order_release);
    int32_t const sysOff = mDetourAnchors.ssfFmodSystemOff;
    if (sysOff >= 0) {
        void* const fmodSys = readField<void*>(ssf, sysOff);
        mFmodSystem.store(isSanePtr(fmodSys) ? fmodSys : nullptr, std::memory_order_release);
    }
}

void AndroidGameRuntime::onSsfUpdate(void* ssf, float dt) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire)) {
        captureSoundSystemFmod(ssf);
        if (mFmodGateUpdateFloat.load(std::memory_order_acquire) && !gDrivingFmodNrtUpdate) {
            return;
        }
    }

    auto orig = reinterpret_cast<SsfUpdateFn>(loadOrigPtr(mOrigSsfUpdate));
    if (orig) {
        orig(ssf, dt);
    }
}

int AndroidGameRuntime::onSsfUpdateThunk(void* ssf) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire)) {
        captureSoundSystemFmod(ssf);
        if (mFmodGateSystemUpdate.load(std::memory_order_acquire) && !gDrivingFmodNrtUpdate) {
            return 0;
        }
    }

    auto orig = reinterpret_cast<SsfUpdateThunkFn>(loadOrigPtr(mOrigSsfUpdateThunk));
    return orig ? orig(ssf) : 0;
}

uintptr_t AndroidGameRuntime::onSsfStreamPause(void* ssf, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire) && mFmodSkipStreamPauseWait.load(std::memory_order_acquire)) {
        return 0;
    }

    auto orig = reinterpret_cast<SsfStreamPauseFn>(loadOrigPtr(mOrigSsfStreamPause));
    return orig ? orig(ssf, a1, a2, a3) : 0;
}

} // namespace playback::platform::android
