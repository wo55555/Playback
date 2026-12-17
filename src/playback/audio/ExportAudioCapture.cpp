#include "ExportAudioCapture.h"

#include "AudioHooks.h"
#include "ExportAudioWav.h"
#include "FmodMinimal.h"

#include "playback/core/exporting/ExportAudioLedger.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/ExportNaming.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/ports/PlatformHost.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace playback::audio::exportcap {

namespace {

using namespace playback::audio::fmod;

// Non-real-time capture. For the export the game's FMOD output is switched to NOSOUND_NRT: there is no mixer thread,
// and each System::update mixes exactly one DSP block (512 samples at 48 kHz) on the calling thread. The export calls
// update until the frame ledger is satisfied, and a capture DSP at the master group's TAIL (before the fader, so user
// volume does not change the grab) copies every block. The original output and driver are restored at the end.
constexpr int     FirstFrameFlushUpdates = 2; // blocks mixed and dropped after Stop(master) so the ramp is not captured
constexpr int64_t SummaryEvery           = 120; // accepted frames per summary line

enum class Phase : int {
    Discarding, // first-frame cleanup: PCM dropped
    Capturing,  // export frames: PCM queued for the WAV
};

std::atomic<bool>     gInstalled{false};
std::atomic<bool>     gArmed{false};
std::atomic<bool>     gOwnsOutput{false}; // output switched to NRT; game update/enable/device calls are held back
std::atomic<bool>     gGateUpdate{false};
std::atomic<void*>    gOwnedSystemAtomic{nullptr};
std::atomic<uint64_t> gOwnedGenerationAtomic{0};
std::atomic<int>      gPhase{int(Phase::Discarding)};
thread_local bool     tDriving = false; // prevent re-entry while the export thread holds gMutex

class ScopedDrivingGuard {
    bool const mPrevious;

public:
    ScopedDrivingGuard() noexcept : mPrevious(std::exchange(tDriving, true)) {}
    ~ScopedDrivingGuard() { tDriving = mPrevious; }
    ScopedDrivingGuard(ScopedDrivingGuard const&)            = delete;
    ScopedDrivingGuard& operator=(ScopedDrivingGuard const&) = delete;
};

CApi const*              gApi             = nullptr;
hooks::OrigUpdateFloatFn gOrigUpdateFloat = nullptr;
hooks::OrigUpdateFn      gOrigUpdate      = nullptr;

std::mutex gMutex;
void*      gSystem{nullptr};
uint64_t   gSystemGeneration{0};
bool       gSystemReleased{false};
bool       gSystemReleasing{false};
void*      gSoundSystem = nullptr;
void*      gMaster      = nullptr;
void*      gDsp         = nullptr;
bool       gDspAttached = false; // A detached handle still needs release if dspRelease failed.
int        gSavedOutput = -1;
int        gSavedDriver = -1;

// Game calls deferred while the export owns the output; replayed after the restore.
std::mutex                             gPendingMutex;
std::optional<bool>                    gPendingEnable;
std::optional<std::array<uint8_t, 16>> gPendingDevice;

// Sample ledger and downmixed PCM queue (timeline state guarded by gMutex; PCM queue self-guarded).
core::exporting::ExportAudioLedger gLedger;

WavWriter gWav;

// Guarded by gMutex. A job remains pending even if FMOD disappears and releases the mixer gate.
struct CaptureJob {
    bool                                 mJobArmed{};
    bool                                 mJobInterrupted{};
    bool                                 mJobWriteFailed{};
    std::string                          mJobError;
    uint64_t                             mJobFramesWritten{};
    std::filesystem::path                mJobSidecarPath;
    exporting::AudioExportCaptureOutcome mLastOutcome;

    void interrupt(char const* reason) {
        mJobInterrupted = true;
        if (mJobError.empty()) mJobError = reason;
    }

    void writeFailed(char const* reason) {
        mJobWriteFailed = true;
        if (mJobError.empty()) mJobError = reason;
    }
};
CaptureJob gJob;

// Counters for the summary lines. Window counters reset after each summary line.
std::atomic<int64_t> gInch1{0}, gInch2{0}, gInch6{0}, gInch8{0}, gInchOther{0};
std::atomic<int64_t> gLenMin{INT64_MAX}, gLenMax{0};
std::atomic<int64_t> gBlocks{0};

struct Window {
    int64_t firstFrame    = 1;
    int64_t updates       = 0; // update(float) drives
    int64_t mixUpdates    = 0; // demand-driven System::update calls
    double  updMsMax      = 0;
    double  updMsSum      = 0;
    int64_t stalledFrames = 0;
    int64_t paddedSamples = 0;
    int     channelsPeak  = 0;
    float   peak          = 0;
    double  sumSq         = 0;
    int64_t sqCount       = 0;
};
Window  gWin;
int64_t gTotalMixUpdates    = 0;
int64_t gTotalStalledFrames = 0;
int64_t gTotalPadded        = 0;
int     gTotalChannelsPeak  = 0;
float   gTotalPeak          = 0;

void atomicMax(std::atomic<int64_t>& a, int64_t v) {
    int64_t cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {}
}
void atomicMin(std::atomic<int64_t>& a, int64_t v) {
    int64_t cur = a.load(std::memory_order_relaxed);
    while (v < cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {}
}

void countLayout(int inchannels, unsigned int length) {
    switch (inchannels) {
    case 1:
        gInch1.fetch_add(1, std::memory_order_relaxed);
        break;
    case 2:
        gInch2.fetch_add(1, std::memory_order_relaxed);
        break;
    case 6:
        gInch6.fetch_add(1, std::memory_order_relaxed);
        break;
    case 8:
        gInch8.fetch_add(1, std::memory_order_relaxed);
        break;
    default:
        gInchOther.fetch_add(1, std::memory_order_relaxed);
        break;
    }
    atomicMin(gLenMin, int64_t(length));
    atomicMax(gLenMax, int64_t(length));
    gBlocks.fetch_add(1, std::memory_order_relaxed);
}

// A failed detach can leave this callback running on the real mixer. Only silence active NRT capture blocks.
FMOD_RESULT PB_F_CALLBACK
captureRead(FMOD_DSP_STATE*, float* in, float* out, unsigned int length, int inchannels, int* outchannels) {
    *outchannels = inchannels;
    if (inchannels <= 0) return FMOD_OK;
    auto const bytes = size_t(length) * inchannels * sizeof(float);
    if (!gArmed.load() || Phase(gPhase.load()) != Phase::Capturing) {
        if (in && out && in != out) std::memcpy(out, in, bytes);
        return FMOD_OK;
    }
    countLayout(inchannels, length);
    gLedger.pushCapturedBlock(in, length, inchannels);
    if (out) std::memset(out, 0, bytes); // Read first: FMOD may supply an in-place buffer.
    return FMOD_OK;
}

// Without this, FMOD skips the read callback while all inputs are idle, so silent stretches would never reach the
// ledger.
FMOD_RESULT PB_F_CALLBACK
captureShouldProcess(FMOD_DSP_STATE*, FMOD_BOOL, unsigned int, FMOD_CHANNELMASK, int, FMOD_SPEAKERMODE) {
    return FMOD_OK;
}

void resetCounters() {
    gInch1 = gInch2 = gInch6 = gInch8 = gInchOther = 0;
    gLenMin                                        = INT64_MAX;
    gLenMax                                        = 0;
    gBlocks                                        = 0;
    gWin                                           = {};
    gTotalMixUpdates                               = 0;
    gTotalStalledFrames                            = 0;
    gTotalPadded                                   = 0;
    gTotalChannelsPeak                             = 0;
    gTotalPeak                                     = 0;
}

double toDb(double v) { return v > 1e-9 ? 20.0 * std::log10(v) : -180.0; }

void logWindowLocked(char const* tag) {
    if (gWin.updates == 0) return;
    double const rms = gWin.sqCount > 0 ? std::sqrt(gWin.sumSq / double(gWin.sqCount)) : 0.0;
    ports::logInfo(
        "Export audio {} frames=[{},{}] updates={} mixUpdates={} updMsAvg={:.2f} updMsMax={:.2f} stalledFrames={} "
        "padded={} chPeak={} peakDb={:.1f} rmsDb={:.1f} blocks={} inch[1={},2={},6={},8={},other={}] len=[{},{}] "
        "queued={}",
        tag,
        gWin.firstFrame,
        gLedger.acceptedFrames(),
        gWin.updates,
        gWin.mixUpdates,
        gWin.updMsSum / double(gWin.updates),
        gWin.updMsMax,
        gWin.stalledFrames,
        gWin.paddedSamples,
        gWin.channelsPeak,
        toDb(gWin.peak),
        toDb(rms),
        gBlocks.load(),
        gInch1.load(),
        gInch2.load(),
        gInch6.load(),
        gInch8.load(),
        gInchOther.load(),
        gLenMin.load() == INT64_MAX ? 0 : gLenMin.load(),
        gLenMax.load(),
        gLedger.queuedFrames()
    );
    gWin            = {};
    gWin.firstFrame = gLedger.acceptedFrames() + 1;
}

// One bare System::update on this thread: under NRT it mixes one block through the capture DSP.
void mixOneBlockLocked() {
    if (gOrigUpdate(gSystem) != FMOD_OK) gJob.interrupt("FMOD System::update failed during audio capture");
}

void clearUpdateGateLocked() {
    gGateUpdate            = false;
    gOwnedGenerationAtomic = 0;
    gOwnedSystemAtomic     = nullptr;
}

void forgetReplacedSystemLocked() {
    // A release or same-address re-init invalidates all handles, even those retained for a cleanup retry.
    gSystemReleased  = true;
    gSystemReleasing = false;
    gArmed           = false;
    gPhase           = int(Phase::Discarding);
    {
        std::lock_guard plock(gPendingMutex);
        gOwnsOutput = false;
        gPendingEnable.reset();
        gPendingDevice.reset();
    }
    clearUpdateGateLocked();
    gDsp = gMaster = gSystem = gSoundSystem = nullptr;
    gSystemGeneration                       = 0;
    gDspAttached                            = false;
    hooks::setGateUpdateFloat(false, nullptr);
    if (gJob.mJobArmed) gJob.interrupt("FMOD system released or replaced during audio capture");
}

bool systemStillLiveLocked() {
    if (!gSystem) return false;
    auto const status = hooks::systemStatus(gSystem, gSystemGeneration);
    if (gSystemReleased || status == hooks::SystemStatus::ConfirmedReleased) {
        forgetReplacedSystemLocked();
        return false;
    }
    return !gSystemReleasing && status == hooks::SystemStatus::Live;
}

// Teardown holds a lease. Release-begin has exclusive access instead, until the original release runs.
bool canCleanLocked() {
    if (!gSystemReleasing) return systemStillLiveLocked();
    return hooks::systemStatus(gSystem, gSystemGeneration) == hooks::SystemStatus::Releasing;
}

// A native cleanup call can itself reenter System::release on this thread.
struct CleanupScope {
    bool& busy;
    explicit CleanupScope(bool& flag) : busy(flag) { busy = true; }
    ~CleanupScope() { busy = false; }
};

bool removeDspLocked() {
    static bool removing = false; // guarded by gMutex
    if (!gDsp) return true;
    if (removing || !gApi || !canCleanLocked()) return false;
    CleanupScope scope(removing);
    if (gDspAttached) {
        if (!gMaster || gApi->groupRemoveDSP(gMaster, gDsp) != FMOD_OK) return false;
        gDspAttached = false;
        if (!canCleanLocked()) return !gDsp;
    }
    if (gApi->dspRelease(gDsp) != FMOD_OK) return false;
    gDsp = nullptr;
    return true;
}

bool wrapperMatchesLocked() {
    return gSoundSystem && hooks::soundSystemFor(gSystem, gSystemGeneration) == gSoundSystem;
}

bool verifyDriverLocked(int setDriverResult, int& finalDriver) {
    int const result = gApi->getDriver(gSystem, &finalDriver);
    if (gSavedDriver < 0 || (setDriverResult == FMOD_OK && result == FMOD_OK && finalDriver == gSavedDriver))
        return true;
    ports::logWarn(
        "Export audio capture: driver restore pending (saved={}, actual={}, setDriver={}, getDriver={})",
        gSavedDriver,
        finalDriver,
        setDriverResult,
        result
    );
    return false;
}

// Put the game's output and driver back (setOutput restarts on driver 0, so the driver is set after), then replay
// the enable/device calls the game made in the meantime.
bool restoreOutputLocked() {
    static bool restoring = false; // guarded by gMutex
    if (!gOwnsOutput.load()) return true;
    if (restoring || !canCleanLocked()) return false;
    CleanupScope scope(restoring);
    if (!gApi || !gSystem || gSavedOutput < 0 || gSavedOutput == FMOD_OUTPUTTYPE_NOSOUND_NRT) return false;
    int output = -1, driver = -1;
    if (gApi->getOutput(gSystem, &output) != FMOD_OK || output != gSavedOutput) {
        if (!canCleanLocked() || gApi->setOutput(gSystem, gSavedOutput) != FMOD_OK) return false;
    }
    if (!canCleanLocked()) return !gOwnsOutput.load();
    int setDriverResult = FMOD_OK;
    if (gSavedDriver >= 0 && (gApi->getDriver(gSystem, &driver) != FMOD_OK || driver != gSavedDriver)) {
        if (!canCleanLocked()) return !gOwnsOutput.load();
        setDriverResult = gApi->setDriver(gSystem, gSavedDriver);
    }
    if (!canCleanLocked()) return !gOwnsOutput.load();
    int finalOutput = -1, finalDriver = -1;
    if (!verifyDriverLocked(setDriverResult, finalDriver)) return false;
    if (!canCleanLocked() || gApi->getOutput(gSystem, &finalOutput) != FMOD_OK || finalOutput != gSavedOutput)
        return false;
    ports::logInfo(
        "Export audio capture: output restored to {} driver {} (saved {}/{}, setDriver={})",
        finalOutput,
        finalDriver,
        gSavedOutput,
        gSavedDriver,
        setDriverResult
    );

    std::optional<bool>                    enable;
    std::optional<std::array<uint8_t, 16>> device;
    {
        std::lock_guard plock(gPendingMutex);
        gOwnsOutput = false;
        clearUpdateGateLocked();
        enable = std::exchange(gPendingEnable, std::nullopt);
        device = std::exchange(gPendingDevice, std::nullopt);
    }
    if (device && canCleanLocked() && wrapperMatchesLocked()) {
        if (auto const fn = hooks::origSetOutputDeviceFn()) fn(gSoundSystem, device->data());
        ports::logInfo("Export audio capture: replayed deferred setOutputDevice");
    }
    if (enable && canCleanLocked() && wrapperMatchesLocked()) {
        if (auto const fn = hooks::origEnableFn()) fn(gSoundSystem, *enable);
        ports::logInfo("Export audio capture: replayed deferred enable({})", *enable);
    }
    return true;
}

bool retainedLocked() {
    return gArmed.load() || gJob.mJobArmed || gDsp || gDspAttached || gOwnsOutput.load() || gSystemReleasing;
}

char const* teardownLocked(bool stopMaster) {
    ScopedDrivingGuard guard;
    gPhase = int(Phase::Discarding);
    hooks::setGateUpdateFloat(false, nullptr);
    gLedger.clearQueuedPcm();
    if (!gSystem) return nullptr;
    auto lease = hooks::acquireSystemLease(gSystem, gSystemGeneration);
    if (!lease || gSystemReleasing) {
        auto const status = hooks::systemStatus(gSystem, gSystemGeneration);
        if (status == hooks::SystemStatus::ConfirmedReleased) {
            forgetReplacedSystemLocked();
            return nullptr;
        }
        // Neither a pending release nor missing hooks prove that the native handles are dead.
        return status == hooks::SystemStatus::Unhooked ? "FMOD hooks unavailable for cleanup"
                                                       : "FMOD system unavailable for cleanup";
    }
    // Stop export sounds only once. A later detach retry may run during normal gameplay.
    if (stopMaster && gDspAttached && gMaster && gApi) gApi->groupStop(gMaster);
    bool const released = removeDspLocked();
    bool const restored = restoreOutputLocked(); // Restore gameplay even if the DSP is still attached.
    if (!released || !restored) {
        if (!released && !restored) return "FMOD capture DSP cleanup and output restoration failed";
        return !released ? "FMOD capture DSP cleanup failed" : "FMOD output restoration failed";
    }
    gSystem = gSoundSystem = gMaster = nullptr;
    gSystemGeneration                = 0;
    return nullptr;
}

char const* attachDspLocked() {
    void* master = nullptr;
    if (!systemStillLiveLocked() || gJob.mJobInterrupted || gApi->getMasterChannelGroup(gSystem, &master) != FMOD_OK
        || !master || !systemStillLiveLocked() || gJob.mJobInterrupted)
        return "FMOD master channel group unavailable";
    gMaster = master;

    FMOD_DSP_DESCRIPTION desc = {};
    desc.pluginsdkversion     = FMOD_PLUGIN_SDK_VERSION;
    std::snprintf(desc.name, sizeof(desc.name), "PlaybackExportCapture");
    desc.numinputbuffers  = 1;
    desc.numoutputbuffers = 1;
    desc.read             = &captureRead;
    desc.shouldiprocess   = reinterpret_cast<void*>(&captureShouldProcess);

    // The common rollback path owns even a partially created or unattached DSP.
    void*     dsp    = nullptr;
    int const result = gApi->createDSP(gSystem, &desc, &dsp);
    if (!gSystemReleased) gDsp = dsp;
    if (result != FMOD_OK || !gDsp || !systemStillLiveLocked() || !gOwnsOutput.load() || gJob.mJobInterrupted) {
        return "FMOD capture DSP creation failed";
    }
    gPhase = int(Phase::Discarding);
    if (gApi->groupAddDSP(master, FMOD_CHANNELCONTROL_DSP_TAIL, gDsp) != FMOD_OK || !gDsp) {
        return "FMOD capture DSP attachment failed";
    }
    gDspAttached = true;
    if (!systemStillLiveLocked() || !gOwnsOutput.load() || gJob.mJobInterrupted)
        return "FMOD system lost during capture DSP attachment";
    int index = -100, count = -1;
    if (gApi->groupGetDSPIndex) gApi->groupGetDSPIndex(master, gDsp, &index);
    if (gApi->groupGetNumDSPs && systemStillLiveLocked() && !gJob.mJobInterrupted)
        gApi->groupGetNumDSPs(master, &count);
    ports::logInfo("Export audio capture: DSP attached to master TAIL dspIndex={} numDSPs={}", index, count);
    return nullptr;
}

void padWavLocked(uint64_t target) {
    if (target > 0 && !gJob.mJobWriteFailed && !gWav.padTo(target)) {
        gJob.writeFailed("Failed to pad the sidecar WAV");
    }
}

void closeWavLocked() {
    if (!gWav.finalize() || gWav.failed()) gJob.writeFailed("Failed to finalize the sidecar WAV");
}

// Move exactly `need` samples into the WAV: drop owed samples first, then copy, pad any shortfall.
void writeSamplesLocked(int64_t need, bool muteAudio) {
    thread_local std::vector<float> buffer;
    auto const                      slice = gLedger.consumeCapturedFrame(need, buffer);
    if (muteAudio) {
        // Silence only this frame. Keep the rest of the DSP block on the same sample clock across mute boundaries.
        padWavLocked(static_cast<uint64_t>(gLedger.writtenSamples()));
        return;
    }
    if (slice.peak > gWin.peak) gWin.peak = slice.peak;
    gWin.sumSq   += slice.sumSq;
    gWin.sqCount += slice.sqCount;
    if (!gJob.mJobWriteFailed && !buffer.empty() && !gWav.append(buffer.data(), buffer.size())) {
        gJob.writeFailed("Failed to append audio samples to the sidecar WAV");
    }
    if (slice.paddedSamples > 0) {
        padWavLocked(slice.padTargetTotalSamples);
        gWin.paddedSamples += slice.paddedSamples;
        gTotalPadded       += slice.paddedSamples;
    }
}

void checkFrameWriteLocked() {
    if (gJob.mJobWriteFailed) return;
    if (gWav.failed() || !gWav.isOpen()
        || gWav.samplesPerChannel() != static_cast<uint64_t>(gLedger.writtenSamples())) {
        gJob.writeFailed("Failed to write an audio frame to the sidecar WAV");
        return;
    }
    ++gJob.mJobFramesWritten;
}

// Independently verify the bytes and backfilled RIFF sizes after close.
void validateWavLocked() {
    auto const samples = static_cast<uint64_t>(gLedger.idealSamples(gLedger.acceptedFrames()));
    auto const stride  = gWav.channels() * sizeof(float);
    if (gJob.mJobFramesWritten != static_cast<uint64_t>(gLedger.acceptedFrames()) || gWav.samplesPerChannel() != samples
        || (gLedger.acceptedFrames() && !samples)) {
        return gJob.writeFailed("Incomplete audio frame data in sidecar WAV");
    }
    if (samples > (UINT32_MAX - 36) / stride) return gJob.writeFailed("Sidecar WAV exceeds RIFF size limit");
    auto const      bytes = samples * stride;
    std::error_code ec;
    auto const      size = std::filesystem::file_size(gJob.mJobSidecarPath, ec);
    if (ec) return gJob.writeFailed("Sidecar WAV missing or inaccessible after capture");
    if (size != 44 + bytes) return gJob.writeFailed("Sidecar WAV size does not match captured audio");
    std::ifstream        file(gJob.mJobSidecarPath, std::ios::binary);
    std::array<char, 44> header{};
    auto const           word = [&](size_t offset) {
        uint32_t value{};
        std::memcpy(&value, header.data() + offset, sizeof(value));
        return value;
    };
    if (!file.read(header.data(), header.size()) || std::memcmp(header.data(), "RIFF", 4)
        || std::memcmp(header.data() + 8, "WAVEfmt ", 8) || std::memcmp(header.data() + 36, "data", 4)
        || word(4) != 36 + bytes || word(16) != 16 || word(20) != (3u | (uint32_t(gWav.channels()) << 16))
        || word(24) != WavWriter::SampleRate || word(28) != WavWriter::SampleRate * stride
        || word(32) != (stride | (uint32_t(WavWriter::BitsPerSample) << 16)) || word(40) != bytes) {
        gJob.writeFailed("Invalid or unfinished sidecar WAV header");
    }
}

void finalizeLocked() {
    if (!gJob.mJobArmed) return;
    gPhase = int(Phase::Discarding);
    if (!systemStillLiveLocked() || !gDspAttached || !gDsp) gJob.interrupt("Capture DSP lost before finalization");
    if (!gWav.isOpen()) gJob.writeFailed("Sidecar WAV closed before finalization");
    padWavLocked(gLedger.tailPadTarget());
    closeWavLocked();
    validateWavLocked();
    gJob.mJobArmed    = false;
    gJob.mLastOutcome = {!gJob.mJobInterrupted && !gJob.mJobWriteFailed, gJob.mJobSidecarPath, gJob.mJobError};
}

bool hasRequiredApi(CApi const& api) noexcept {
    return api.getOutput && api.setOutput && api.getDriver && api.setDriver && api.getMasterChannelGroup
        && api.createDSP && api.groupAddDSP && api.groupStop && api.groupRemoveDSP && api.dspRelease;
}

bool isAvailableLocked(hooks::SystemLease const& lease) noexcept {
    if (!gInstalled.load() || !lease || !lease.soundSystem()) return false;
    auto const& api = hooks::fmodApi();
    if (!hasRequiredApi(api) || !hooks::origUpdateFn() || !hooks::origUpdateFloatFn()) return false;

    // Hooks can outlive the mixer. Check the master group without retaining a handle across reinitialization.
    void* master = nullptr;
    if (api.getMasterChannelGroup(lease.system(), &master) != FMOD_OK || !master) return false;
    return hooks::isSystemLive(lease.system(), lease.generation())
        && hooks::soundSystemFor(lease.system(), lease.generation()) == lease.soundSystem();
}

} // namespace

bool isAvailable() noexcept {
    if (tDriving) return false;
    std::lock_guard    lock(gMutex);
    ScopedDrivingGuard guard;
    auto               lease = hooks::acquireCurrentSystemLease();
    return isAvailableLocked(lease);
}

bool install() {
    std::lock_guard lock(gMutex);
    if (retainedLocked()) return false;
    gInstalled       = false;
    gApi             = &hooks::fmodApi();
    gOrigUpdateFloat = hooks::origUpdateFloatFn();
    gOrigUpdate      = hooks::origUpdateFn();
    if (!hasRequiredApi(*gApi) || !gOrigUpdate || !gOrigUpdateFloat) {
        ports::logWarn("Export audio capture: required FMOD symbols are unavailable; audio export disabled");
        gApi = nullptr;
        return false;
    }
    hooks::Policy policy;
    // Gate even the inner System::update from our game-layer tick. Only mixOneBlockLocked calls the original
    // directly, bypassing the hook, so a tick cannot force an extra block when the ledger already has enough PCM.
    policy.shouldGateUpdate = [](void* system, uint64_t generation) {
        return gGateUpdate.load() && system == gOwnedSystemAtomic.load() && generation == gOwnedGenerationAtomic.load()
            && generation != 0;
    };
    policy.onSystemReady = [](void*) {
        // The driving thread already holds gMutex and checks the generation when its call returns.
        if (tDriving) return;
        std::lock_guard lock(gMutex);
        if (!gSystem || !hooks::hasConfirmedSystemRelease(gSystem, gSystemGeneration)) return;
        forgetReplacedSystemLocked();
        ports::logWarn("Export audio capture: FMOD system re-initialised during export; audio export disabled");
    };
    policy.onSystemReleaseBegin = [](void* system, uint64_t generation) {
        // A nested release already owns gMutex. Otherwise all leases have drained before this callback.
        std::unique_lock lock(gMutex, std::defer_lock);
        if (!tDriving) lock.lock();
        if (!gSystem || system != gSystem || generation != gSystemGeneration) return;
        ScopedDrivingGuard guard;
        gSystemReleasing = true;
        gArmed           = false;
        gPhase           = int(Phase::Discarding);
        gJob.interrupt("FMOD system release began during audio capture");
        hooks::setGateUpdateFloat(false, nullptr);
        // The hook has exclusive access before native release; keep every failed step retryable on rollback.
        removeDspLocked();
        restoreOutputLocked();
    };
    policy.onSystemReleaseComplete = [](void* system, uint64_t generation, bool released) {
        std::unique_lock lock(gMutex, std::defer_lock);
        if (!tDriving) lock.lock();
        if (!gSystem || system != gSystem || generation != gSystemGeneration) return;
        gSystemReleasing = false;
        if (released) forgetReplacedSystemLocked();
    };
    policy.deferEnable = [](bool enable) {
        if (!gOwnsOutput.load()) return false;
        std::lock_guard plock(gPendingMutex);
        if (!gOwnsOutput.load()) return false;
        gPendingEnable = enable;
        return true;
    };
    policy.deferSetOutputDevice = [](void const* deviceId) {
        if (!gOwnsOutput.load() || !deviceId) return false;
        std::array<uint8_t, 16> id{};
        std::memcpy(id.data(), deviceId, id.size());
        std::lock_guard plock(gPendingMutex);
        if (!gOwnsOutput.load()) return false;
        gPendingDevice = id;
        return true;
    };
    policy.skipStreamPauseWait = [] { return gOwnsOutput.load(); };
    hooks::setPolicy(std::move(policy));
    gInstalled = true;
    return true;
}

[[nodiscard]] bool hasRetainedState() noexcept {
    std::lock_guard lock(gMutex);
    return retainedLocked();
}

[[nodiscard]] bool uninstall() noexcept {
    gInstalled = false;
    try {
        exportEnd();
        if (hasRetainedState()) return false;
        hooks::setPolicy({});
        return true;
    } catch (...) {
        return false;
    }
}

exporting::AudioExportBeginResult exportBegin(exporting::ExportSettings const& settings) {
    std::lock_guard    lock(gMutex);
    ScopedDrivingGuard guard;
    if (gArmed.load() || gJob.mJobArmed) return {false, "An audio capture job is already active"};
    if (retainedLocked()) {
        if (auto const* error = teardownLocked(false)) return {false, error};
    }
    gJob                       = {};
    bool       scratchReserved = false;
    auto const fail            = [&scratchReserved](char const* reason) -> exporting::AudioExportBeginResult {
        gArmed                   = false;
        auto const* cleanupError = teardownLocked(false);
        bool const  wasOpen      = gWav.isOpen();
        if (wasOpen) closeWavLocked();
        if (wasOpen || scratchReserved) {
            std::error_code ec;
            std::filesystem::remove(gJob.mJobSidecarPath, ec);
            if (ec) ports::logWarn("Export audio capture: failed to remove incomplete WAV: {}", ec.message());
        }
        gJob.mJobSidecarPath.clear();
        gJob.mLastOutcome = {false, {}, reason};
        if (cleanupError) gJob.mLastOutcome.errorMessage += std::string("; ") + cleanupError;
        ports::logWarn("Export audio capture: {}", gJob.mLastOutcome.errorMessage);
        return {false, gJob.mLastOutcome.errorMessage};
    };
    gOrigUpdate      = hooks::origUpdateFn();
    gOrigUpdateFloat = hooks::origUpdateFloatFn();
    if (!gOrigUpdate) return fail("FMOD System::update hook unavailable");
    if (!gOrigUpdateFloat) return fail("SoundSystemFMOD::update(float) hook unavailable");
    auto lease = hooks::acquireCurrentSystemLease();
    if (!isAvailableLocked(lease)) return fail("FMOD capture hooks or live mixer unavailable");
    gSystem           = lease.system();
    gSystemGeneration = lease.generation();
    gSystemReleased   = false;
    gSystemReleasing  = false;
    gSoundSystem      = lease.soundSystem();
    gLedger.reset(settings.frameRate.numerator, settings.frameRate.denominator, settings.audioStereo);
    gSavedOutput = -1;
    gSavedDriver = -1;
    {
        std::lock_guard plock(gPendingMutex);
        gPendingEnable.reset();
        gPendingDevice.reset();
    }
    resetCounters();
    try {
        auto target = settings.outputDirectory / exporting::utf8Path(exporting::audioCaptureFileName(settings));
        if (settings.format == exporting::ExportFormat::Mp4Video
            && exporting::containerMuxesAudio(settings.container)) {
            if (target.has_parent_path()) std::filesystem::create_directories(target.parent_path());
            auto scratch = exporting::reserveUniqueScratchPath(target, "capture", ".wav");
            if (!scratch) {
                gJob.writeFailed("Unable to reserve the audio capture WAV");
                return fail(gJob.mJobError.c_str());
            }
            target          = std::move(*scratch);
            scratchReserved = true;
        }
        gJob.mJobSidecarPath = std::move(target);
        if (!gWav.open(gJob.mJobSidecarPath, gLedger.isStereo() ? uint16_t{2} : uint16_t{1})) {
            gJob.writeFailed("Unable to create the audio sidecar WAV");
            return fail(gJob.mJobError.c_str());
        }
    } catch (std::filesystem::filesystem_error const&) {
        gJob.writeFailed("Invalid or inaccessible audio sidecar WAV path");
        return fail(gJob.mJobError.c_str());
    }
    if (!systemStillLiveLocked() || !wrapperMatchesLocked())
        return fail("FMOD system replaced while opening the audio sidecar WAV");
    // Swallow the game's own SoundSystemFMOD::update(float) so replayed sounds stay paused during the seek; the export
    // calls it once per accepted frame instead.
    hooks::setGateUpdateFloat(true, gSoundSystem);
    if (gApi->getOutput(gSystem, &gSavedOutput) != FMOD_OK || gSavedOutput < 0)
        return fail("Unable to save the current FMOD output");
    if (gSavedOutput == FMOD_OUTPUTTYPE_NOSOUND_NRT) return fail("FMOD output is already non-real-time");
    if (!systemStillLiveLocked() || gApi->getDriver(gSystem, &gSavedDriver) != FMOD_OK || gSavedDriver < 0)
        return fail("Unable to save the current FMOD driver");
    if (!systemStillLiveLocked() || !wrapperMatchesLocked() || gJob.mJobInterrupted)
        return fail("FMOD system lost before switching output");
    gOwnedSystemAtomic     = gSystem;
    gOwnedGenerationAtomic = gSystemGeneration;
    gGateUpdate            = true;
    gOwnsOutput            = true; // defer enable/device changes from here on
    int const result       = gApi->setOutput(gSystem, FMOD_OUTPUTTYPE_NOSOUND_NRT);
    if (!systemStillLiveLocked() || !gOwnsOutput.load() || gJob.mJobInterrupted)
        return fail("FMOD system replaced while switching output");
    int output = -1;
    if (result != FMOD_OK || gApi->getOutput(gSystem, &output) != FMOD_OK || output != FMOD_OUTPUTTYPE_NOSOUND_NRT) {
        ports::logWarn("Export audio capture: setOutput(NOSOUND_NRT) result={} output={}", result, output);
        return fail("Unable to switch FMOD to NOSOUND_NRT output");
    }
    if (auto const* reason = attachDspLocked()) return fail(reason);
    gArmed = true;
    if (!systemStillLiveLocked() || !wrapperMatchesLocked() || !gDspAttached || !gOwnsOutput.load()
        || gJob.mJobInterrupted)
        return fail("FMOD system replaced while attaching capture DSP");
    gJob.mJobArmed = true;
    ports::logInfo(
        "Export audio capture: armed (NRT), savedOutput={} savedDriver={} channels={} fps={}/{}",
        gSavedOutput,
        gSavedDriver,
        gLedger.isStereo() ? 2 : 1,
        gLedger.frameNum(),
        gLedger.frameDen()
    );
    return {true, {}};
}

void exportEnd() {
    std::lock_guard lock(gMutex);
    if (!retainedLocked()) return;
    bool const wasArmed = gArmed.exchange(false);
    if (wasArmed) {
        logWindowLocked("frames");
        ports::logInfo(
            "Export audio summary: accepted={} written={} expected={} blocks={} mixUpdates={} stalledFrames={} "
            "padded={} chPeak={} peakDb={:.1f}",
            gLedger.acceptedFrames(),
            gLedger.writtenSamples(),
            gLedger.idealSamples(gLedger.acceptedFrames()),
            gBlocks.load(),
            gTotalMixUpdates,
            gTotalStalledFrames,
            gTotalPadded,
            gTotalChannelsPeak,
            toDb(gTotalPeak)
        );
    }
    finalizeLocked();
    if (auto const* error = teardownLocked(wasArmed)) {
        auto& outcome = gJob.mLastOutcome;
        outcome.ok    = false;
        if (wasArmed || outcome.errorMessage.empty()) {
            if (!outcome.errorMessage.empty()) outcome.errorMessage += "; ";
            outcome.errorMessage += error;
        }
        ports::logWarn("Export audio capture: {}; retaining state for retry", error);
    }
}

void onFrameAccepted(uint64_t frameIndex, bool hardCut, bool muteAudio) {
    if (tDriving || !gArmed.load()) return;
    std::lock_guard    lock(gMutex);
    ScopedDrivingGuard driving;
    if (!gJob.mJobArmed || !gArmed.load()) return;
    auto lease = hooks::acquireSystemLease(gSystem, gSystemGeneration);
    if (!lease || gSystemReleasing || lease.soundSystem() != gSoundSystem) {
        auto const status = hooks::systemStatus(gSystem, gSystemGeneration);
        if (status == hooks::SystemStatus::ConfirmedReleased) forgetReplacedSystemLocked();
        else if (status == hooks::SystemStatus::Releasing) gJob.interrupt("FMOD system releasing during audio capture");
        else gJob.interrupt("FMOD system or wrapper unavailable during audio capture");
        return;
    }
    if (!gSoundSystem || !gDspAttached || !gDsp || !gMaster) {
        gJob.interrupt("FMOD capture DSP or sound system lost during export");
        return;
    }

    auto const transition = gLedger.beginFrame(frameIndex, hardCut);
    if (transition == core::exporting::AudioFrameTransition::DuplicateIgnored) return;
    if (transition == core::exporting::AudioFrameTransition::FirstFrame) {
        // seek -> Running boundary: stop everything replayed during the seek, mix and drop the stop ramp, then start
        // the ledger at zero.
        gApi->groupStop(gMaster);
        if (!gArmed.load() || !systemStillLiveLocked()) return;
        gPhase = int(Phase::Discarding);
        for (int i = 0; i < FirstFrameFlushUpdates; ++i) {
            mixOneBlockLocked();
            if (!gArmed.load() || !systemStillLiveLocked()) return;
        }
        gLedger.resetTimelineAfterFirstFrameFlush();
        gPhase = int(Phase::Capturing);
        ports::logInfo("Export audio capture: first frame accepted, seek sounds stopped");
    } else if (transition == core::exporting::AudioFrameTransition::HardCut) {
        // Cut boundary between non-contiguous clips: stop sounds spawned during the cut seek and flush the stop ramp.
        gApi->groupStop(gMaster);
        if (!gArmed.load() || !systemStillLiveLocked()) return;
        gPhase = int(Phase::Discarding);
        for (int i = 0; i < FirstFrameFlushUpdates; ++i) {
            mixOneBlockLocked();
            if (!gArmed.load() || !systemStillLiveLocked()) return;
        }
        gLedger.clearQueuedPcm();
        gLedger.resetPadDebt();
        gPhase = int(Phase::Capturing);
    }
    gLedger.commitFrameAccepted(frameIndex);

    // Tick channels and listeners once per frame, independently of how many DSP blocks we need below.
    if (!gArmed.load() || !wrapperMatchesLocked()) {
        gJob.interrupt("FMOD wrapper changed during audio capture");
        return;
    }
    auto const t0 = std::chrono::steady_clock::now();
    {
        hooks::UpdateFloatDriveScope drive;
        gOrigUpdateFloat(gSoundSystem, gLedger.frameDurationSeconds());
    }
    if (!gArmed.load() || !systemStillLiveLocked()) return;
    double const ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    ++gWin.updates;
    gWin.updMsSum += ms;
    gWin.updMsMax  = std::max(gWin.updMsMax, ms);
    if (gApi->getChannelsPlaying) {
        int playing = 0, real = 0;
        if (gApi->getChannelsPlaying(gSystem, &playing, &real) == 0) {
            gWin.channelsPeak  = std::max(gWin.channelsPeak, playing);
            gTotalChannelsPeak = std::max(gTotalChannelsPeak, playing);
        }
        if (!gArmed.load() || !systemStillLiveLocked()) return;
    }

    // Mix until the queue covers this frame (plus any samples owed for earlier padding), then take exactly that.
    int64_t const need     = gLedger.samplesNeededForCurrentFrame();
    int const     maxMixes = core::exporting::ExportAudioLedger::maxExtraMixesFor(need);
    int           mixes    = 0;
    while (gLedger.needsMoreSamples(need) && mixes < maxMixes) {
        int64_t const before = gBlocks.load();
        mixOneBlockLocked();
        if (!gArmed.load() || !systemStillLiveLocked()) return;
        ++mixes;
        if (gBlocks.load() == before) break; // the DSP did not run: output not started or suspended
    }
    gWin.mixUpdates  += mixes;
    gTotalMixUpdates += mixes;
    if (gLedger.needsMoreSamples(need)) {
        gJob.interrupt("FMOD capture DSP stopped supplying audio samples during export");
        ++gWin.stalledFrames;
        if (gTotalStalledFrames++ == 0)
            ports::logWarn(
                "Export audio capture: mixer produced no samples at frame {}; padding silence",
                gLedger.acceptedFrames()
            );
    }
    writeSamplesLocked(need, muteAudio);
    checkFrameWriteLocked();
    gTotalPeak = std::max(gTotalPeak, gWin.peak);
    if (gLedger.acceptedFrames() % SummaryEvery == 0) logWindowLocked("frames");
}

void finalizeSidecar() {
    std::lock_guard lock(gMutex);
    finalizeLocked();
}

exporting::AudioExportCaptureOutcome captureOutcome() {
    std::lock_guard lock(gMutex);
    return gJob.mLastOutcome;
}

bool sessionActive() { return gArmed.load(); }

bool capturing() {
    std::lock_guard lock(gMutex);
    return gDspAttached && gJob.mJobArmed;
}

std::filesystem::path sidecarPath() {
    std::lock_guard lock(gMutex);
    return gJob.mJobSidecarPath;
}

} // namespace playback::audio::exportcap
