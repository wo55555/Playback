#if defined(__ANDROID__)

#include "AndroidFmodGainStage.h"

#include "playback/audio/AudioHooks.h"
#include "playback/audio/FmodMinimal.h"
#include "playback/ports/PlatformHost.h"

#include <atomic>
#include <cstddef>
#include <cstring>

namespace playback::platform::android {
namespace {

using namespace playback::audio::fmod;

std::atomic<float> gGain{1.0f};

FMOD_RESULT PB_F_CALLBACK
gainRead(FMOD_DSP_STATE*, float* in, float* out, unsigned length, int channels, int* outChannels) {
    static float current = 1.0f;
    *outChannels         = channels;
    if (!out || channels <= 0 || !length) return FMOD_OK;
    float const target = gGain.load(std::memory_order_relaxed);
    if (!in) {
        std::memset(out, 0, size_t(length) * size_t(channels) * sizeof(float));
    } else {
        float const step = (target - current) / float(length);
        for (unsigned frame = 0; frame < length; ++frame) {
            current += step;
            for (int c = 0; c < channels; ++c) *out++ = *in++ * current;
        }
    }
    current = target;
    return FMOD_OK;
}

} // namespace

bool AndroidFmodGainStage::attach(void* system) {
    using namespace playback::audio::fmod;
    auto const& api = audio::hooks::fmodApi();
    if (!api.getMasterChannelGroup || !api.createDSP || !api.groupAddDSP || !api.groupRemoveDSP || !api.dspRelease)
        return false;
    void* master = nullptr;
    if (api.getMasterChannelGroup(system, &master) != FMOD_OK || !master) return false;

    FMOD_DSP_DESCRIPTION desc{};
    desc.pluginsdkversion = FMOD_PLUGIN_SDK_VERSION;
    std::memcpy(desc.name, "PlaybackPreviewGain", sizeof("PlaybackPreviewGain"));
    desc.numinputbuffers  = 1;
    desc.numoutputbuffers = 1;
    desc.read             = &gainRead;

    void* dsp = nullptr;
    if (api.createDSP(system, &desc, &dsp) != FMOD_OK || !dsp) return false;
    // Keep preview gain downstream of the export tap.
    if (api.groupAddDSP(master, FMOD_CHANNELCONTROL_DSP_HEAD, dsp) != FMOD_OK) {
        api.dspRelease(dsp);
        return false;
    }
    mDspSystem = system;
    mMaster    = master;
    mDsp       = dsp;
    return true;
}

void AndroidFmodGainStage::detach() {
    if (mDsp && mDspSystem == audio::hooks::currentSystem()) {
        auto const& api = audio::hooks::fmodApi();
        if (api.groupRemoveDSP) api.groupRemoveDSP(mMaster, mDsp);
        if (api.dspRelease) api.dspRelease(mDsp);
    }
    mDspSystem = mMaster = mDsp = nullptr;
    mAttachFailed               = false;
}

void AndroidFmodGainStage::applyGain(float targetGain, bool allowStageChange) {
    gGain.store(targetGain, std::memory_order_relaxed);
    if (!allowStageChange) return;
    void* const system = audio::hooks::currentSystem();
    if (mDspSystem != system || targetGain == 1.0f) detach();
    if (targetGain == 1.0f || !system || mDsp || mAttachFailed) return;
    if (!attach(system)) {
        mDspSystem    = system;
        mAttachFailed = true;
        ports::logWarn("Preview audio: unable to add the gain stage; preview volume and mute are unavailable");
    }
}

void AndroidFmodGainStage::reset() {
    gGain.store(1.0f, std::memory_order_relaxed);
    detach();
}

} // namespace playback::platform::android

#endif
