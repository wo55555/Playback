#include "ExportAudioCapture.h"

#include "AudioHooks.h"
#include "ExportAudioWav.h"
#include "FmodMinimal.h"

#include "playback/core/exporting/ExportAudioLedger.h"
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

std::atomic<bool> gArmed{false};
std::atomic<bool> gOwnsOutput{false}; // output switched to NRT; game update/enable/device calls are held back
std::atomic<int>  gPhase{int(Phase::Discarding)};
thread_local bool tDriving = false; // this thread is mixing for the export; let System::update through

CApi const*              gApi             = nullptr;
hooks::OrigUpdateFloatFn gOrigUpdateFloat = nullptr;
hooks::OrigUpdateFn      gOrigUpdate      = nullptr;

std::mutex gMutex;
void*      gSystem      = nullptr;
void*      gSoundSystem = nullptr;
void*      gMaster      = nullptr;
void*      gDsp         = nullptr;
bool       gCapturing   = false;
bool       gWavOk       = false;
int        gSavedOutput = -1;
int        gSavedDriver = -1;

// Game calls deferred while the export owns the output; replayed after the restore.
std::mutex                             gPendingMutex;
std::optional<bool>                    gPendingEnable;
std::optional<std::array<uint8_t, 16>> gPendingDevice;

// Sample ledger and downmixed PCM queue (timeline state guarded by gMutex; PCM queue self-guarded).
core::exporting::ExportAudioLedger gLedger;

WavWriter             gWav;
std::filesystem::path gSidecar;

// Counters for the summary lines. Window counters reset after each summary line.
std::atomic<int64_t> gInch1{0}, gInch2{0}, gInch6{0}, gInch8{0}, gInchOther{0};
std::atomic<int64_t> gLenMin{INT64_MAX}, gLenMax{0};
std::atomic<int64_t> gBlocks{0};

struct Window {
    int64_t firstFrame    = 1;
    int64_t updates       = 0; // update(float) drives
    int64_t mixUpdates    = 0; // extra bare System::update calls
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

// Runs inside System::update on the driving thread (NRT has no mixer thread). Output is zeroed: nothing is audible
// under NRT anyway, and it keeps the DSP silent if it outlives the restore by mistake.
FMOD_RESULT PB_F_CALLBACK
captureRead(FMOD_DSP_STATE*, float* in, float* out, unsigned int length, int inchannels, int* outchannels) {
    *outchannels = inchannels;
    if (out && inchannels > 0) std::memset(out, 0, size_t(length) * inchannels * sizeof(float));
    countLayout(inchannels, length);
    if (Phase(gPhase.load()) == Phase::Capturing) gLedger.pushCapturedBlock(in, length, inchannels);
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
    tDriving = true;
    gOrigUpdate(gSystem);
    tDriving = false;
}

void releaseDspLocked() {
    if (gDsp && gApi) {
        if (gMaster) gApi->groupRemoveDSP(gMaster, gDsp);
        gApi->dspRelease(gDsp);
    }
    gDsp       = nullptr;
    gCapturing = false;
    gPhase     = int(Phase::Discarding);
    gLedger.clearQueuedPcm();
}

// Put the game's output and driver back (setOutput restarts on driver 0, so the driver is set after), then replay
// the enable/device calls the game made in the meantime.
void restoreOutputLocked() {
    if (!gOwnsOutput.exchange(false)) return;
    int output = -1, driver = -1;
    gApi->getOutput(gSystem, &output);
    int setOutputResult = 0, setDriverResult = 0;
    if (gSavedOutput >= 0 && output != gSavedOutput) setOutputResult = gApi->setOutput(gSystem, gSavedOutput);
    gApi->getDriver(gSystem, &driver);
    if (gSavedDriver >= 0 && driver != gSavedDriver) setDriverResult = gApi->setDriver(gSystem, gSavedDriver);
    int finalOutput = -1, finalDriver = -1;
    gApi->getOutput(gSystem, &finalOutput);
    gApi->getDriver(gSystem, &finalDriver);
    ports::logInfo(
        "Export audio capture: output restored to {} driver {} (saved {}/{}, setOutput={}, setDriver={})",
        finalOutput,
        finalDriver,
        gSavedOutput,
        gSavedDriver,
        setOutputResult,
        setDriverResult
    );

    std::optional<bool>                    enable;
    std::optional<std::array<uint8_t, 16>> device;
    {
        std::lock_guard plock(gPendingMutex);
        enable = std::exchange(gPendingEnable, std::nullopt);
        device = std::exchange(gPendingDevice, std::nullopt);
    }
    if (device && gSoundSystem) {
        if (auto const fn = hooks::origSetOutputDeviceFn()) fn(gSoundSystem, device->data());
        ports::logInfo("Export audio capture: replayed deferred setOutputDevice");
    }
    if (enable && gSoundSystem) {
        if (auto const fn = hooks::origEnableFn()) fn(gSoundSystem, *enable);
        ports::logInfo("Export audio capture: replayed deferred enable({})", *enable);
    }
}

void disarmLocked(char const* why) {
    ports::logWarn("Export audio capture: {}; audio export disabled", why);
    releaseDspLocked();
    restoreOutputLocked();
    gArmed = false;
    hooks::setGateUpdateFloat(false);
}

bool attachDspLocked() {
    void* master = nullptr;
    if (gApi->getMasterChannelGroup(gSystem, &master) != 0 || !master) return false;
    gMaster = master;

    FMOD_DSP_DESCRIPTION desc = {};
    desc.pluginsdkversion     = FMOD_PLUGIN_SDK_VERSION;
    std::snprintf(desc.name, sizeof(desc.name), "PlaybackExportCapture");
    desc.numinputbuffers  = 1;
    desc.numoutputbuffers = 1;
    desc.read             = &captureRead;
    desc.shouldiprocess   = reinterpret_cast<void*>(&captureShouldProcess);

    void* dsp = nullptr;
    if (gApi->createDSP(gSystem, &desc, &dsp) != 0 || !dsp) return false;
    gPhase = int(Phase::Discarding);
    if (gApi->groupAddDSP(master, FMOD_CHANNELCONTROL_DSP_TAIL, dsp) != 0) {
        gApi->dspRelease(dsp);
        return false;
    }
    gDsp       = dsp;
    gCapturing = true;
    int index = -100, count = -1;
    if (gApi->groupGetDSPIndex) gApi->groupGetDSPIndex(master, dsp, &index);
    if (gApi->groupGetNumDSPs) gApi->groupGetNumDSPs(master, &count);
    ports::logInfo("Export audio capture: DSP attached to master TAIL dspIndex={} numDSPs={}", index, count);
    return true;
}

// Move exactly `need` samples into the WAV: drop owed samples first, then copy, pad any shortfall.
void writeSamplesLocked(int64_t need) {
    thread_local std::vector<float> buffer;
    auto const                      slice = gLedger.consumeCapturedFrame(need, buffer);
    if (slice.peak > gWin.peak) gWin.peak = slice.peak;
    gWin.sumSq   += slice.sumSq;
    gWin.sqCount += slice.sqCount;
    if (gWavOk && !buffer.empty()) {
        gWav.append(buffer.data(), buffer.size());
    }
    if (slice.paddedSamples > 0) {
        if (gWavOk && slice.padTargetTotalSamples > 0) gWav.padTo(slice.padTargetTotalSamples);
        gWin.paddedSamples += slice.paddedSamples;
        gTotalPadded       += slice.paddedSamples;
    }
}

bool openWavLocked() {
    if (gSidecar.empty()) return false;
    gWavOk = gWav.open(gSidecar, gLedger.isStereo() ? uint16_t{2} : uint16_t{1});
    if (!gWavOk) ports::logWarn("Export audio capture: unable to open sidecar WAV {}", gSidecar.string());
    return gWavOk;
}

void padTailLocked() {
    if (gCapturing && gWavOk) {
        if (uint64_t const target = gLedger.tailPadTarget(); target > 0) gWav.padTo(target);
    }
}

} // namespace

bool install() {
    gApi             = &hooks::fmodApi();
    gOrigUpdateFloat = hooks::origUpdateFloatFn();
    gOrigUpdate      = hooks::origUpdateFn();
    if (!gApi->getOutput || !gApi->setOutput || !gApi->getDriver || !gApi->setDriver || !gApi->getMasterChannelGroup
        || !gApi->createDSP || !gApi->groupAddDSP || !gApi->groupStop || !gApi->groupRemoveDSP || !gApi->dspRelease) {
        ports::logWarn("Export audio capture: required FMOD symbols are unavailable; audio export disabled");
        gApi = nullptr;
        return false;
    }
    hooks::Policy policy;
    // The game's own System::update calls (Ore UI stream helpers) would mix blocks outside the ledger.
    policy.shouldGateUpdate = [] { return gOwnsOutput.load() && !tDriving; };
    policy.onSystemReady    = [](void* system) {
        if (!gArmed.load()) return;
        std::lock_guard lock(gMutex);
        if (system == gSystem) return;
        // A fresh system means the old one (and our DSP) is gone; nothing to restore on it.
        gOwnsOutput = false;
        gDsp        = nullptr;
        gCapturing  = false;
        gArmed      = false;
        hooks::setGateUpdateFloat(false);
        ports::logWarn("Export audio capture: FMOD system re-initialised during export; audio export disabled");
    };
    policy.deferEnable = [](bool enable) {
        if (!gOwnsOutput.load()) return false;
        std::lock_guard plock(gPendingMutex);
        gPendingEnable = enable;
        return true;
    };
    policy.deferSetOutputDevice = [](void const* deviceId) {
        if (!gOwnsOutput.load() || !deviceId) return false;
        std::array<uint8_t, 16> id{};
        std::memcpy(id.data(), deviceId, id.size());
        std::lock_guard plock(gPendingMutex);
        gPendingDevice = id;
        return true;
    };
    policy.skipStreamPauseWait = [] { return gOwnsOutput.load(); };
    hooks::setPolicy(std::move(policy));
    return true;
}

void uninstall() {
    exportEnd();
    hooks::setPolicy({});
}

void exportBegin(exporting::ExportSettings const& settings) {
    if (!gApi) return;
    std::lock_guard lock(gMutex);
    gLedger.reset(settings.frameRate.numerator, settings.frameRate.denominator, settings.audioStereo);
    gSidecar     = settings.outputDirectory / exporting::utf8Path(exporting::audioCaptureFileName(settings));
    gWavOk       = false;
    gSavedOutput = -1;
    gSavedDriver = -1;
    {
        std::lock_guard plock(gPendingMutex);
        gPendingEnable.reset();
        gPendingDevice.reset();
    }
    resetCounters();
    openWavLocked();
    gArmed = true;
    // Swallow the game's own SoundSystemFMOD::update(float) so replayed sounds stay paused during the seek; the export
    // calls it once per accepted frame instead.
    hooks::setGateUpdateFloat(true);
    gSoundSystem = hooks::currentSoundSystem();
    gSystem      = hooks::currentSystem();
    if (!gSoundSystem || !gSystem) {
        disarmLocked("no live FMOD system");
        gWav.finalize();
        return;
    }

    gApi->getOutput(gSystem, &gSavedOutput);
    gApi->getDriver(gSystem, &gSavedDriver);
    gOwnsOutput      = true; // defer enable/device changes from here on
    int const result = gApi->setOutput(gSystem, FMOD_OUTPUTTYPE_NOSOUND_NRT);
    int       output = -1;
    gApi->getOutput(gSystem, &output);
    if (result != 0 || output != FMOD_OUTPUTTYPE_NOSOUND_NRT) {
        ports::logWarn("Export audio capture: setOutput(NOSOUND_NRT) result={} output={}", result, output);
        disarmLocked("unable to switch FMOD to non-real-time output");
        gWav.finalize();
        return;
    }
    if (!attachDspLocked()) {
        disarmLocked("unable to attach the capture DSP");
        gWav.finalize();
        return;
    }
    ports::logInfo(
        "Export audio capture: armed (NRT), savedOutput={} savedDriver={} sidecar={} channels={} fps={}/{}",
        gSavedOutput,
        gSavedDriver,
        gSidecar.string(),
        gLedger.isStereo() ? 2 : 1,
        gLedger.frameNum(),
        gLedger.frameDen()
    );
}

void exportEnd() {
    bool const      wasArmed = gArmed.exchange(false);
    std::lock_guard lock(gMutex);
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
    padTailLocked();
    // Kill the export-timeline sounds so they do not resume on the real output.
    if (gCapturing && gMaster && gApi) gApi->groupStop(gMaster);
    releaseDspLocked();
    if (gApi) restoreOutputLocked();
    hooks::setGateUpdateFloat(false);
    gWav.finalize();
    gSystem      = nullptr;
    gSoundSystem = nullptr;
    gMaster      = nullptr;
    gWavOk       = false;
}

void onFrameAccepted(uint64_t frameIndex, bool hardCut, bool muteAudio) {
    if (!gArmed.load()) return;
    std::lock_guard lock(gMutex);
    if (!gSoundSystem || !gCapturing) return;

    auto const transition = gLedger.beginFrame(frameIndex, hardCut);
    if (transition == core::exporting::AudioFrameTransition::DuplicateIgnored) return;
    if (transition == core::exporting::AudioFrameTransition::FirstFrame) {
        // seek -> Running boundary: stop everything replayed during the seek, mix and drop the stop ramp, then start
        // the ledger at zero.
        gApi->groupStop(gMaster);
        gPhase = int(Phase::Discarding);
        for (int i = 0; i < FirstFrameFlushUpdates; ++i) mixOneBlockLocked();
        gLedger.resetTimelineAfterFirstFrameFlush();
        gPhase = int(Phase::Capturing);
        ports::logInfo("Export audio capture: first frame accepted, seek sounds stopped");
    } else if (transition == core::exporting::AudioFrameTransition::HardCut) {
        // Cut boundary between non-contiguous clips: stop sounds spawned during the cut seek and flush the stop ramp.
        gApi->groupStop(gMaster);
        gPhase = int(Phase::Discarding);
        for (int i = 0; i < FirstFrameFlushUpdates; ++i) mixOneBlockLocked();
        gLedger.clearQueuedPcm();
        gLedger.resetPadDebt();
        gPhase = int(Phase::Capturing);
    }
    gLedger.commitFrameAccepted(frameIndex);

    gPhase = muteAudio ? int(Phase::Discarding) : int(Phase::Capturing);

    // One game-layer audio tick per frame: unpause new channels, submit listeners, clean up finished sounds. Its inner
    // System::update mixes the frame's first block.
    auto const t0 = std::chrono::steady_clock::now();
    {
        hooks::UpdateFloatDriveScope drive;
        tDriving = true;
        gOrigUpdateFloat(gSoundSystem, gLedger.frameDurationSeconds());
        tDriving = false;
    }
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
    }

    int64_t const need = gLedger.samplesNeededForCurrentFrame();
    if (muteAudio) {
        if (uint64_t const padTarget = gLedger.consumeMutedFrame(need); gWavOk && padTarget > 0) {
            gWav.padTo(padTarget);
        }
        gPhase = int(Phase::Capturing);
        if (gLedger.acceptedFrames() % SummaryEvery == 0) logWindowLocked("frames");
        return;
    }

    // Mix until the queue covers this frame (plus any samples owed for earlier padding), then take exactly that.
    int const maxMixes = core::exporting::ExportAudioLedger::maxExtraMixesFor(need);
    int       mixes    = 0;
    while (gLedger.needsMoreSamples(need) && mixes < maxMixes) {
        int64_t const before = gBlocks.load();
        mixOneBlockLocked();
        ++mixes;
        if (gBlocks.load() == before) break; // the DSP did not run: output not started or suspended
    }
    gWin.mixUpdates  += mixes;
    gTotalMixUpdates += mixes;
    if (gLedger.needsMoreSamples(need)) {
        ++gWin.stalledFrames;
        if (gTotalStalledFrames++ == 0)
            ports::logWarn(
                "Export audio capture: mixer produced no samples at frame {}; padding silence",
                gLedger.acceptedFrames()
            );
    }
    writeSamplesLocked(need);
    gTotalPeak = std::max(gTotalPeak, gWin.peak);
    if (gLedger.acceptedFrames() % SummaryEvery == 0) logWindowLocked("frames");
}

void finalizeSidecar() {
    std::lock_guard lock(gMutex);
    padTailLocked();
    gWav.finalize();
}

bool sessionActive() { return gArmed.load(); }

bool capturing() { return gCapturing; }

std::filesystem::path sidecarPath() {
    std::lock_guard lock(gMutex);
    return gSidecar;
}

} // namespace playback::audio::exportcap
