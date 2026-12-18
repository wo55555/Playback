#pragma once

#include "playback/game/Audio.h"
#include "playback/game/Client.h"
#include "playback/game/Render.h"
#include "playback/game/System.h"
#include "playback/game/View.h"
#include "playback/game/World.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace playback::game::fake {

struct ScopedFakeContext {
    ScopedFakeContext();
    ScopedFakeContext(const ScopedFakeContext&)            = delete;
    ScopedFakeContext& operator=(const ScopedFakeContext&) = delete;
    Context&           get() const { return *ctx; }
    Context&           operator*() const { return get(); }
                       operator Context&() const { return get(); }

    std::unique_ptr<Context, decltype(&destroyContext)> ctx{createContext(), destroyContext};
};

// Reset between tests, after stopping external producers and joining driver threads.
void       reset(Context&);
void       setGameVersion(Context&, std::string);
void       setPlatformName(Context&, std::string);
void       setStoragePaths(Context&, StoragePaths);
void       setSteadyNowNs(Context&, std::int64_t);
void       setWallNowMs(Context&, std::int64_t);
void       setTouchPrimary(Context&, bool);
void       setLocale(Context&, std::string);
void       setProbeResult(Context&, Status);
void       setCapabilities(Context&, CapabilitySnapshot);
void       setAllCapabilitiesAvailable(Context&, bool, std::string reason = {});
void       setMaxPendingTasks(Context&, std::size_t);
void       setMaxPendingCaptures(Context&, std::size_t);
void       setMaxPendingPicks(Context&, std::size_t);
void       setSessionState(Context&, SessionState);
WorldGuard advanceWorldGuard(Context&, std::int32_t dimensionId);
void       setSurfaceMetrics(Context&, SurfaceMetrics);
void       setLiveCameraPose(Context&, CameraPose);
void       setLiveWorldSnapshot(Context&, LiveWorldSnapshot);
void       setLiveActors(Context&, std::vector<LiveActorSnapshot>);
// Resolve the oldest pending pick, or prime the next request if the queue is empty.
void setNextBlockPickResult(Context&, BlockPickResult);
void setMountFailures(Context&, std::vector<Error>);
void setPersistentCodecReady(Context&, bool);

void emitClientTick(Context&, const TickSample&);
void emitPacket(Context&, const PacketView&);
void emitSessionChanged(Context&, const SessionState&);
void emitOverlayRender(Context&);
bool runNextTask(Context&);
bool completeNextFrameCapture(Context&, bool succeed = true);
void emitAudioChunk(Context&, AudioChunk);
bool completeNextAudioReceipt(Context&, TaskOutcome outcome = TaskOutcome::Executed);

std::vector<std::string>             traceSnapshot(Context&);
void                                 clearTrace(Context&);
std::size_t                          inFlightCallbackCount(Context&);
std::size_t                          sentPacketCount(Context&);
std::size_t                          injectedSubChunkCount(Context&);
InputAuthorityState                  lastInputAuthority(Context&);
std::optional<CameraPose>            activeCameraOverride(Context&);
std::optional<WorldEnvironmentState> activeWorldEnvironment(Context&);
std::optional<double>                exportClockOverride(Context&);
bool                                 exportEcoMode(Context&);
std::optional<float>                 activeMasterGain(Context&);
bool                                 forceHideHud(Context&);
std::vector<std::string>             logMessages(Context&);

} // namespace playback::game::fake
