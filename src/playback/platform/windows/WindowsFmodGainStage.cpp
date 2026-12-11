#include "playback/platform/windows/WindowsFmodGainStage.h"

#if defined(_WIN32)

#include "playback/audio/AudioHooks.h"
#include "playback/audio/FmodMinimal.h"
#include "playback/ports/PlatformHost.h"

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>

namespace playback::platform::windows {

namespace {

using namespace playback::audio::fmod;

// Read by the mixer thread.
std::atomic<float> gGain{1.0f};

// The gain moves across one block instead of jumping, so muting does not click.
FMOD_RESULT PB_F_CALLBACK
gainRead(FMOD_DSP_STATE*, float* in, float* out, unsigned int length, int inchannels, int* outchannels) {
    static float current = 1.0f;
    *outchannels         = inchannels;
    if (!out || inchannels <= 0 || length == 0) return FMOD_OK;
    float const target = gGain.load(std::memory_order_relaxed);
    if (!in) {
        std::memset(out, 0, size_t(length) * size_t(inchannels) * sizeof(float));
        current = target;
        return FMOD_OK;
    }
    float const step = (target - current) / float(length);
    for (unsigned int i = 0; i < length; ++i) {
        current             += step;
        float const* source  = in + size_t(i) * size_t(inchannels);
        float*       dest    = out + size_t(i) * size_t(inchannels);
        for (int c = 0; c < inchannels; ++c) dest[c] = source[c] * current;
    }
    current = target;
    return FMOD_OK;
}

void attachDsp(CApi const& api, void* system, void*& dspSystem, void*& masterOut, void*& dspOut) {
    if (!system || !api.getMasterChannelGroup || !api.createDSP || !api.groupAddDSP || !api.dspRelease) return;
    void* master = nullptr;
    if (api.getMasterChannelGroup(system, &master) != 0 || !master) return;

    FMOD_DSP_DESCRIPTION desc = {};
    desc.pluginsdkversion     = FMOD_PLUGIN_SDK_VERSION;
    std::snprintf(desc.name, sizeof(desc.name), "PlaybackPreviewGain");
    desc.numinputbuffers  = 1;
    desc.numoutputbuffers = 1;
    desc.read             = &gainRead;

    void* dsp = nullptr;
    if (api.createDSP(system, &desc, &dsp) != 0 || !dsp) return;
    // HEAD is the output end of the chain: after the game's own fader, and after the export capture at TAIL.
    if (api.groupAddDSP(master, FMOD_CHANNELCONTROL_DSP_HEAD, dsp) != 0) {
        api.dspRelease(dsp);
        return;
    }
    dspSystem = system;
    masterOut = master;
    dspOut    = dsp;
}

void detachDsp(CApi const& api, void*& dspSystem, void*& master, void*& dsp) {
    if (dsp) {
        if (master && api.groupRemoveDSP) api.groupRemoveDSP(master, dsp);
        if (api.dspRelease) api.dspRelease(dsp);
    }
    dsp       = nullptr;
    master    = nullptr;
    dspSystem = nullptr;
}

} // namespace

void WindowsFmodGainStage::applyGain(float targetGain, bool allowStageChange) {
    gGain.store(targetGain, std::memory_order_relaxed);

    if (!allowStageChange) return;
    auto const& api    = audio::hooks::fmodApi();
    void* const system = audio::hooks::currentSystem();
    if (mDsp && system != mDspSystem) {
        // A rebuilt FMOD system took the old DSP with it.
        mDsp       = nullptr;
        mMaster    = nullptr;
        mDspSystem = nullptr;
    }
    if (targetGain != 1.0f && !mDsp) {
        if (!system || mAttachFailed) return;
        attachDsp(api, system, mDspSystem, mMaster, mDsp);
        if (!mDsp) {
            mAttachFailed = true;
            ports::logWarn("Preview audio: unable to add the gain stage; preview volume and mute are unavailable");
        }
    } else if (targetGain == 1.0f && mDsp) {
        detachDsp(api, mDspSystem, mMaster, mDsp);
    }
}

void WindowsFmodGainStage::reset() {
    gGain.store(1.0f, std::memory_order_relaxed);
    detachDsp(audio::hooks::fmodApi(), mDspSystem, mMaster, mDsp);
    mAttachFailed = false;
}

} // namespace playback::platform::windows

#endif // defined(_WIN32)
