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
        if (isLive(generation)) api.dspRelease(dsp);
        return false;
    }
    mRamp   = std::move(ramp);
    mMaster = master;
    mDsp    = dsp;
    return true;
}

void AndroidFmodGainStage::clear(core::audio::GainStageDecision decision) {
    if (mRamp) mRamp->setTarget(1.0f);
    if (decision.action == GainStageAction::Detach && mDsp && isLive(decision.expectedGeneration)) {
        auto const& api = audio::hooks::fmodApi();
        if (api.groupRemoveDSP && api.dspRelease) {
            api.groupRemoveDSP(mMaster, mDsp);
            if (isLive(decision.expectedGeneration)) api.dspRelease(mDsp);
        }
    }
    mRamp.reset();
    mMaster = mDsp = nullptr;
    mLifecycle.onDetachedOrForgotten();
}

void AndroidFmodGainStage::applyGain(float targetGain, bool allowStageChange) {
    mLifecycle.setTargetGain(targetGain);
    if (mRamp) mRamp->setTarget(targetGain);
    if (!allowStageChange) return;
    auto const live     = audio::hooks::currentSystemSnapshot();
    auto const decision = mLifecycle.planApply(
        live.system != nullptr,
        live.generation,
        allowStageChange,
        hasRequiredApis(audio::hooks::fmodApi())
    );
    if (decision.action == GainStageAction::None) return;
    if (decision.action != GainStageAction::Attach) {
        clear(decision);
        return;
    }
    if (attach(live.system, decision.expectedGeneration, targetGain)) {
        mLifecycle.onAttached(decision.expectedGeneration);
    } else if (isLive(decision.expectedGeneration)) {
        mLifecycle.onAttachFailed(decision.expectedGeneration);
        ports::logWarn("Preview audio: unable to add the gain stage; preview volume and mute are unavailable");
    }
}

void AndroidFmodGainStage::reset() {
    mLifecycle.setTargetGain(1.0f);
    auto const live = audio::hooks::currentSystemSnapshot();
    clear(mLifecycle.planReset(live.system != nullptr, live.generation));
}

} // namespace playback::platform::android

#endif
