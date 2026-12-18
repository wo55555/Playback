#include "playback/platform/windows/WindowsFmodGainStage.h"

#if defined(_WIN32)

#include "playback/audio/AudioHooks.h"
#include "playback/audio/FmodMinimal.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/utils/Log.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <new>
#include <thread>
#include <utility>

namespace playback::platform::windows {

namespace {

using namespace playback::audio::fmod;

using core::audio::GainStageAction;
using OwnerStatus = core::audio::GainStageLifecycle::OwnerSystemStatus;

// The release callback only publishes completion. The owning thread tracks the next cleanup step.
enum class DspPhase { Attached, RemovePending, ReleasePending };
struct StageRamp : core::audio::GainRampState {
    std::atomic_bool released{false};
    DspPhase         phase{DspPhase::ReleasePending};
    bool             releaseSubmitted{};
    uint64_t         generation{}; // ReleasePending can outlive an interrupted attach.
};
using Ramp = std::shared_ptr<StageRamp>;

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
    auto* box = static_cast<Ramp*>(state->plugindata);
    if (box && *box) (*box)->released.store(true, std::memory_order_release);
    delete box;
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

OwnerStatus ownerStatus(audio::hooks::FmodSystemSnapshot owner) noexcept {
    using audio::hooks::SystemStatus;
    switch (audio::hooks::systemStatus(owner.system, owner.generation)) {
    case SystemStatus::Live:
        return OwnerStatus::Live;
    case SystemStatus::Releasing:
        return OwnerStatus::Releasing;
    case SystemStatus::ConfirmedReleased:
        return OwnerStatus::ConfirmedReleased;
    case SystemStatus::Unhooked:
        return OwnerStatus::Unhooked;
    }
    return OwnerStatus::Releasing;
}

// An accepted release is still pending until gainRelease runs. Never submit it twice.
bool releaseDsp(CApi const& api, audio::hooks::FmodSystemSnapshot owner, StageRamp& ramp, void* dsp) {
    if (ramp.released.load(std::memory_order_acquire)) return true;
    if (!ramp.releaseSubmitted && api.dspRelease) ramp.releaseSubmitted = api.dspRelease(dsp) == FMOD_OK;
    // FMOD 2.02 can defer gainRelease until the next update, even after the game loop stops.
    if (ramp.releaseSubmitted && !ramp.released.load(std::memory_order_acquire) && api.systemUpdate
        && ownerStatus(owner) == OwnerStatus::Live && !exporting::isExportActivityActive()) {
        (void)api.systemUpdate(owner.system);
    }
    return ramp.released.load(std::memory_order_acquire);
}

bool detachDsp(audio::hooks::FmodSystemSnapshot owner, StageRamp& ramp, void* master, void* dsp, bool waitForRelease) {
    ramp.setTarget(1.0f);
    if (ramp.released.load(std::memory_order_acquire)) return true;
    auto lease = audio::hooks::acquireSystemLease(owner.system, owner.generation);
    if (!lease) return false;
    auto const& api = audio::hooks::fmodApi();
    if (ramp.phase == DspPhase::Attached) ramp.phase = DspPhase::RemovePending;
    if (ramp.phase == DspPhase::RemovePending) {
        if (!master || !api.groupRemoveDSP || api.groupRemoveDSP(master, dsp) != FMOD_OK) return false;
        ramp.phase = DspPhase::ReleasePending;
    }
    if (ownerStatus(owner) != OwnerStatus::Live) return false;
    if (releaseDsp(api, owner, ramp, dsp)) return true;
    if (!waitForRelease || !ramp.releaseSubmitted || !api.systemUpdate) return false;

    // The mixer may still own this block. Let System::release drain our lease between updates.
    lease.reset();
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (std::chrono::steady_clock::now() < deadline) {
        if (ramp.released.load(std::memory_order_acquire)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (ramp.released.load(std::memory_order_acquire)) return true;
        if (exporting::isExportActivityActive() || ownerStatus(owner) != OwnerStatus::Live) return false;
        auto pollLease = audio::hooks::acquireSystemLease(owner.system, owner.generation);
        if (!pollLease || ownerStatus(owner) != OwnerStatus::Live) return false;
        (void)api.systemUpdate(owner.system);
        if (ramp.released.load(std::memory_order_acquire)) return true;
    }
    return false;
}

bool resetDsp(
    core::audio::GainStageLifecycle& lifecycle,
    void*                            system,
    StageRamp*                       ramp,
    void*                            master,
    void*                            dsp,
    bool                             waitForRelease
) {
    lifecycle.setTargetGain(1.0f);
    if (ramp) ramp->setTarget(1.0f);
    if (!dsp) return true;
    audio::hooks::FmodSystemSnapshot const owner{system, ramp->generation};
    auto const                             status = ownerStatus(owner);
    // A failed attachment can still have an unreleased DSP; preserve its generation across retries.
    if (lifecycle.state() == core::audio::GainStageState::Attached) {
        auto const snap     = audio::hooks::currentSystemSnapshot();
        auto const decision = lifecycle.planReset(snap.system != nullptr, snap.generation, status);
        if (decision.action == GainStageAction::None) return false;
    } else if (status == OwnerStatus::Releasing) return false;
    if (status == OwnerStatus::Live && !detachDsp(owner, *ramp, master, dsp, waitForRelease)) {
        auto const after = ownerStatus(owner);
        return after == OwnerStatus::ConfirmedReleased || after == OwnerStatus::Unhooked;
    }
    return true;
}

bool attachDsp(CApi const& api, audio::hooks::FmodSystemSnapshot snap, Ramp& ramp, void*& master, void*& dsp) {
    if (api.getMasterChannelGroup(snap.system, &master) != FMOD_OK || !master) return false;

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
    if (ownerStatus(snap) != OwnerStatus::Live || api.createDSP(snap.system, &desc, &created) != FMOD_OK || !created)
        return false;
    dsp = created;
    if (ownerStatus(snap) != OwnerStatus::Live) return false;
    // HEAD is the output end of the chain: after the game's own fader, and after the export capture at TAIL.
    if (api.groupAddDSP(master, FMOD_CHANNELCONTROL_DSP_HEAD, created) != FMOD_OK) {
        // Our lease still protects a retiring generation while another thread waits for us to drain.
        auto const status = ownerStatus(snap);
        if ((status == OwnerStatus::Live || status == OwnerStatus::Releasing) && releaseDsp(api, snap, *ramp, created))
            dsp = nullptr;
        return false;
    }
    ramp->phase = DspPhase::Attached;
    return true;
}

} // namespace

bool WindowsFmodGainStage::apply(float gain, bool active) noexcept try {
    if (!active) {
        if (!resetDsp(mLifecycle, mDspSystem, static_cast<StageRamp*>(mRamp.get()), mMaster, mDsp, false)) return false;
        forgetStage();
        return true;
    }
    if (!std::isfinite(gain) || gain < 0.0f) return false;
    mLifecycle.setTargetGain(gain);

    auto const& api = audio::hooks::fmodApi();
    bool const  ready =
        api.getMasterChannelGroup && api.createDSP && api.groupAddDSP && api.groupRemoveDSP && api.dspRelease;
    for (;;) {
        auto const                             snap      = audio::hooks::currentSystemSnapshot();
        auto*                                  ownerRamp = static_cast<StageRamp*>(mRamp.get());
        audio::hooks::FmodSystemSnapshot const owner{mDspSystem, ownerRamp ? ownerRamp->generation : 0};
        auto const                             status = ownerRamp ? ownerStatus(owner) : OwnerStatus::Unhooked;
        if (ownerRamp && ownerRamp->phase != DspPhase::Attached) {
            if (status == OwnerStatus::Releasing || status == OwnerStatus::Unhooked) return false;
            if (status == OwnerStatus::Live && !detachDsp(owner, *ownerRamp, mMaster, mDsp, false)) return false;
            // Finishing an asynchronous release must not retry a failed attachment on this generation.
            bool const preserveFailed = mLifecycle.state() == core::audio::GainStageState::Failed
                                     && mLifecycle.ownerGeneration() == owner.generation;
            mDsp = mMaster = mDspSystem = nullptr;
            mRamp.reset();
            if (!preserveFailed) mLifecycle.onDetachedOrForgotten();
            continue;
        }
        auto const decision = mLifecycle.planApply(snap.system != nullptr, snap.generation, active, ready, status);
        switch (decision.action) {
        case GainStageAction::None: {
            if (!ready || status != OwnerStatus::Live || snap.system != owner.system
                || snap.generation != owner.generation || !mMaster || !mDsp)
                return false;
            auto lease = audio::hooks::acquireSystemLease(owner.system, owner.generation);
            if (!lease) return false;
            void* master = nullptr;
            if (api.getMasterChannelGroup(snap.system, &master) != FMOD_OK || master != mMaster
                || ownerStatus(owner) != OwnerStatus::Live)
                return false;
            mRamp->setTarget(gain);
            return true;
        }
        case GainStageAction::Forget:
            forgetStage();
            continue;
        case GainStageAction::Detach:
            if (!detachDsp(owner, *ownerRamp, mMaster, mDsp, false)) return false;
            forgetStage();
            continue;
        case GainStageAction::Attach:
            mLifecycle.onDetachedOrForgotten();
            break;
        }

        auto lease = audio::hooks::acquireSystemLease(snap.system, snap.generation);
        if (!lease) return false;
        auto ramp        = std::make_shared<StageRamp>();
        ramp->generation = snap.generation;
        ramp->setTarget(gain);
        void*      master   = nullptr;
        bool const attached = attachDsp(api, snap, ramp, master, mDsp);
        if (mDsp) {
            if (!attached) ramp->setTarget(1.0f);
            mDspSystem = snap.system;
            mMaster    = master;
            mRamp      = std::move(ramp);
        }
        if (attached) {
            mLifecycle.onAttached(snap.generation);
            return ownerStatus(snap) == OwnerStatus::Live;
        }
        // A release can roll back to this generation once our lease drains. Keep it retryable.
        if (ownerStatus(snap) != OwnerStatus::Live) return false;
        mLifecycle.onAttachFailed(snap.generation);
        log::warn(
            game::activeContext(),
            "Preview audio: unable to add the gain stage; preview volume and mute are unavailable"
        );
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
    if (!resetDsp(mLifecycle, mDspSystem, static_cast<StageRamp*>(mRamp.get()), mMaster, mDsp, true)) return false;
    forgetStage();
    return true;
}

} // namespace playback::platform::windows

#endif // defined(_WIN32)
