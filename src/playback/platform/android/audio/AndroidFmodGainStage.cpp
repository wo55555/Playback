#if defined(__ANDROID__)

#include "AndroidFmodGainStage.h"

#include "playback/audio/AudioHooks.h"
#include "playback/audio/FmodMinimal.h"
#include "playback/ports/PlatformHost.h"

#include <cstring>
#include <utility>

namespace playback::platform::android {
namespace {

using namespace playback::audio::fmod;

using core::audio::GainRampState;
using core::audio::GainStageAction;

// FMOD 2.02 FMOD_DSP_STATE_FUNCTIONS prefix through getuserdata.
struct DspFunctions {
    void *alloc, *realloc, *free, *getSampleRate, *getBlockSize, *dft, *pan;
    void *getSpeakerMode, *getClock, *getListenerAttributes, *log;
    FMOD_RESULT(PB_F_CALLBACK* getUserData)(FMOD_DSP_STATE*, void**);
};

struct GainPlugin {
    std::shared_ptr<GainRampState> ramp;
    std::unique_ptr<GainPlugin>*   pending;
};

FMOD_RESULT PB_F_CALLBACK gainCreate(FMOD_DSP_STATE* state) {
    if (!state || !state->functions) return 1;
    auto const* functions = static_cast<DspFunctions const*>(state->functions);
    void*       data      = nullptr;
    if (!functions->getUserData || functions->getUserData(state, &data) != FMOD_OK || !data) return 1;
    auto* plugin = static_cast<GainPlugin*>(data);
    if (!plugin->pending) return 1;
    // Transfer the preallocated holder only once, even if createDSP later fails and calls release.
    state->plugindata = std::exchange(plugin->pending, nullptr)->release();
    return FMOD_OK;
}

FMOD_RESULT PB_F_CALLBACK gainRelease(FMOD_DSP_STATE* state) {
    if (state) delete static_cast<GainPlugin*>(std::exchange(state->plugindata, nullptr));
    return FMOD_OK;
}

FMOD_RESULT PB_F_CALLBACK
gainRead(FMOD_DSP_STATE* state, float* in, float* out, unsigned length, int channels, int* outChannels) {
    if (outChannels) *outChannels = channels;
    if (!state || !state->plugindata) return 1;
    static_cast<GainPlugin*>(state->plugindata)->ramp->applyBlock(in, out, length, channels);
    return FMOD_OK;
}

bool hasRequiredApis(CApi const& api) {
    return api.getMasterChannelGroup && api.createDSP && api.groupAddDSP && api.groupRemoveDSP && api.dspRelease;
}

bool isLive(uint64_t generation) {
    auto const live = audio::hooks::currentSystemSnapshot();
    return live.system && live.generation == generation;
}

} // namespace

bool AndroidFmodGainStage::attach(void* system, uint64_t generation, float targetGain) {
    using namespace playback::audio::fmod;
    auto const& api = audio::hooks::fmodApi();
    if (!hasRequiredApis(api) || !isLive(generation)) return false;
    void* master = nullptr;
    if (api.getMasterChannelGroup(system, &master) != FMOD_OK || !master) return false;

    auto ramp = std::make_shared<GainRampState>();
    ramp->setTarget(targetGain);
    auto plugin     = std::make_unique<GainPlugin>();
    plugin->ramp    = ramp;
    plugin->pending = &plugin;

    FMOD_DSP_DESCRIPTION desc{};
    desc.pluginsdkversion = FMOD_PLUGIN_SDK_VERSION;
    std::memcpy(desc.name, "PlaybackPreviewGain", sizeof("PlaybackPreviewGain"));
    desc.numinputbuffers  = 1;
    desc.numoutputbuffers = 1;
    desc.create           = &gainCreate;
    desc.release          = &gainRelease;
    desc.read             = &gainRead;
    desc.userdata         = plugin.get();

    void* dsp = nullptr;
    if (!isLive(generation) || api.createDSP(system, &desc, &dsp) != FMOD_OK || !dsp) return false;
    if (!isLive(generation)) return false;
    // HEAD runs downstream of the export tap at TAIL.
    if (plugin || api.groupAddDSP(master, FMOD_CHANNELCONTROL_DSP_HEAD, dsp) != FMOD_OK) {
        if (isLive(generation) && api.dspRelease(dsp) != FMOD_OK) mDsp = dsp;
        return false;
    }
    mRamp   = std::move(ramp);
    mMaster = master;
    mDsp    = dsp;
    return true;
}

void AndroidFmodGainStage::forgetStage() noexcept {
    mRamp.reset();
    mMaster = mDsp = nullptr;
    mLifecycle.onDetachedOrForgotten();
}

bool AndroidFmodGainStage::apply(float gain, bool active) noexcept try {
    if (!active) return reset();
    if (!std::isfinite(gain) || gain < 0.0f) return false;
    if (mDsp && !mMaster && !reset()) return false;
    mLifecycle.setTargetGain(gain);
    auto const& api   = audio::hooks::fmodApi();
    bool const  ready = hasRequiredApis(api);
    for (;;) {
        auto const live     = audio::hooks::currentSystemSnapshot();
        auto const decision = mLifecycle.planApply(live.system != nullptr, live.generation, active, ready);
        switch (decision.action) {
        case GainStageAction::None: {
            if (!ready || !live.system || !mDsp || !mMaster || !mRamp) return false;
            void* master = nullptr;
            if (api.getMasterChannelGroup(live.system, &master) != FMOD_OK || master != mMaster
                || !isLive(live.generation))
                return false;
            mRamp->setTarget(gain);
            return true;
        }
        case GainStageAction::Forget:
            forgetStage();
            continue;
        case GainStageAction::Detach:
            return false;
        case GainStageAction::Attach:
            break;
        }
        if (attach(live.system, live.generation, gain)) {
            mLifecycle.onAttached(live.generation);
            return isLive(live.generation);
        }
        mLifecycle.onAttachFailed(live.generation);
        if (isLive(live.generation))
            ports::logWarn("Preview audio: unable to add the gain stage; preview volume and mute are unavailable");
        return false;
    }
} catch (...) {
    return false;
}

bool AndroidFmodGainStage::reset() noexcept {
    mLifecycle.setTargetGain(1.0f);
    if (mRamp) mRamp->setTarget(1.0f);
    if (mDsp) {
        auto const generation = mLifecycle.ownerGeneration();
        if (!isLive(generation)) {
            forgetStage();
            return false;
        }
        auto const& api = audio::hooks::fmodApi();
        if (mMaster) {
            if (!api.groupRemoveDSP || api.groupRemoveDSP(mMaster, mDsp) != FMOD_OK) return false;
            mMaster = nullptr; // Retry only release if it fails after removal.
        }
        if (!api.dspRelease || !isLive(generation) || api.dspRelease(mDsp) != FMOD_OK) return false;
    }
    forgetStage();
    return true;
}

} // namespace playback::platform::android

#endif
