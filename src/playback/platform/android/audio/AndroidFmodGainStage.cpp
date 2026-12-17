#if defined(__ANDROID__)

#include "AndroidFmodGainStage.h"

#include "playback/audio/AudioHooks.h"
#include "playback/audio/FmodMinimal.h"
#include "playback/ports/PlatformHost.h"

#include <atomic>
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

// The mixer only publishes release. The owning thread tracks the next cleanup step.
enum class DspPhase { Attached, RemovePending, ReleasePending, AwaitingRelease };
struct StageRamp : GainRampState {
    std::atomic_bool released{false};
    DspPhase         phase{DspPhase::ReleasePending};
    void*            system{};
};

struct GainPlugin {
    std::shared_ptr<StageRamp>   ramp;
    std::unique_ptr<GainPlugin>* pending;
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
    if (state) {
        auto* plugin = static_cast<GainPlugin*>(std::exchange(state->plugindata, nullptr));
        if (plugin) plugin->ramp->released.store(true, std::memory_order_release);
        delete plugin;
    }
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

bool isLive(void* system, uint64_t generation) { return audio::hooks::isSystemLive(system, generation); }

bool detachDsp(StageRamp& ramp, uint64_t generation, void* master, void* dsp) {
    ramp.setTarget(1.0f);
    if (ramp.released.load(std::memory_order_acquire)) return true;
    if (ramp.phase == DspPhase::AwaitingRelease) return false;
    auto const& api = audio::hooks::fmodApi();
    if (ramp.phase == DspPhase::Attached) ramp.phase = DspPhase::RemovePending;
    if (ramp.phase == DspPhase::RemovePending) {
        if (!master || !api.groupRemoveDSP || !isLive(ramp.system, generation)
            || api.groupRemoveDSP(master, dsp) != FMOD_OK)
            return false;
        ramp.phase = DspPhase::ReleasePending;
        if (ramp.released.load(std::memory_order_acquire)) return true;
    }
    if (!api.dspRelease || !isLive(ramp.system, generation) || api.dspRelease(dsp) != FMOD_OK) return false;
    // FMOD accepted the release. Never submit it twice while waiting for the mixer callback.
    ramp.phase = DspPhase::AwaitingRelease;
    return ramp.released.load(std::memory_order_acquire);
}

} // namespace

bool AndroidFmodGainStage::attach(void* system, uint64_t generation, float targetGain) {
    using namespace playback::audio::fmod;
    auto const& api = audio::hooks::fmodApi();
    if (!hasRequiredApis(api) || !isLive(system, generation)) return false;
    void* master = nullptr;
    if (api.getMasterChannelGroup(system, &master) != FMOD_OK || !master) return false;

    auto ramp    = std::make_shared<StageRamp>();
    ramp->system = system;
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
    if (!isLive(system, generation) || api.createDSP(system, &desc, &dsp) != FMOD_OK || !dsp) return false;
    // HEAD runs downstream of the export tap at TAIL.
    bool const attached =
        !plugin && isLive(system, generation) && api.groupAddDSP(master, FMOD_CHANNELCONTROL_DSP_HEAD, dsp) == FMOD_OK;
    if (attached) {
        ramp->phase = DspPhase::Attached;
    } else {
        ramp->setTarget(1.0f);
        if (isLive(system, generation) && api.dspRelease(dsp) == FMOD_OK) return false;
    }
    mRamp   = std::move(ramp);
    mMaster = master;
    mDsp    = dsp;
    return attached;
}

void AndroidFmodGainStage::forgetStage() noexcept {
    mRamp.reset();
    mMaster = mDsp = nullptr;
    mLifecycle.onDetachedOrForgotten();
}

bool AndroidFmodGainStage::apply(float gain, bool active) noexcept try {
    if (!active) return reset();
    if (!std::isfinite(gain) || gain < 0.0f) return false;
    mLifecycle.setTargetGain(gain);
    auto const& api   = audio::hooks::fmodApi();
    bool const  ready = hasRequiredApis(api);
    for (;;) {
        auto const live       = audio::hooks::currentSystemSnapshot();
        auto const generation = mLifecycle.ownerGeneration();
        auto*      ramp       = static_cast<StageRamp*>(mRamp.get());
        bool const ownerLive  = ramp && isLive(ramp->system, generation);
        bool const released   = ramp && !ownerLive && audio::hooks::hasConfirmedSystemRelease(ramp->system, generation);
        if (ramp && ramp->phase != DspPhase::Attached) {
            if (!released && (!ownerLive || !detachDsp(*ramp, generation, mMaster, mDsp))) return false;
            forgetStage();
            continue;
        }
        auto const decision =
            mLifecycle
                .planApply(isLive(live.system, live.generation), live.generation, active, ready, ownerLive, released);
        switch (decision.action) {
        case GainStageAction::None: {
            if (!ready || !ownerLive || live.system != ramp->system || live.generation != generation || !mDsp
                || !mMaster)
                return false;
            void* master = nullptr;
            if (api.getMasterChannelGroup(live.system, &master) != FMOD_OK || master != mMaster
                || !isLive(live.system, live.generation))
                return false;
            mRamp->setTarget(gain);
            return true;
        }
        case GainStageAction::Forget:
            forgetStage();
            continue;
        case GainStageAction::Detach:
            if (!detachDsp(*ramp, generation, mMaster, mDsp)) return false;
            forgetStage();
            continue;
        case GainStageAction::Attach:
            break;
        }
        if (attach(live.system, live.generation, gain)) {
            mLifecycle.onAttached(live.generation);
            return isLive(live.system, live.generation);
        }
        mLifecycle.onAttachFailed(live.generation);
        if (isLive(live.system, live.generation))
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
        auto&      ramp       = static_cast<StageRamp&>(*mRamp);
        auto const generation = mLifecycle.ownerGeneration();
        bool const ownerLive  = isLive(ramp.system, generation);
        // A failed attachment can still have an unreleased DSP; preserve its generation across retries.
        if (mLifecycle.state() == core::audio::GainStageState::Attached) {
            auto const live     = audio::hooks::currentSystemSnapshot();
            bool const released = !ownerLive && audio::hooks::hasConfirmedSystemRelease(ramp.system, generation);
            if (mLifecycle.planReset(live.system != nullptr, live.generation, ownerLive, released).action
                == GainStageAction::Forget) {
                forgetStage();
                return true;
            }
        }
        if (ownerLive && !detachDsp(ramp, generation, mMaster, mDsp)) return false;
    }
    forgetStage();
    return true;
}

} // namespace playback::platform::android

#endif
