#include "playback/platform/windows/WindowsFmodGainStage.h"

#if defined(_WIN32)

#include "playback/audio/AudioHooks.h"
#include "playback/audio/FmodMinimal.h"
#include "playback/ports/PlatformHost.h"

#include <cstdio>
#include <new>
#include <utility>

namespace playback::platform::windows {

namespace {

using namespace playback::audio::fmod;

using core::audio::GainStageAction;
using Ramp = std::shared_ptr<core::audio::GainRampState>;

// FMOD 2.02 DSP_STATE_FUNCTIONS through getuserdata. FmodMinimal leaves this table opaque.
struct DspStateFunctions {
    void* unused[11]; // alloc through log
    FMOD_RESULT(PB_F_CALLBACK* getuserdata)(FMOD_DSP_STATE*, void**);
};
constexpr FMOD_RESULT kInvalidParam = 31;
constexpr FMOD_RESULT kOutOfMemory  = 38;

FMOD_RESULT PB_F_CALLBACK gainCreate(FMOD_DSP_STATE* state) {
    auto const* functions = static_cast<DspStateFunctions const*>(state->functions);
    if (!functions || !functions->getuserdata) return kInvalidParam;
    void*      userdata = nullptr;
    auto const result   = functions->getuserdata(state, &userdata);
    if (result != FMOD_OK) return result;
    if (!userdata) return kInvalidParam;
    // Only create borrows the caller's shared_ptr. The DSP owns its copy until release.
    state->plugindata = new (std::nothrow) Ramp(*static_cast<Ramp const*>(userdata));
    return state->plugindata ? FMOD_OK : kOutOfMemory;
}

FMOD_RESULT PB_F_CALLBACK gainRelease(FMOD_DSP_STATE* state) {
    delete static_cast<Ramp*>(state->plugindata);
    state->plugindata = nullptr;
    return FMOD_OK;
}

FMOD_RESULT PB_F_CALLBACK
gainRead(FMOD_DSP_STATE* state, float* in, float* out, unsigned int length, int inchannels, int* outchannels) {
    *outchannels    = inchannels;
    auto const* box = static_cast<Ramp const*>(state->plugindata);
    if (!box || !*box) return kInvalidParam;
    (*box)->applyBlock(in, out, length, inchannels);
    return FMOD_OK;
}

bool isLive(audio::hooks::FmodSystemSnapshot expected) {
    auto const live = audio::hooks::currentSystemSnapshot();
    return live.system == expected.system && live.generation == expected.generation;
}

bool attachDsp(CApi const& api, audio::hooks::FmodSystemSnapshot snap, Ramp& ramp, void*& master, void*& dsp) {
    if (!isLive(snap) || api.getMasterChannelGroup(snap.system, &master) != FMOD_OK || !master) return false;

    FMOD_DSP_DESCRIPTION desc = {};
    desc.pluginsdkversion     = FMOD_PLUGIN_SDK_VERSION;
    std::snprintf(desc.name, sizeof(desc.name), "PlaybackPreviewGain");
    desc.numinputbuffers  = 1;
    desc.numoutputbuffers = 1;
    desc.create           = &gainCreate;
    desc.release          = &gainRelease;
    desc.read             = &gainRead;
    desc.userdata         = &ramp;

    if (!isLive(snap) || api.createDSP(snap.system, &desc, &dsp) != FMOD_OK || !dsp) return false;
    if (!isLive(snap)) return false;
    // HEAD is the output end of the chain: after the game's own fader, and after the export capture at TAIL.
    if (api.groupAddDSP(master, FMOD_CHANNELCONTROL_DSP_HEAD, dsp) != FMOD_OK) {
        if (isLive(snap)) api.dspRelease(dsp);
        return false;
    }
    return true;
}

} // namespace

void WindowsFmodGainStage::applyGain(float targetGain, bool allowStageChange) {
    mLifecycle.setTargetGain(targetGain);
    if (mRamp) mRamp->setTarget(targetGain);

    auto const& api = audio::hooks::fmodApi();
    bool const  ready =
        api.getMasterChannelGroup && api.createDSP && api.groupAddDSP && api.groupRemoveDSP && api.dspRelease;
    for (;;) {
        auto const snap     = audio::hooks::currentSystemSnapshot();
        auto const decision = mLifecycle.planApply(snap.system != nullptr, snap.generation, allowStageChange, ready);
        switch (decision.action) {
        case GainStageAction::None:
            return;
        case GainStageAction::Forget:
            clearStage(decision);
            if (allowStageChange) continue;
            return;
        case GainStageAction::Detach:
            clearStage(decision);
            return;
        case GainStageAction::Attach:
            break;
        }

        auto ramp = std::make_shared<core::audio::GainRampState>();
        ramp->setTarget(targetGain);
        void* master = nullptr;
        void* dsp    = nullptr;
        if (attachDsp(api, snap, ramp, master, dsp) && isLive(snap)) {
            mDspSystem = snap.system;
            mMaster    = master;
            mDsp       = dsp;
            mRamp      = std::move(ramp);
            mLifecycle.onAttached(snap.generation);
        } else {
            mLifecycle.onAttachFailed(snap.generation);
            if (isLive(snap))
                ports::logWarn("Preview audio: unable to add the gain stage; preview volume and mute are unavailable");
        }
        return;
    }
}

void WindowsFmodGainStage::clearStage(core::audio::GainStageDecision decision) {
    if (decision.action == GainStageAction::Detach && mDsp && mMaster && mDspSystem) {
        auto const&                            api = audio::hooks::fmodApi();
        audio::hooks::FmodSystemSnapshot const expected{mDspSystem, decision.expectedGeneration};
        if (api.groupRemoveDSP && isLive(expected)) api.groupRemoveDSP(mMaster, mDsp);
        if (api.dspRelease && isLive(expected)) api.dspRelease(mDsp);
    }
    mDsp       = nullptr;
    mMaster    = nullptr;
    mDspSystem = nullptr;
    mRamp.reset();
    mLifecycle.onDetachedOrForgotten();
}

void WindowsFmodGainStage::reset() {
    mLifecycle.setTargetGain(1.0f);
    if (mRamp) mRamp->setTarget(1.0f);
    auto const snap = audio::hooks::currentSystemSnapshot();
    clearStage(mLifecycle.planReset(snap.system != nullptr, snap.generation));
}

} // namespace playback::platform::windows

#endif // defined(_WIN32)
