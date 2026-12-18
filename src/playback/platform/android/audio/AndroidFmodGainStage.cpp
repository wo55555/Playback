#if defined(__ANDROID__)

#include "AndroidFmodGainStage.h"

#include "playback/audio/AudioHooks.h"
#include "playback/audio/FmodMinimal.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/utils/Log.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <utility>

namespace playback::platform::android {
namespace {

using namespace playback::audio::fmod;

using core::audio::GainRampState;
using core::audio::GainStageAction;
using OwnerStatus = core::audio::GainStageLifecycle::OwnerSystemStatus;

// FMOD 2.02 FMOD_DSP_STATE_FUNCTIONS prefix through getuserdata.
struct DspFunctions {
    void *alloc, *realloc, *free, *getSampleRate, *getBlockSize, *dft, *pan;
    void *getSpeakerMode, *getClock, *getListenerAttributes, *log;
    FMOD_RESULT(PB_F_CALLBACK* getUserData)(FMOD_DSP_STATE*, void**);
};

// The release callback only publishes completion. The owning thread tracks the next cleanup step.
enum class DspPhase { Attached, RemovePending, ReleasePending };
struct StageRamp : GainRampState {
    std::atomic_bool released{false};
    DspPhase         phase{DspPhase::ReleasePending};
    bool             releaseSubmitted{};
    void*            system{};
    uint64_t         generation{}; // ReleasePending can outlive an interrupted attach.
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

OwnerStatus ownerStatus(void* system, uint64_t generation) noexcept {
    using audio::hooks::SystemStatus;
    switch (audio::hooks::systemStatus(system, generation)) {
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
bool releaseDsp(CApi const& api, StageRamp& ramp, void* dsp) {
    if (ramp.released.load(std::memory_order_acquire)) return true;
    if (!ramp.releaseSubmitted && api.dspRelease) ramp.releaseSubmitted = api.dspRelease(dsp) == FMOD_OK;
    // FMOD 2.02 can defer gainRelease until the next update, even after the game loop stops.
    if (ramp.releaseSubmitted && !ramp.released.load(std::memory_order_acquire) && api.systemUpdate
        && ownerStatus(ramp.system, ramp.generation) == OwnerStatus::Live && !exporting::isExportActivityActive()) {
        (void)api.systemUpdate(ramp.system);
    }
    return ramp.released.load(std::memory_order_acquire);
}

bool detachDsp(StageRamp& ramp, uint64_t generation, void* master, void* dsp, bool waitForRelease) {
    ramp.setTarget(1.0f);
    if (ramp.released.load(std::memory_order_acquire)) return true;
    auto lease = audio::hooks::acquireSystemLease(ramp.system, generation);
    if (!lease) return false;
    auto const& api = audio::hooks::fmodApi();
    if (ramp.phase == DspPhase::Attached) ramp.phase = DspPhase::RemovePending;
    if (ramp.phase == DspPhase::RemovePending) {
        if (!master || !api.groupRemoveDSP || api.groupRemoveDSP(master, dsp) != FMOD_OK) return false;
        ramp.phase = DspPhase::ReleasePending;
    }
    if (ownerStatus(ramp.system, generation) != OwnerStatus::Live) return false;
    if (releaseDsp(api, ramp, dsp)) return true;
    if (!waitForRelease || !ramp.releaseSubmitted || !api.systemUpdate) return false;

    // The mixer may still own this block. Let System::release drain our lease between updates.
    lease.reset();
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (std::chrono::steady_clock::now() < deadline) {
        if (ramp.released.load(std::memory_order_acquire)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (ramp.released.load(std::memory_order_acquire)) return true;
        if (exporting::isExportActivityActive() || ownerStatus(ramp.system, generation) != OwnerStatus::Live)
            return false;
        auto pollLease = audio::hooks::acquireSystemLease(ramp.system, generation);
        if (!pollLease || ownerStatus(ramp.system, generation) != OwnerStatus::Live) return false;
        (void)api.systemUpdate(ramp.system);
        if (ramp.released.load(std::memory_order_acquire)) return true;
    }
    return false;
}

bool resetDsp(
    core::audio::GainStageLifecycle& lifecycle,
    StageRamp*                       ramp,
    void*                            master,
    void*                            dsp,
    bool                             waitForRelease
) {
    lifecycle.setTargetGain(1.0f);
    if (ramp) ramp->setTarget(1.0f);
    if (!dsp) return true;
    auto const generation = ramp->generation;
    auto const status     = ownerStatus(ramp->system, generation);
    // A failed attachment can still have an unreleased DSP; preserve its generation across retries.
    if (lifecycle.state() == core::audio::GainStageState::Attached) {
        auto const live     = audio::hooks::currentSystemSnapshot();
        auto const decision = lifecycle.planReset(live.system != nullptr, live.generation, status);
        if (decision.action == GainStageAction::None) return false;
    } else if (status == OwnerStatus::Releasing) return false;
    if (status == OwnerStatus::Live && !detachDsp(*ramp, generation, master, dsp, waitForRelease)) {
        auto const after = ownerStatus(ramp->system, generation);
        return after == OwnerStatus::ConfirmedReleased || after == OwnerStatus::Unhooked;
    }
    return true;
}

} // namespace

bool AndroidFmodGainStage::attach(void* system, uint64_t generation, float targetGain) {
    using namespace playback::audio::fmod;
    auto const& api = audio::hooks::fmodApi();
    if (!hasRequiredApis(api)) return false;
    void* master = nullptr;
    if (api.getMasterChannelGroup(system, &master) != FMOD_OK || !master) return false;

    auto ramp        = std::make_shared<StageRamp>();
    ramp->system     = system;
    ramp->generation = generation;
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
    if (ownerStatus(system, generation) != OwnerStatus::Live || api.createDSP(system, &desc, &dsp) != FMOD_OK || !dsp)
        return false;
    // HEAD runs downstream of the export tap at TAIL.
    bool const attached = !plugin && ownerStatus(system, generation) == OwnerStatus::Live
                       && api.groupAddDSP(master, FMOD_CHANNELCONTROL_DSP_HEAD, dsp) == FMOD_OK;
    if (attached) {
        ramp->phase = DspPhase::Attached;
    } else {
        ramp->setTarget(1.0f);
        // Our lease still protects a retiring generation while another thread waits for us to drain.
        auto const status = ownerStatus(system, generation);
        if ((status == OwnerStatus::Live || status == OwnerStatus::Releasing) && releaseDsp(api, *ramp, dsp))
            return false;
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
    if (!active) {
        if (!resetDsp(mLifecycle, static_cast<StageRamp*>(mRamp.get()), mMaster, mDsp, false)) return false;
        forgetStage();
        return true;
    }
    if (!std::isfinite(gain) || gain < 0.0f) return false;
    mLifecycle.setTargetGain(gain);
    auto const& api   = audio::hooks::fmodApi();
    bool const  ready = hasRequiredApis(api);
    for (;;) {
        auto const live       = audio::hooks::currentSystemSnapshot();
        auto*      ramp       = static_cast<StageRamp*>(mRamp.get());
        auto const generation = ramp ? ramp->generation : 0;
        auto const status     = ramp ? ownerStatus(ramp->system, generation) : OwnerStatus::Unhooked;
        if (ramp && ramp->phase != DspPhase::Attached) {
            if (status == OwnerStatus::Releasing || status == OwnerStatus::Unhooked) return false;
            if (status == OwnerStatus::Live && !detachDsp(*ramp, generation, mMaster, mDsp, false)) return false;
            // Finishing an asynchronous release must not retry a failed attachment on this generation.
            bool const preserveFailed =
                mLifecycle.state() == core::audio::GainStageState::Failed && mLifecycle.ownerGeneration() == generation;
            mMaster = mDsp = nullptr;
            mRamp.reset();
            if (!preserveFailed) mLifecycle.onDetachedOrForgotten();
            continue;
        }
        auto const decision = mLifecycle.planApply(live.system != nullptr, live.generation, active, ready, status);
        switch (decision.action) {
        case GainStageAction::None: {
            if (!ready || status != OwnerStatus::Live || live.system != ramp->system || live.generation != generation
                || !mDsp || !mMaster)
                return false;
            auto lease = audio::hooks::acquireSystemLease(live.system, live.generation);
            if (!lease) return false;
            void* master = nullptr;
            if (api.getMasterChannelGroup(live.system, &master) != FMOD_OK || master != mMaster
                || ownerStatus(live.system, live.generation) != OwnerStatus::Live)
                return false;
            mRamp->setTarget(gain);
            return true;
        }
        case GainStageAction::Forget:
            forgetStage();
            continue;
        case GainStageAction::Detach:
            if (!detachDsp(*ramp, generation, mMaster, mDsp, false)) return false;
            forgetStage();
            continue;
        case GainStageAction::Attach:
            mLifecycle.onDetachedOrForgotten();
            break;
        }
        auto lease = audio::hooks::acquireSystemLease(live.system, live.generation);
        if (!lease) return false;
        if (attach(live.system, live.generation, gain)) {
            mLifecycle.onAttached(live.generation);
            return ownerStatus(live.system, live.generation) == OwnerStatus::Live;
        }
        // A release can roll back to this generation once our lease drains. Keep it retryable.
        if (ownerStatus(live.system, live.generation) != OwnerStatus::Live) return false;
        mLifecycle.onAttachFailed(live.generation);
        log::warn(
            game::activeContext(),
            "Preview audio: unable to add the gain stage; preview volume and mute are unavailable"
        );
        return false;
    }
} catch (...) {
    return false;
}

bool AndroidFmodGainStage::reset() noexcept {
    if (!resetDsp(mLifecycle, static_cast<StageRamp*>(mRamp.get()), mMaster, mDsp, true)) return false;
    forgetStage();
    return true;
}

} // namespace playback::platform::android

#endif
