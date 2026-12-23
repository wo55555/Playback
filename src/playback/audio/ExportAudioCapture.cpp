#include "ExportAudioCapture.h"

#include "FmodMinimal.h"
#include "playback/game/PlatformHost.h"

#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <utility>

namespace playback::audio::exportcap {
namespace {
using namespace fmod;
using detail::mixer;
using Device = std::array<uint8_t, 16>;

std::atomic_uint      pendingReceipts{};
std::atomic<bool>     gOwnsOutput{};
std::atomic<void*>    gatedSystem{}, gatedWrapper{};
std::atomic<uint64_t> gatedGeneration{};
std::mutex            pendingMutex;
std::optional<bool>   pendingEnable;
std::optional<Device> pendingDevice;

// Native calls can synchronously reenter the release hooks on the driving thread.
std::recursive_mutex mutex;
uint64_t             nextSequence{};
bool                 policyInstalled{};
struct Capture {
    CApi const*                             api{};
    hooks::OrigUpdateFn                     update{};
    hooks::OrigUpdateFloatFn                tick{};
    void *                                  system{}, *wrapper{}, *master{}, *dsp{};
    uint64_t                                generation{};
    int                                     output{-1}, driver{-1};
    bool                                    attached{}, releasing{}, removing{}, restoring{}, armed{};
    game::AudioReceipt                      receipt;
    uint64_t                                blocks{};
    std::function<void(game::AudioChunk)>   chunk;
    std::function<void(game::AudioReceipt)> done;
    char const*                             failure{};
} capture;

bool retained() { return capture.receipt.ticket.sequence || capture.dsp || capture.releasing || gOwnsOutput.load(); }

// Only a synchronous original update on this thread may produce export PCM. A retained DSP
// on the real-time mixer after a failed detach must pass the input through untouched.
thread_local bool collecting{};
struct DspFunctions {
    void *alloc, *realloc, *free;
    int(PB_F_CALLBACK* sampleRate)(FMOD_DSP_STATE*, int*);
};

FMOD_RESULT PB_F_CALLBACK
captureRead(FMOD_DSP_STATE* state, float* in, float* out, unsigned length, int channels, int* outChannels) {
    *outChannels = channels;
    if (channels <= 0 || !length) return FMOD_OK;
    auto const count = size_t(length) * channels;
    if (!collecting || !capture.armed) {
        if (in && out && in != out) std::memcpy(out, in, count * sizeof(float));
        return FMOD_OK;
    }
    try {
        game::AudioChunk block;
        block.sequence        = ++capture.blocks;
        block.format.channels = static_cast<uint16_t>(channels);
        if (state && state->functions) {
            auto* functions = static_cast<DspFunctions*>(state->functions);
            int   rate{};
            if (functions->sampleRate && functions->sampleRate(state, &rate) == FMOD_OK && rate > 0)
                block.format.sampleRate = static_cast<uint32_t>(rate);
        }
        if (in) block.interleavedPcm.assign(in, in + count);
        else block.interleavedPcm.resize(count);
        capture.chunk(std::move(block));
        capture.receipt.framesDelivered += length;
    } catch (...) {
        capture.failure = "Unable to deliver captured audio";
    }
    if (out) std::memset(out, 0, count * sizeof(float));
    return FMOD_OK;
}

// Keep the sample clock advancing even when every input is idle.
FMOD_RESULT PB_F_CALLBACK shouldProcess(FMOD_DSP_STATE*, FMOD_BOOL, unsigned, FMOD_CHANNELMASK, int, FMOD_SPEAKERMODE) {
    return FMOD_OK;
}

void complete() {
    if (!capture.done) return;
    if (capture.failure) {
        capture.receipt.outcome = game::TaskOutcome::Rejected;
        capture.receipt.error   = game::makeError(game::ErrorCode::Failed, {}, "capture", capture.failure);
    }
    auto done = std::exchange(capture.done, {});
    done(capture.receipt);
}

void clearGates() {
    gatedGeneration = 0;
    gatedSystem = gatedWrapper = nullptr;
    mixer->gate(false, nullptr);
}

void forgetSystem() {
    capture.armed = capture.attached = capture.releasing = false;
    capture.system = capture.wrapper = capture.master = capture.dsp = nullptr;
    {
        std::lock_guard lock(pendingMutex);
        gOwnsOutput = false;
        pendingDevice.reset();
        pendingEnable.reset();
    }
    clearGates();
    capture.failure = "Audio system released or replaced";
    complete();
}

bool accessible() {
    if (!capture.system) return false;
    auto status = mixer->status(capture.system, capture.generation);
    if (status == hooks::SystemStatus::ConfirmedReleased) forgetSystem();
    return status == (capture.releasing ? hooks::SystemStatus::Releasing : hooks::SystemStatus::Live);
}

bool wrapperMatches() {
    return capture.wrapper && mixer->wrapper(capture.system, capture.generation) == capture.wrapper;
}

struct ScopedFlag {
    bool& flag;
    explicit ScopedFlag(bool& value) : flag(value) { flag = true; }
    ~ScopedFlag() { flag = false; }
};

void removeDsp() {
    if (!capture.dsp || capture.removing || !accessible()) return;
    ScopedFlag removing(capture.removing);
    if (capture.attached) {
        if (capture.api->groupRemoveDSP(capture.master, capture.dsp) != FMOD_OK) return;
        capture.attached = false;
        if (!accessible()) return;
    }
    if (capture.api->dspRelease(capture.dsp) == FMOD_OK) capture.dsp = nullptr;
}

void restoreOutput() {
    if (!gOwnsOutput || capture.restoring || !accessible()) return;
    ScopedFlag  restoring(capture.restoring);
    auto const& api    = *capture.api;
    int         output = -1;
    if (api.getOutput(capture.system, &output) != FMOD_OK || output != capture.output) {
        if (!accessible() || api.setOutput(capture.system, capture.output) != FMOD_OK) return;
        if (!accessible() || api.getOutput(capture.system, &output) != FMOD_OK || output != capture.output) return;
    }
    if (!accessible()) return;
    // Switching output may reset the driver to zero. A disconnected driver must not hold the gate forever.
    int driver = -1;
    if (api.getDriver(capture.system, &driver) != FMOD_OK || driver != capture.driver) {
        if (!accessible()) return;
        if (api.setDriver(capture.system, capture.driver) != FMOD_OK || !accessible()
            || api.getDriver(capture.system, &driver) != FMOD_OK || driver != capture.driver)
            capture.failure = "Unable to restore the saved audio driver";
    }
    if (!accessible()) return;
    std::optional<bool>   enable;
    std::optional<Device> device;
    {
        std::lock_guard lock(pendingMutex);
        gOwnsOutput = false;
        enable      = std::exchange(pendingEnable, std::nullopt);
        device      = std::exchange(pendingDevice, std::nullopt);
    }
    clearGates();
    if (device && accessible() && wrapperMatches()) {
        if (auto fn = mixer->device()) fn(capture.wrapper, device->data());
    }
    if (enable && accessible() && wrapperMatches()) {
        if (auto fn = mixer->enable()) fn(capture.wrapper, *enable);
    }
}

bool teardown() {
    bool const stop = std::exchange(capture.armed, false);
    if (!capture.dsp && !gOwnsOutput) return !capture.releasing;
    auto lease = mixer->lease(capture.system, capture.generation);
    if (lease && !capture.releasing) {
        if (stop && capture.attached) capture.api->groupStop(capture.master);
        removeDsp();
        restoreOutput();
    } else if (mixer->status(capture.system, capture.generation) == hooks::SystemStatus::ConfirmedReleased) {
        forgetSystem();
    }
    return !capture.dsp && !gOwnsOutput && !capture.releasing;
}

void reset() {
    capture = {};
    if (policyInstalled) mixer->policy({});
    policyInstalled = false;
}

bool defer(void* wrapper) { return wrapper && gOwnsOutput && wrapper == gatedWrapper.load(); }

void installPolicy() {
    hooks::Policy policy;
    policy.shouldGateUpdate = [](void* system, uint64_t generation) {
        return generation && generation == gatedGeneration.load() && system == gatedSystem.load();
    };
    policy.onSystemReady = [](void*) {
        std::lock_guard lock(mutex);
        if (capture.system
            && mixer->status(capture.system, capture.generation) == hooks::SystemStatus::ConfirmedReleased)
            forgetSystem();
    };
    policy.onSystemReleaseBegin = [](void* system, uint64_t generation) {
        std::lock_guard lock(mutex);
        if (system != capture.system || generation != capture.generation) return;
        capture.releasing = true;
        capture.armed     = false;
        capture.failure   = "Audio system release during capture";
        removeDsp();
        restoreOutput();
        complete();
    };
    policy.onSystemReleaseComplete = [](void* system, uint64_t generation, bool released) {
        std::lock_guard lock(mutex);
        if (system != capture.system || generation != capture.generation) return;
        capture.releasing = false;
        if (released) forgetSystem();
    };
    policy.deferEnable = [](void* wrapper, bool enabled) {
        std::lock_guard lock(pendingMutex);
        if (!defer(wrapper)) return false;
        pendingEnable = enabled;
        return true;
    };
    policy.deferSetOutputDevice = [](void* wrapper, void const* id) {
        std::lock_guard lock(pendingMutex);
        if (!id || !defer(wrapper)) return false;
        std::memcpy(pendingDevice.emplace().data(), id, sizeof(Device));
        return true;
    };
    policy.skipStreamPauseWait = [] { return gOwnsOutput.load(); };
    mixer->policy(std::move(policy));
    policyInstalled = true;
}

bool available(CApi const& api) {
    return api.getOutput && api.setOutput && api.getDriver && api.setDriver && api.getMasterChannelGroup
        && api.createDSP && api.groupAddDSP && api.groupStop && api.groupRemoveDSP && api.dspRelease && mixer->update()
        && mixer->tick();
}

bool live() { return accessible() && !capture.releasing && !capture.failure && wrapperMatches(); }

char const* arm() {
    auto const& api = *capture.api;
    if (!live() || api.getOutput(capture.system, &capture.output) != FMOD_OK || capture.output < 0
        || capture.output == FMOD_OUTPUTTYPE_NOSOUND_NRT || !live()
        || api.getDriver(capture.system, &capture.driver) != FMOD_OK || capture.driver < 0 || !live())
        return "Cannot save mixer output and driver";

    mixer->gate(true, capture.wrapper);
    gatedSystem     = capture.system;
    gatedWrapper    = capture.wrapper;
    gatedGeneration = capture.generation;
    gOwnsOutput     = true;
    int output      = -1;
    if (api.setOutput(capture.system, FMOD_OUTPUTTYPE_NOSOUND_NRT) != FMOD_OK || !live()
        || api.getOutput(capture.system, &output) != FMOD_OK || output != FMOD_OUTPUTTYPE_NOSOUND_NRT || !live())
        return "Cannot switch mixer to offline output";
    if (api.getMasterChannelGroup(capture.system, &capture.master) != FMOD_OK || !capture.master || !live())
        return "Cannot acquire master channel group";

    FMOD_DSP_DESCRIPTION desc{};
    desc.pluginsdkversion = FMOD_PLUGIN_SDK_VERSION;
    std::memcpy(desc.name, "Playback PCM", sizeof("Playback PCM"));
    desc.numinputbuffers = desc.numoutputbuffers = 1;
    desc.read                                    = captureRead;
    desc.shouldiprocess                          = reinterpret_cast<void*>(&shouldProcess);
    void*     dsp{};
    int const result = api.createDSP(capture.system, &desc, &dsp);
    if (capture.system) capture.dsp = dsp;
    if (result != FMOD_OK || !capture.dsp || !live()) return "Cannot create capture DSP";
    if (api.groupAddDSP(capture.master, FMOD_CHANNELCONTROL_DSP_TAIL, capture.dsp) != FMOD_OK || !capture.dsp)
        return "Cannot attach capture DSP";
    capture.attached = true;
    if (!live() || !gOwnsOutput) return "Mixer lost during capture setup";
    capture.armed = true;
    return nullptr;
}
} // namespace

bool install() noexcept {
    try {
        std::lock_guard lock(mutex);
        if (mixer && !policyInstalled) installPolicy();
        return true;
    } catch (...) {
        return false;
    }
}

bool hasRetainedState() noexcept {
    std::lock_guard lock(mutex);
    return pendingReceipts.load() || retained();
}

bool uninstall() noexcept {
    try {
        std::lock_guard lock(mutex);
        if (pendingReceipts || capture.receipt.ticket.sequence || !teardown()) return false;
        reset();
        return true;
    } catch (...) {
        return false;
    }
}

bool isAvailable(game::Context& context) { return isAvailable(game::host(context)); }

bool isAvailable(game::IPlatformHost& host) {
    auto lease = mixer ? mixer->lease(nullptr, 0) : nullptr;
    if (!lease) return host.clientSession().capabilityBits().has(game::CapBit::FmodCapture);
    auto const& api = mixer->api();
    void*       master{};
    return lease->soundSystem() && available(api) && api.getMasterChannelGroup(lease->system(), &master) == FMOD_OK
        && master && mixer->status(lease->system(), lease->generation()) == hooks::SystemStatus::Live
        && mixer->wrapper(lease->system(), lease->generation()) == lease->soundSystem();
}

game::Result<game::Ticket> startCapture(
    game::Context&                          context,
    std::function<void(game::AudioChunk)>   onChunk,
    std::function<void(game::AudioReceipt)> completion
) {
    return startCapture(game::host(context), std::move(onChunk), std::move(completion));
}

game::Result<game::Ticket> startCapture(
    game::IPlatformHost&                    host,
    std::function<void(game::AudioChunk)>   onChunk,
    std::function<void(game::AudioReceipt)> completion
) {
    std::unique_lock lock(mutex);
    if (capture.receipt.ticket.sequence || !teardown())
        return game::makeError(game::ErrorCode::Busy, {}, "startCapture", "Audio capture still active");
    capture    = {};
    auto lease = mixer ? mixer->lease(nullptr, 0) : nullptr;
    if (!lease) {
        ++pendingReceipts;
        lock.unlock();
        auto result = host.audio().startCapture(
            std::move(onChunk),
            [done = std::move(completion)](game::AudioReceipt receipt) {
                --pendingReceipts;
                done(std::move(receipt));
            }
        );
        if (!game::isOk(result)) --pendingReceipts;
        return result;
    }
    if (pendingReceipts)
        return game::makeError(game::ErrorCode::Busy, {}, "startCapture", "Audio capture still active");
    if (!lease->soundSystem() || !available(mixer->api()) || !onChunk || !completion)
        return game::makeError(game::ErrorCode::Unavailable, {}, "startCapture", "Offline mixer unavailable");
    installPolicy();
    capture.system     = lease->system();
    capture.generation = lease->generation();
    capture.wrapper    = lease->soundSystem();
    capture.api        = &mixer->api();
    capture.update     = mixer->update();
    capture.tick       = mixer->tick();
    if (auto reason = arm()) {
        if (teardown()) reset();
        return game::makeError(game::ErrorCode::Failed, {}, "startCapture", reason);
    }
    capture.chunk          = std::move(onChunk);
    capture.done           = std::move(completion);
    capture.receipt.ticket = {capture.generation, ++nextSequence};
    return capture.receipt.ticket;
}

FrameStep
stepFrame(game::Ticket ticket, bool flush, double durationSeconds, std::function<bool()> const& needsSamples) {
    std::lock_guard lock(mutex);
    if (!capture.receipt.ticket.sequence) return FrameStep::Buffered;
    if (ticket != capture.receipt.ticket || !capture.armed) return FrameStep::Failed;
    auto fail = [](char const* reason) {
        if (!capture.failure) capture.failure = reason;
        teardown();
        complete();
        return FrameStep::Failed;
    };
    auto lease = mixer->lease(capture.system, capture.generation);
    if (!lease || !live()) return fail("Mixer lost during export");
    if (flush) {
        if (capture.api->groupStop(capture.master) != FMOD_OK || !live()) return fail("Cannot stop master group");
        for (int i = 0; i < 2; ++i) {
            if (capture.update(capture.system) != FMOD_OK || !live()) return fail("Cannot flush mixer");
        }
    }
    mixer->drive(capture.tick, capture.wrapper, static_cast<float>(durationSeconds));
    if (!live()) return fail("Mixer lost during audio tick");
    // The destination queue counts resampled frames. Source blocks may use a different clock.
    constexpr int maxBlocks = 1024;
    int           remaining = maxBlocks;
    while (needsSamples()) {
        auto const previous = capture.receipt.framesDelivered;
        if (remaining-- <= 0) return fail("Mixer exceeded frame budget");
        int result;
        {
            ScopedFlag collect(collecting);
            result = capture.update(capture.system);
        }
        if (result != FMOD_OK || !live() || previous == capture.receipt.framesDelivered)
            return fail("Mixer stopped supplying samples");
    }
    return FrameStep::Mixed;
}

game::Status stopCapture(game::Context& context, game::Ticket ticket) {
    return stopCapture(game::host(context), ticket);
}

game::Status stopCapture(game::IPlatformHost& host, game::Ticket ticket) {
    std::unique_lock lock(mutex);
    if (!capture.receipt.ticket.sequence) {
        lock.unlock();
        return host.audio().stopCapture();
    }
    if (ticket != capture.receipt.ticket)
        return game::makeError(game::ErrorCode::StaleSession, {}, "stopCapture", "Audio ticket mismatch");
    if (!teardown()) {
        capture.failure = "Mixer cleanup incomplete";
        complete();
        return game::makeError(game::ErrorCode::Busy, {}, "stopCapture", capture.failure);
    }
    complete();
    reset();
    return game::okStatus();
}
} // namespace playback::audio::exportcap
