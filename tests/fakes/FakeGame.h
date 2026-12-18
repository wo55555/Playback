#pragma once

#include "playback/game/Audio.h"
#include "playback/game/Client.h"
#include "playback/game/Render.h"
#include "playback/game/System.h"
#include "playback/game/View.h"
#include "playback/game/World.h"
#include <cstdint>
#include <map>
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
void       setFrameCaptureAvailable(Context& ctx, bool available, bool forExport = false);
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

struct SentPacket {
    std::uint32_t packetId{};
    std::string   payload;
    WorldGuard    guard{};
};
struct NativeChunkBatch {
    WorldGuard                        guard{};
    std::vector<SerializedPacketData> packets;
    bool                              isSnapshot{};
};
struct ReplayViewState {
    std::optional<CameraPose>     observer;
    FollowPresentationState       follow;
    bool                          thirdPerson{};
    bool                          particlesHidden{};
    bool                          particleAgingPaused{};
    std::map<std::uint64_t, bool> entityVisibility;
};
struct ReplayState {
    ReplayIsolationState                               isolation;
    bool                                               simulationPaused{};
    float                                              simulationTimeScale{1.0f};
    bool                                               levelSimPaused{};
    bool                                               exportTimelineActive{};
    bool                                               seekBulkCatchUp{};
    bool                                               screenPreviewActive{};
    std::string                                        archivePath;
    std::optional<LaunchWorldRequest>                  launchRequest;
    std::optional<DimensionChangeRequest>              dimensionRequest;
    std::vector<std::string>                           deletedLevels;
    std::optional<std::int64_t>                        deadlineSteadyNs;
    bool                                               isExportSeek{};
    ReplayViewState                                    view;
    AudioListenerData                                  listener;
    std::map<std::uint64_t, std::vector<std::uint8_t>> memorySoundCache;
};
ReplayState replayState(Context&);
void        pushSubChunkRequest(Context&, std::string payload);
void        setReplayResourcePackStatus(Context&, ReplayResourcePackStatusData);
void        setLaunchWorldStatus(Context&, world::LaunchWorldStatus);
void        setDimensionChangeStatus(Context&, world::DimensionChangeStatus);
void        setClientCameraCapture(Context&, CameraPose);
void        setCameraRayClip(Context&, std::optional<core::model::Vec3>);
void        setScreenState(Context&, ScreenState);
void        setChunkDrainStatus(Context&, world::ChunkDrainStatus);
void        failNextReplayCall(
           Context&,
           std::string primitive,
           ErrorCode   code   = ErrorCode::Failed,
           std::string reason = "injected failure"
       );
std::vector<SentPacket>                     traceSentPackets(Context&);
std::vector<PersistentBlockUpdateData>      tracePersistentBlocks(Context&);
std::vector<PersistentItemUpdateData>       tracePersistentItems(Context&);
std::vector<EntityMoveSampleData>           traceEntityMoves(Context&);
std::vector<NativeChunkBatch>               traceNativeChunks(Context&);
std::vector<MemorySoundPlayRequest>         traceMemorySounds(Context&);
std::vector<std::pair<std::uint64_t, bool>> traceEntityVisibility(Context&);

struct RecordingInputs {
    std::int32_t                                                   protocolVersion{};
    int                                                            localViewSampleRate{60};
    std::optional<RecordingCameraSample>                           camera;
    std::optional<SerializedPacketData>                            itemRegistry;
    std::optional<WorldSnapshotStepResult>                         initialSnapshot;
    std::optional<WorldSnapshotStepResult>                         rotationSnapshot;
    TerrainCaptureOutput                                           terrain;
    RecordingTickDeltaData                                         persistentUpdates;
    RecordingTickDeltaData                                         liveDelta;
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> packEntries;
    std::size_t                                                    packCount{};
};

struct RecordingState {
    bool                                                             packetCaptureEnabled{};
    bool                                                             paused{};
    bool                                                             replayIsolation{};
    std::optional<RecordingSessionInfo>                              session;
    std::optional<RecordingStopKind>                                 stopKind;
    std::optional<std::string>                                       stagingDir;
    std::optional<bool>                                              packsAborted;
    std::vector<std::pair<std::uint16_t, std::vector<std::uint8_t>>> configPackets;
    std::optional<WorldSnapshotStepRequest>                          lastRequest;
    bool                                                             finalPass{};
    bool                                                             workersActive{};
    std::optional<WorldGuard>                                        rotationGuard;
    std::optional<WorldSnapshotStepResult>                           committed;
    std::vector<SerializedPacketData>                                dirtyPackets;
    std::uint64_t                                                    worldSessionId{};
    std::optional<std::pair<std::int32_t, std::int32_t>>             dimensionChange;
    std::optional<std::int32_t>                                      stagedDimension;
    std::optional<SerializedPacketData>                              terrainPacket;
    std::optional<SerializedPacketData>                              entityPacket;
    std::int32_t                                                     entityDimension{};
    LocalPlayerRemapData                                             remapSpec;
    std::optional<ActorPoseSample>                                   pinnedPose;
    std::optional<RecordingCameraSample>                             cachedCamera;
};
void           setRecordingInputs(Context&, RecordingInputs);
RecordingState recordingState(Context&);
// Fail the next eligible call to the named recording primitive.
void failNextRecordingCall(
    Context&,
    std::string primitive,
    ErrorCode   code   = ErrorCode::Failed,
    std::string reason = "injected failure"
);

void emitClientTick(Context&, const TickSample&);
void emitClientUpdate(Context&, const ClientUpdateSample&);
void emitDimensionTransitionPending(Context&, std::int32_t);
void emitLocalViewFrame(Context&, float);
void emitMemorySound(Context&, const MemorySoundEvent&);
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
