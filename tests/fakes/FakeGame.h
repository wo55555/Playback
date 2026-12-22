#pragma once

#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/ui/HostTypes.h"
#include "playback/game/System.h"
#include "playback/game/caps/ActorAccessCap.h"
#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/PersistentWorldCap.h"
#include "playback/game/caps/RenderAudioCap.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/game/caps/TerrainAccessCap.h"
#include "playback/game/caps/WorldTypes.h"

#include <map>
#include <memory>

namespace playback::game::fake {

struct ScopedFakeContext {
    ScopedFakeContext();
    ScopedFakeContext(ScopedFakeContext const&) = delete;
    ScopedFakeContext& operator=(ScopedFakeContext const&) = delete;
    Context& get() const { return *ctx; }
    Context& operator*() const { return get(); }
    operator Context&() const { return get(); }
    std::unique_ptr<Context, decltype(&destroyContext)> ctx{createContext(), destroyContext};
};

// Fixtures are copied into the context. Stop external producers before resetting it.
struct Column {
    ColumnState state{true, false, std::nullopt};
    SerializedColumn data;
};
struct RecordingInputs {
    std::int32_t protocolVersion{};
    int localViewSampleRate{60};
    std::optional<RenderedCamera> camera;
    std::string itemRegistry;
    std::optional<std::string> dimensionDefinitions;
    std::map<std::int32_t, DimensionProfile> profiles;
    WorldSample world;
    std::map<ColumnKey, Column> columns;
    std::optional<ActorState> localActor;
    std::vector<ActorState> actors;
    std::map<std::uint64_t, std::vector<Packet>> inventoryByRuntimeId;
    PersistentUpdates persistentUpdates;
    std::map<std::pair<std::uint16_t, std::string>, PersistentUpdates> updatesByPacket;
    std::optional<PlayerPose> playerPose;
    std::vector<ResourcePackEntry> packs;
    core::protocol::NativeLocalPlayerRemapFn nativeRemap;
};
core::protocol::NativeLocalPlayerRemapFn nativeRemap(Context&);
struct RecordingState {
    PacketCaptureMode mode{PacketCaptureMode::Off};
    bool packetCaptureEnabled{}, paused{}, replayIsolation{};
};
struct SentPacket {
    std::uint32_t packetId{};
    std::string payload;
    WorldGuard guard{};
};
struct ReplayState {
    std::int32_t replayDefaultGameType{};
    SimulationMode simulation;
    std::optional<LaunchWorldRequest> launchRequest;
    std::optional<DimensionChangeRequest> dimensionRequest;
    std::vector<std::string> deletedLevels;
    std::vector<DimensionProfile> installed, registered;
    std::map<std::uint64_t, ColumnLease> leases;
    Presentation view;
    ClearCameraMode lastClearCameraMode{ClearCameraMode::ParkAtPose};
    std::vector<ClearCameraMode> clearCameraModeHistory;
    std::optional<CameraPose> observer, serverObserver;
    AudioListenerData listener;
    std::map<std::uint64_t, std::vector<std::uint8_t>> memorySoundCache;
};
struct Actions {
    std::vector<SentPacket> packets, outgoing;
    std::vector<std::string> levelChunks, subChunks;
    std::vector<std::pair<ColumnKey, std::int8_t>> loaded;
    std::vector<ColumnKey> dirty;
    std::vector<core::format::PersistentBlockUpdateEntry> blocks;
    std::vector<core::format::PersistentItemUpdateEntry> items;
    std::vector<core::format::EntityMoveSample> moves;
    std::vector<std::uint64_t> interpolationResets;
    std::vector<MemorySoundPlayRequest> sounds;
    std::vector<FrameCaptureRequest> captures;
    std::vector<RenderSample> renders;
    std::vector<std::pair<Vec3, Vec3>> picks;
    std::vector<TickSample> ticks;
    std::vector<ClientUpdateSample> updates;
};
struct RenderInputs {
    bool autoComplete{true}; // complete offline samples and their associated captures together
    bool clockApplied{true}, sceneSubmitted{true}, uiStable{true}, renderSizeChanged{};
    std::optional<ChunkSettleSample> chunks{ChunkSettleSample{}};
    std::vector<std::byte> rgba;
    Error renderError, captureError;
};
// HostUi has no context argument and always uses activeContext().
struct HostState {
    core::ui::PlatformTraits traits;
    core::ui::UiFontPaths fonts;
    std::optional<std::filesystem::path> pickResult;
    std::optional<core::ui::FilePickRequest> lastPick;
    std::optional<std::filesystem::path> revealed;
    bool allowClose{}, closeRequested{};
};
void setHostState(HostState);
HostState hostState();

void reset(Context&);
void setGameVersion(Context&, std::string);
void setPlatformName(Context&, std::string);
void setStoragePaths(Context&, StoragePaths);
void setSteadyNowNs(Context&, std::int64_t);
void setWallNowMs(Context&, std::int64_t);
void setTouchPrimary(Context&, bool);
void setLocale(Context&, std::string);
void setCapabilities(Context&, CapabilitySnapshot);
void setAllCapabilitiesAvailable(Context&, bool, std::string reason = {});
void setMaxPendingTasks(Context&, std::size_t);
void setMaxPendingCaptures(Context&, std::size_t);
void setFrameCaptureAvailable(Context&, bool available, bool forExport = false);
void setSessionState(Context&, SessionState);
WorldGuard advanceWorldGuard(Context&, std::int32_t dimensionId);
void setSurfaceMetrics(Context&, SurfaceMetrics);
void setRenderInputs(Context&, RenderInputs);
void setLiveCameraPose(Context&, CameraPose);
void setClientCameraCapture(Context&, CameraPose);
void setLiveActors(Context&, std::vector<ActorState>);
void setNextBlockPickResult(Context&, BlockPickResult);
void setMountFailures(Context&, std::vector<Error>);
void setPersistentCodecReady(Context&, bool);
void setLaunchWorldStatus(Context&, LaunchStatus);
void setDimensionChangeStatus(Context&, DimensionStatus);
void setRecordingInputs(Context&, RecordingInputs);
RecordingInputs recordingInputs(Context&);
RecordingState recordingState(Context&);
ReplayState replayState(Context&);
Actions actions(Context&);
void failNextCall(Context&, std::string primitive, ErrorCode = ErrorCode::Failed, std::string reason = "injected failure");
void failNextReplayCall(Context&, std::string primitive, ErrorCode = ErrorCode::Failed, std::string reason = "injected failure");
void failNextRecordingCall(Context&, std::string primitive, ErrorCode = ErrorCode::Failed, std::string reason = "injected failure");

void emitClientTick(Context&, TickSample);
void emitClientUpdate(Context&, ClientUpdateSample);
void emitDimensionTransitionPending(Context&, std::int32_t);
void emitLocalViewFrame(Context&, float);
void emitMemorySound(Context&, MemorySoundEvent);
void emitPacket(Context&, PacketView);
void pushSubChunkRequest(Context&, std::string payload);
void emitSessionChanged(Context&, SessionState);
void emitCapabilitiesChanged(Context&, CapabilitySnapshot);
bool runNextTask(Context&);
bool completeNextFrameCapture(Context&, bool succeed = true);
bool completeNextRender(Context&, bool succeed = true);
void emitAudioChunk(Context&, AudioChunk);
bool completeNextAudioReceipt(Context&, TaskOutcome = TaskOutcome::Executed);

std::vector<SentPacket> traceSentPackets(Context&);
std::vector<core::format::PersistentBlockUpdateEntry> tracePersistentBlocks(Context&);
std::vector<core::format::PersistentItemUpdateEntry> tracePersistentItems(Context&);
std::vector<core::format::EntityMoveSample> traceEntityMoves(Context&);
std::vector<MemorySoundPlayRequest> traceMemorySounds(Context&);
std::vector<std::string> traceSnapshot(Context&);
void clearTrace(Context&);
std::size_t inFlightCallbackCount(Context&);
std::size_t sentPacketCount(Context&);
std::size_t injectedSubChunkCount(Context&);
InputAuthorityState lastInputAuthority(Context&);
std::optional<CameraPose> activeCameraOverride(Context&);
std::optional<EnvironmentState> activeWorldEnvironment(Context&);
std::optional<double> exportClockOverride(Context&);
bool exportEcoMode(Context&);
std::optional<float> activeMasterGain(Context&);
bool forceHideHud(Context&);
std::vector<std::string> logMessages(Context&);

} // namespace playback::game::fake
