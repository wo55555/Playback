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

    void* created = nullptr;
    if (!isLive(snap) || api.createDSP(snap.system, &desc, &created) != FMOD_OK || !created) return false;
    if (!isLive(snap)) return false;
    // HEAD is the output end of the chain: after the game's own fader, and after the export capture at TAIL.
    if (api.groupAddDSP(master, FMOD_CHANNELCONTROL_DSP_HEAD, created) != FMOD_OK) {
        if (isLive(snap) && api.dspRelease(created) != FMOD_OK) dsp = created;
        return false;
    }
    dsp = created;
    return true;
}

} // namespace

bool WindowsFmodGainStage::apply(float gain, bool active) noexcept try {
    if (!active) return reset();
    if (!std::isfinite(gain) || gain < 0.0f) return false;
    if (mDsp && !mMaster && !reset()) return false;
    mLifecycle.setTargetGain(gain);

    auto const& api = audio::hooks::fmodApi();
    bool const  ready =
        api.getMasterChannelGroup && api.createDSP && api.groupAddDSP && api.groupRemoveDSP && api.dspRelease;
    for (;;) {
        auto const snap     = audio::hooks::currentSystemSnapshot();
        auto const decision = mLifecycle.planApply(snap.system != nullptr, snap.generation, active, ready);
        switch (decision.action) {
        case GainStageAction::None: {
            if (!ready || !snap.system || snap.system != mDspSystem || !mDsp || !mMaster || !mRamp) return false;
            void* master = nullptr;
            if (api.getMasterChannelGroup(snap.system, &master) != FMOD_OK || master != mMaster || !isLive(snap))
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

        auto ramp = std::make_shared<core::audio::GainRampState>();
        ramp->setTarget(gain);
        void* master = nullptr;
        bool const attached = attachDsp(api, snap, ramp, master, mDsp);
        if (mDsp) mDspSystem = snap.system;
        if (attached) {
            mMaster = master;
            mRamp   = std::move(ramp);
            mLifecycle.onAttached(snap.generation);
            return isLive(snap);
        }
        mLifecycle.onAttachFailed(snap.generation);
        if (isLive(snap))
            ports::logWarn("Preview audio: unable to add the gain stage; preview volume and mute are unavailable");
        return false;
    }
} catch (...) {
    return false;
}

void WindowsFmodGainStage::forgetStage() noexcept {
    mDsp       = nullptr;
    mMaster    = nullptr;
    mDspSystem = nullptr;
    mRamp.reset();
    mLifecycle.onDetachedOrForgotten();
}

bool WindowsFmodGainStage::reset() noexcept {
    mLifecycle.setTargetGain(1.0f);
    if (mRamp) mRamp->setTarget(1.0f);
    if (mDsp) {
        audio::hooks::FmodSystemSnapshot const expected{mDspSystem, mLifecycle.ownerGeneration()};
        if (!isLive(expected)) {
            forgetStage();
            return false;
        }
        auto const& api = audio::hooks::fmodApi();
        if (mMaster) {
            if (!api.groupRemoveDSP || api.groupRemoveDSP(mMaster, mDsp) != FMOD_OK) return false;
            mMaster = nullptr; // Retry only release if it fails after removal.
        }
        if (!api.dspRelease || !isLive(expected) || api.dspRelease(mDsp) != FMOD_OK) return false;
    }
    forgetStage();
    return true;
}

} // namespace playback::platform::windows

#endif // defined(_WIN32)
