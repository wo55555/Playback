#include "playback/audio/ExportAudioCapture.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/model/PacketIds.h"
#include "playback/core/recording/RecordingTypes.h"
#include "playback/core/recording/WorldCapture.h"
#include "playback/core/replay/WorldDriver.h"
#include "playback/game/PlatformHost.h"
#include "playback/game/caps/ActorAccessCap.h"
#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/PersistentWorldCap.h"
#include "playback/game/caps/RenderAudioCap.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/game/caps/TerrainAccessCap.h"

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace playback::game {
namespace {

// Only the adapter drives external inputs, advances queues and observes side effects.
struct FakeBackend {
    fake::ScopedFakeContext owner;
    Context& ctx = owner.get();

    FakeBackend() { enableAll(true); }
    void enableAll(bool enabled) { fake::setAllCapabilitiesAvailable(ctx, enabled); }
    void report(CapabilityReport value) { fake::setCapabilities(ctx, std::move(value)); }
    WorldGuard advance(int dimension = 1) { return fake::advanceWorldGuard(ctx, dimension); }
    void session(SessionState state) { fake::setSessionState(ctx, std::move(state)); }
    void blockEntity(int x, int y, int z, bool present) { fake::setBlockEntityPresence(ctx, x, y, z, present); }
    void definitions(std::string bytes) {
        fake::RecordingInputs inputs;
        inputs.dimensionDefinitions = std::move(bytes);
        fake::setRecordingInputs(ctx, std::move(inputs));
    }
    void receive(PacketView packet) { fake::emitPacket(ctx, packet); }
    PacketCaptureMode captureMode() { return fake::recordingState(ctx).mode; }
    void actors(std::vector<ActorState> states) { fake::setLiveActors(ctx, std::move(states)); }
    void terrain(ColumnKey key, SerializedColumn data) {
        fake::RecordingInputs inputs;
        inputs.columns[key].data = std::move(data);
        inputs.columns[{key.first + 1, key.second}].state.loaded = false;
        inputs.columns[{key.first + 2, key.second}].state.loaded = true;
        fake::setPersistentCodecReady(ctx, true);
        fake::setRecordingInputs(ctx, std::move(inputs));
    }
    void persistent(Packet packet, PersistentUpdates updates) {
        fake::RecordingInputs inputs;
        inputs.updatesByPacket[{packet.packetId, packet.payload}] = std::move(updates);
        fake::setRecordingInputs(ctx, std::move(inputs));
    }
    auto actions() { return fake::actions(ctx); }
    auto replay() { return fake::replayState(ctx); }
    bool runTask() { return fake::runNextTask(ctx); }
    void surface(SurfaceMetrics metrics) { fake::setSurfaceMetrics(ctx, metrics); }
    void frameHook(bool enabled) {
        fake::setFrameCaptureAvailable(ctx, enabled, false);
        fake::setFrameCaptureAvailable(ctx, enabled, true);
    }
    bool finishFrame() { return fake::completeNextFrameCapture(ctx); }
    void audioChunk(AudioChunk chunk) { fake::emitAudioChunk(ctx, std::move(chunk)); }
};

struct Calls {
    int systemCalls{}, clientSessionCalls{}, worldSessionCalls{}, clientPacketCalls{}, worldPacketCalls{};
    int actorCalls{}, terrainCalls{}, persistentWorldCalls{}, cameraCalls{}, renderCalls{}, audioCalls{};
};

// Count invocations inside the overrides, including calls that return errors.
template <class Cap>
class CountingCap : public Cap {
public:
    CountingCap(Cap& target, int& count) : target_(target), count_(count) {}

protected:
    Cap& record() const noexcept {
        ++count_;
        return target_;
    }

private:
    Cap& target_;
    int& count_;
};

struct SystemSpy final : CountingCap<ISystemCap> {
    using CountingCap::CountingCap;
    Result<StoragePaths> storagePaths() override { return record().storagePaths(); }
    std::int64_t steadyNowNs() override { return record().steadyNowNs(); }
    std::int64_t wallNowMs() override { return record().wallNowMs(); }
    void log(LogLevel level, std::string_view message) override { record().log(level, message); }
    std::string gameVersion() override { return record().gameVersion(); }
    std::int32_t protocolVersion() override { return record().protocolVersion(); }
    std::string platformName() override { return record().platformName(); }
    std::string activeLocale() override { return record().activeLocale(); }
    bool isTouchPrimary() override { return record().isTouchPrimary(); }
    Result<std::optional<std::string>> readPreference(PreferenceFile file) override {
        return record().readPreference(file);
    }
    Status writePreference(PreferenceFile file, std::string_view text) override {
        return record().writePreference(file, text);
    }
    Result<std::vector<ResourcePackEntry>> activeResourcePacks() override { return record().activeResourcePacks(); }
    Result<ResourcePackMountReport> mountResourcePacks(std::span<ResourcePackEntry const> packs) override {
        return record().mountResourcePacks(packs);
    }
    Status unmountResourcePacks() override { return record().unmountResourcePacks(); }
};

struct ClientSessionSpy final : CountingCap<IClientSessionCap> {
    using CountingCap::CountingCap;
    Status setSimulationMode(SimulationMode const& mode) override { return record().setSimulationMode(mode); }
    Result<Ticket> postToGameThread(WorldGuard guard, std::function<void()> task,
                                    std::function<void(TaskOutcome)> done) override {
        return record().postToGameThread(guard, std::move(task), std::move(done));
    }
    CapabilityBits capabilityBits() noexcept override { return record().capabilityBits(); }
    CapabilitySnapshot capabilities() override { return record().capabilities(); }
    SessionState sessionState() override { return record().sessionState(); }
    bool popTopScreenIfExpected(std::span<std::string_view const> names) override {
        return record().popTopScreenIfExpected(names);
    }
};

struct WorldSessionSpy final : CountingCap<IWorldSessionCap> {
    using CountingCap::CountingCap;
    Result<bool> isWorldReady(WorldGuard guard) override { return record().isWorldReady(guard); }
    Result<DimensionProfile> readDimensionProfile(WorldGuard guard) override {
        return record().readDimensionProfile(guard);
    }
    Result<std::optional<std::string>> readDimensionDefinitions(WorldGuard guard) override {
        return record().readDimensionDefinitions(guard);
    }
    Status installDimensionDefinition(WorldGuard guard, DimensionProfile const& profile) override {
        return record().installDimensionDefinition(guard, profile);
    }
    Status registerDimension(WorldGuard guard, DimensionProfile const& profile) override {
        return record().registerDimension(guard, profile);
    }
    Status prepareReplayLaunchConfig(LaunchConfigPayloads const& payloads) override {
        return record().prepareReplayLaunchConfig(payloads);
    }
    Status clearReplayLaunchConfig() override { return record().clearReplayLaunchConfig(); }
    Status launchReplayWorld(LaunchWorldRequest const& request) override { return record().launchReplayWorld(request); }
    Status cancelPendingReplayLaunch(std::string_view levelId) override {
        return record().cancelPendingReplayLaunch(levelId);
    }
    Result<LaunchStatus> launchStatus() override { return record().launchStatus(); }
    Status leaveReplayWorld(WorldGuard guard) override { return record().leaveReplayWorld(guard); }
    Status changeDimension(WorldGuard guard, DimensionChangeRequest const& request) override {
        return record().changeDimension(guard, request);
    }
    Result<DimensionStatus> dimensionStatus() override { return record().dimensionStatus(); }
    Status deleteReplayWorld(std::string_view id) override { return record().deleteReplayWorld(id); }
    Status retryDimensionChangeAck(WorldGuard guard) override { return record().retryDimensionChangeAck(guard); }
};

struct ClientPacketSpy final : CountingCap<IClientPacketCap> {
    using CountingCap::CountingCap;
    Status installEvents(Events events) override { return record().installEvents(std::move(events)); }
    Status uninstallEvents() override { return record().uninstallEvents(); }
    Status setPacketCaptureMode(PacketCaptureMode mode) override { return record().setPacketCaptureMode(mode); }
    LocalPlayerRemapResult remapLocalPlayerPacket(std::uint16_t id, std::string_view payload,
        LocalPlayerRemapSpec const& spec, std::optional<std::uint32_t> mode) override {
        return record().remapLocalPlayerPacket(id, payload, spec, mode);
    }
};

struct WorldPacketSpy final : CountingCap<IWorldPacketCap> {
    using CountingCap::CountingCap;
    void setReplayDefaultGameType(std::int32_t type) noexcept override { record().setReplayDefaultGameType(type); }
    Status applyPacket(WorldGuard guard, std::uint16_t id, std::string_view payload) override {
        return record().applyPacket(guard, id, payload);
    }
};

struct ActorSpy final : CountingCap<IActorAccessCap> {
    using CountingCap::CountingCap;
    std::vector<std::pair<WorldGuard, bool>> finishedTicks;
    std::function<void(world::ActorCaptureOptions const&, world::ActorCaptureBatch&)> supplySelection;
    void setEntityPoseSampler(core::replay::EntityPoseSampler sampler) noexcept override {
        record().setEntityPoseSampler(std::move(sampler));
    }
    Result<world::ActorCaptureBatch> captureActorStates(WorldGuard guard, world::ActorCaptureOptions const& opts) override {
        auto result = record().captureActorStates(guard, opts);
        if (supplySelection && isOk(result)) supplySelection(opts, std::get<0>(result));
        return result;
    }
    Result<std::optional<ActorState>> readLocalActor(WorldGuard guard, ActorDetail detail) override {
        return record().readLocalActor(guard, detail);
    }
    Result<std::vector<ActorKey>> enumerateActors(WorldGuard guard) override { return record().enumerateActors(guard); }
    Result<std::optional<ActorState>> readActorState(WorldGuard guard, ActorKey key, ActorDetail detail) override {
        return record().readActorState(guard, key, detail);
    }
    Result<std::vector<Packet>> readInventoryAndHud(WorldGuard guard, ActorKey key) override {
        return record().readInventoryAndHud(guard, key);
    }
    Result<std::vector<Packet>> readLocalInventoryAndHud(WorldGuard guard, ActorKey key) override {
        return readInventoryAndHud(guard, key);
    }
    Result<std::string> serializeItemRegistry(WorldGuard guard) override { return record().serializeItemRegistry(guard); }
    Status applyEntityMoveSample(WorldGuard guard, core::format::EntityMoveSample const& sample) override {
        return record().applyEntityMoveSample(guard, sample);
    }
    Status resetEntityInterpolation(WorldGuard guard, std::uint64_t id) override {
        return record().resetEntityInterpolation(guard, id);
    }
    Status finishReplayActorTick(WorldGuard guard, bool bulkCatchUp) override {
        finishedTicks.emplace_back(guard, bulkCatchUp);
        return record().finishReplayActorTick(guard, bulkCatchUp);
    }
    Status holdItemUseBetweenTicks(WorldGuard guard) override { return record().holdItemUseBetweenTicks(guard); }
};

struct TerrainSpy final : CountingCap<ITerrainAccessCap> {
    using CountingCap::CountingCap;
    std::optional<bool> hasBlockEntity(WorldGuard guard, int x, int y, int z) override {
        return record().hasBlockEntity(guard, x, y, z);
    }
    std::optional<bool> hasPendingChunkLoads(WorldGuard) override { return std::nullopt; }
    std::optional<uint64_t> terrainRenderProgress() const noexcept override { return std::nullopt; }
    Result<WorldSample> sampleWorld(WorldGuard guard) override { return record().sampleWorld(guard); }
    Result<BlockPickResult> pickBlock(WorldGuard guard, Vec3 start, Vec3 end) override {
        return record().pickBlock(guard, start, end);
    }
    Result<std::vector<ColumnKey>> enumerateLoadedColumns(WorldGuard guard, ColumnKey center, std::int32_t radius) override {
        return record().enumerateLoadedColumns(guard, center, radius);
    }
    Result<ColumnState> readColumnState(WorldGuard guard, ColumnKey key) override {
        return record().readColumnState(guard, key);
    }
    Result<bool> isColumnReadyForInjection(WorldGuard guard, ColumnKey key) override {
        return record().isColumnReadyForInjection(guard, key);
    }
    SubChunkPresence readSubChunkPresence(WorldGuard guard, ColumnKey key, std::int8_t y) override {
        return record().readSubChunkPresence(guard, key, y);
    }
    Result<SerializedColumn> serializeColumn(WorldGuard guard, ColumnKey key, bool persistent) override {
        return record().serializeColumn(guard, key, persistent);
    }
    Status applyLevelChunk(WorldGuard guard, std::string_view payload) override {
        return record().applyLevelChunk(guard, payload);
    }
    Status applySubChunk(WorldGuard guard, std::string_view payload) override {
        return record().applySubChunk(guard, payload);
    }
    Status notifySubChunkLoaded(WorldGuard guard, ColumnKey key, std::int8_t y) override {
        return record().notifySubChunkLoaded(guard, key, y);
    }
    Status markChunkDirty(WorldGuard guard, ColumnKey key) override { return record().markChunkDirty(guard, key); }
    Result<ColumnLease> retainColumn(WorldGuard guard, ColumnKey key) override { return record().retainColumn(guard, key); }
    Status releaseColumn(ColumnLease const& lease) override { return record().releaseColumn(lease); }
};

struct PersistentWorldSpy final : CountingCap<IPersistentWorldCap> {
    using CountingCap::CountingCap;
    Result<PersistentUpdates> readPersistentUpdates(WorldGuard guard, std::uint16_t id, std::string_view payload) override {
        return record().readPersistentUpdates(guard, id, payload);
    }
    Result<PersistentBlockApplyOutcome> applyPersistentBlockUpdates(WorldGuard guard,
        std::span<core::format::PersistentBlockUpdateEntry const> updates) override {
        return record().applyPersistentBlockUpdates(guard, updates);
    }
    Status applyPersistentItemUpdate(WorldGuard guard, core::format::PersistentItemUpdateEntry const& item) override {
        return record().applyPersistentItemUpdate(guard, item);
    }
};

struct CameraSpy final : CountingCap<ICameraPresentationCap> {
    using CountingCap::CountingCap;
    Status applyPresentation(WorldGuard guard, Presentation const& value) override {
        return record().applyPresentation(guard, value);
    }
    Result<PlayerPose> readPlayerPose(WorldGuard guard) override { return record().readPlayerPose(guard); }
    Result<RenderedCamera> readRenderedCamera(WorldGuard guard) override { return record().readRenderedCamera(guard); }
    Result<float> readRenderedFov(WorldGuard guard, std::uint64_t index) override {
        return record().readRenderedFov(guard, index);
    }
    Status setObserverFeet(WorldGuard guard, core::model::Vec3 feet, float yaw, float pitch) override {
        return record().setObserverFeet(guard, feet, yaw, pitch);
    }
    Result<Ticket> setServerObserverFeet(WorldGuard guard, core::model::Vec3 feet, float yaw, float pitch,
                                         std::function<void(Status)> done) override {
        return record().setServerObserverFeet(guard, feet, yaw, pitch, std::move(done));
    }
    Status resetMovementCorrection(WorldGuard guard) override { return record().resetMovementCorrection(guard); }
    Status setInputAuthority(InputAuthorityState const& state) override { return record().setInputAuthority(state); }
    Status clearParticles(WorldGuard guard) override { return record().clearParticles(guard); }
};

struct RenderSpy final : CountingCap<IRenderCap> {
    using CountingCap::CountingCap;
    Result<SurfaceMetrics> surfaceMetrics() override { return record().surfaceMetrics(); }
    Result<Ticket> requestFrameCapture(WorldGuard guard, FrameCaptureRequest const& request,
                                        std::function<void(FrameCaptureReceipt)> done) override {
        return record().requestFrameCapture(guard, request, std::move(done));
    }
    Status beginOfflineRender(WorldGuard guard, OfflineRenderSettings const& settings) override {
        return record().beginOfflineRender(guard, settings);
    }
    Result<Ticket> renderSample(WorldGuard guard, RenderSample const& sample,
                                std::function<void(RenderReceipt)> done) override {
        return record().renderSample(guard, sample, std::move(done));
    }
    Status endOfflineRender() override { return record().endOfflineRender(); }
    Status releaseRenderResources() override { return record().releaseRenderResources(); }
};

struct AudioSpy final : CountingCap<IAudioCap> {
    using CountingCap::CountingCap;
    Status setListener(AudioListenerData const& listener) override { return record().setListener(listener); }
    Status playMemorySound(MemorySoundPlayRequest const& request) override { return record().playMemorySound(request); }
    Result<Ticket> startCapture(std::function<void(AudioChunk)> chunk, std::function<void(AudioReceipt)> done) override {
        return record().startCapture(std::move(chunk), std::move(done));
    }
    Status stopCapture() override { return record().stopCapture(); }
    Status setMasterGain(std::optional<float> gain) override { return record().setMasterGain(gain); }
    Status drainReceipts() override { return record().drainReceipts(); }
    Status releaseAudioResources() override { return record().releaseAudioResources(); }
};

class RecordingSpyPlatformHost final : public IPlatformHost {
public:
    explicit RecordingSpyPlatformHost(IPlatformHost& target) : target_(target) {}
    RecordingSpyPlatformHost(RecordingSpyPlatformHost const&) = delete;
    RecordingSpyPlatformHost& operator=(RecordingSpyPlatformHost const&) = delete;

    Calls calls;
    Context& context() noexcept override { return target_.context(); }
    Context const& context() const noexcept override { return std::as_const(target_).context(); }
    ISystemCap& system() noexcept override { return system_; }
    IClientSessionCap& clientSession() noexcept override { return clientSession_; }
    IWorldSessionCap& worldSession() noexcept override { return worldSession_; }
    IClientPacketCap& clientPackets() noexcept override { return clientPackets_; }
    IWorldPacketCap& worldPackets() noexcept override { return worldPackets_; }
    ActorSpy&               actors() noexcept override { return actors_; }
    ITerrainAccessCap& terrain() noexcept override { return terrain_; }
    IPersistentWorldCap& persistentWorld() noexcept override { return persistentWorld_; }
    ICameraPresentationCap& camera() noexcept override { return camera_; }
    IRenderCap& render() noexcept override { return render_; }
    IAudioCap& audio() noexcept override { return audio_; }

private:
    IPlatformHost& target_;
    SystemSpy system_{target_.system(), calls.systemCalls};
    ClientSessionSpy clientSession_{target_.clientSession(), calls.clientSessionCalls};
    WorldSessionSpy worldSession_{target_.worldSession(), calls.worldSessionCalls};
    ClientPacketSpy clientPackets_{target_.clientPackets(), calls.clientPacketCalls};
    WorldPacketSpy worldPackets_{target_.worldPackets(), calls.worldPacketCalls};
    ActorSpy actors_{target_.actors(), calls.actorCalls};
    TerrainSpy terrain_{target_.terrain(), calls.terrainCalls};
    PersistentWorldSpy persistentWorld_{target_.persistentWorld(), calls.persistentWorldCalls};
    CameraSpy camera_{target_.camera(), calls.cameraCalls};
    RenderSpy render_{target_.render(), calls.renderCalls};
    AudioSpy audio_{target_.audio(), calls.audioCalls};
};

template <class Contract>
void runBothBackends(Calls expected, Contract contract) {
    {
        SCOPED_TRACE("FakePlatformHost");
        FakeBackend backend;
        contract(backend.owner.host(), backend);
    }
    SCOPED_TRACE("RecordingSpyPlatformHost");
    FakeBackend backend;
    RecordingSpyPlatformHost spy(backend.owner.host());
    contract(spy, backend);
    EXPECT_EQ(spy.calls.systemCalls, expected.systemCalls);
    EXPECT_EQ(spy.calls.clientSessionCalls, expected.clientSessionCalls);
    EXPECT_EQ(spy.calls.worldSessionCalls, expected.worldSessionCalls);
    EXPECT_EQ(spy.calls.clientPacketCalls, expected.clientPacketCalls);
    EXPECT_EQ(spy.calls.worldPacketCalls, expected.worldPacketCalls);
    EXPECT_EQ(spy.calls.actorCalls, expected.actorCalls);
    EXPECT_EQ(spy.calls.terrainCalls, expected.terrainCalls);
    EXPECT_EQ(spy.calls.persistentWorldCalls, expected.persistentWorldCalls);
    EXPECT_EQ(spy.calls.cameraCalls, expected.cameraCalls);
    EXPECT_EQ(spy.calls.renderCalls, expected.renderCalls);
    EXPECT_EQ(spy.calls.audioCalls, expected.audioCalls);
}

template <class T>
void expectError(Result<T> const& result, ErrorCode code = ErrorCode::StaleSession) {
    ASSERT_NE(errorOf(result), nullptr);
    EXPECT_EQ(errorOf(result)->code, code);
}

TEST(CapabilitiesContractTest, BlockEntityPresenceDistinguishesUnknownFromAbsence) {
    runBothBackends({.terrainCalls = 5}, [](IPlatformHost& host, FakeBackend& backend) {
        auto& terrain = host.terrain();
        auto const guard = backend.advance();
        backend.blockEntity(-3, 64, 7, true);
        backend.blockEntity(-3, 65, 7, false);
        EXPECT_EQ(terrain.hasBlockEntity(guard, -3, 64, 7), std::optional<bool>{true});
        EXPECT_EQ(terrain.hasBlockEntity(guard, -3, 65, 7), std::optional<bool>{false});
        EXPECT_FALSE(terrain.hasBlockEntity(guard, -3, 64, 8).has_value());
        auto const next = backend.advance();
        EXPECT_FALSE(terrain.hasBlockEntity(next, -3, 64, 7).has_value());
        backend.blockEntity(-3, 64, 7, true);
        EXPECT_FALSE(terrain.hasBlockEntity(guard, -3, 64, 7).has_value());
    });
}

TEST(CapabilitiesContractTest, OnlyExpectedTopScreenIsPopped) {
    runBothBackends({.clientSessionCalls = 6}, [](IPlatformHost& host, FakeBackend& backend) {
        auto& client = host.clientSession();
        SessionState session;
        session.guard = backend.advance();
        session.screenOpen = true;
        session.screenName = "pause_screen";
        backend.session(session);
        constexpr std::string_view names[]{"inventory_screen", "pause_screen"};
        EXPECT_FALSE(client.popTopScreenIfExpected({}));
        EXPECT_FALSE(client.popTopScreenIfExpected(std::span{names}.first(1)));
        EXPECT_EQ(client.sessionState().screenName, "pause_screen");
        EXPECT_TRUE(client.popTopScreenIfExpected(names));
        EXPECT_FALSE(client.sessionState().screenOpen);
        EXPECT_FALSE(client.popTopScreenIfExpected(names));
    });
}

void checkSession(IPlatformHost& host, FakeBackend& backend) {
    auto& client = host.clientSession();
    auto& world = host.worldSession();
    auto const before = client.sessionState();
    EXPECT_FALSE(before.inWorld);
    auto const guard = backend.advance();
    EXPECT_NE(guard, before.guard);
    SessionState session;
    session.guard = guard;
    session.inWorld = true;
    backend.session(session);
    EXPECT_FALSE(std::get<bool>(world.isWorldReady(guard)));
    session.worldReady = true;
    backend.session(session);
    EXPECT_TRUE(client.sessionState().inWorld);
    EXPECT_TRUE(std::get<bool>(world.isWorldReady(guard)));
    backend.definitions("definitions");
    DimensionProfile profile;
    profile.dimensionId = guard.dimensionId;
    profile.name = "custom";
    ASSERT_TRUE(isOk(world.installDimensionDefinition(guard, profile)));
    ASSERT_TRUE(isOk(world.registerDimension(guard, profile)));
    auto const actual = std::get<DimensionProfile>(world.readDimensionProfile(guard));
    EXPECT_EQ(actual.dimensionId, guard.dimensionId);
    EXPECT_EQ(actual.name, profile.name);
    EXPECT_EQ(std::get<0>(world.readDimensionDefinitions(guard)), std::optional<std::string>{"definitions"});
    ASSERT_TRUE(isOk(world.leaveReplayWorld(guard)));
    auto const left = client.sessionState();
    EXPECT_TRUE(left.leaveDone);
    EXPECT_FALSE(left.inWorld);
    EXPECT_FALSE(left.worldReady);
    EXPECT_NE(left.guard, guard);
    expectError(world.isWorldReady(guard));
    expectError(world.readDimensionProfile(guard));
    expectError(world.readDimensionDefinitions(guard));
    expectError(world.installDimensionDefinition(guard, profile));
}

TEST(CapabilitiesContractTest, SessionTransitionsAndDimensionDefinitionsFollowGuard) {
    runBothBackends({.clientSessionCalls = 3, .worldSessionCalls = 11}, checkSession);
}

void checkPackets(IPlatformHost& host, FakeBackend& backend) {
    std::vector<std::string> seen;
    auto& client = host.clientPackets();
    auto const guard = backend.advance();
    Events events;
    events.packet = [&](PacketView const& packet) {
        EXPECT_EQ(packet.guard, guard);
        seen.emplace_back(packet.payload);
    };
    ASSERT_TRUE(isOk(client.installEvents(events)));
    expectError(client.installEvents(events), ErrorCode::Busy);
    using Mode = PacketCaptureMode;
    for (auto mode : {Mode::Off, Mode::Passive, Mode::Recording, Mode::Paused, Mode::ReplayRequests}) {
        ASSERT_TRUE(isOk(client.setPacketCaptureMode(mode)));
        EXPECT_EQ(backend.captureMode(), mode);
        seen.clear();
        backend.receive({.guard = guard, .packetId = 7, .payload = "data"});
        if (mode == Mode::Off || mode == Mode::ReplayRequests) EXPECT_TRUE(seen.empty());
        else EXPECT_EQ(seen, std::vector<std::string>{"data"});
    }
    backend.receive({.guard = guard, .packetId = core::protocol::PacketIds::SubChunkRequestPacket,
                     .direction = PacketDirection::Outbound, .payload = "request"});
    EXPECT_EQ(seen, std::vector<std::string>{"request"});
    ASSERT_TRUE(isOk(client.uninstallEvents()));
    EXPECT_EQ(backend.captureMode(), Mode::Off);
    ASSERT_TRUE(isOk(client.setPacketCaptureMode(Mode::Recording)));
    backend.receive({.guard = guard, .packetId = 7, .payload = "late"});
    EXPECT_EQ(seen.size(), 1u);
    std::string const bytes("a\0b", 3);
    ASSERT_TRUE(isOk(host.worldPackets().applyPacket(guard, 7, bytes)));
    backend.advance();
    expectError(host.worldPackets().applyPacket(guard, 7, bytes));
    auto const packets = backend.actions().packets;
    ASSERT_EQ(packets.size(), 1u);
    EXPECT_EQ(packets.front().guard, guard);
    EXPECT_EQ(packets.front().packetId, 7u);
    EXPECT_EQ(packets.front().payload, bytes);
}

TEST(CapabilitiesContractTest, PacketCaptureModesAndDispatch) {
    runBothBackends({.clientPacketCalls = 9, .worldPacketCalls = 2}, checkPackets);
}

void checkRemap(IPlatformHost& host, FakeBackend&) {
    LocalPlayerRemapSpec spec;
    spec.targetUuid.fill(2);
    std::string const payload = std::string(16, '\1') + "tail";
    auto remap = [&] {
        return host.clientPackets().remapLocalPlayerPacket(core::protocol::PacketIds::PlayerSkin, payload, spec);
    };
    EXPECT_EQ(remap().status, LocalPlayerRemapStatus::SourceUnresolved);
    spec.sourceUuid = UuidBytes{};
    EXPECT_EQ(remap().status, LocalPlayerRemapStatus::NotMatched);
    spec.sourceUuid->fill(1);
    auto const result = remap();
    EXPECT_EQ(result.status, LocalPlayerRemapStatus::Remapped);
    EXPECT_EQ(result.payload, std::string(16, '\2') + "tail");
}

TEST(CapabilitiesContractTest, LocalPlayerRemapRequiresMatchingSourceIdentity) {
    runBothBackends({.clientPacketCalls = 3}, checkRemap);
}

auto actorFields(ActorState const& a) {
    return std::tie(a.uniqueId, a.runtimeId, a.dimensionId, a.typeId, a.displayName,
                    a.position.x, a.position.y, a.position.z, a.yaw, a.pitch, a.headYaw,
                    a.isPlayer, a.onGround, a.bodyYaw, a.alive, a.spawnPacket);
}

void checkActors(IPlatformHost& host, FakeBackend& backend) {
    auto const guard = backend.advance();
    std::vector<ActorState> actors;
    std::map<std::int64_t, ActorState> expected;
    for (int i = 1; i <= 256; ++i) {
        ActorState actor;
        actor.uniqueId = i;
        actor.runtimeId = static_cast<std::uint64_t>(257 - i);
        actor.dimensionId = guard.dimensionId;
        actor.typeId = "actor";
        actor.displayName = std::to_string(i);
        actor.position = {float(i), 64, -float(i)};
        actor.yaw = float(i);
        actor.pitch = -10;
        actor.headYaw = 15;
        actor.bodyYaw = 20;
        actor.isPlayer = i % 2 == 0;
        actor.onGround = i % 3 == 0;
        actor.spawnPacket = Packet{4, actor.displayName};
        actors.push_back(actor);
        expected.emplace(i, actor);
    }
    // Rejected pairs must leave their unused half available to the next valid pair.
    actors.push_back({1, 500, guard.dimensionId});
    actors.push_back({600, 1, guard.dimensionId});
    actors.push_back({600, 500, guard.dimensionId});
    expected.emplace(600, actors.back());
    backend.actors(std::move(actors));
    auto const result = host.actors().captureActorStates(guard, {});
    ASSERT_TRUE(isOk(result));
    auto const& batch = std::get<0>(result).actors;
    ASSERT_EQ(batch.size(), expected.size());
    for (auto const& actor : batch) {
        SCOPED_TRACE(actor.uniqueId);
        auto const it = expected.find(actor.uniqueId);
        ASSERT_NE(it, expected.end());
        EXPECT_EQ(actorFields(actor), actorFields(it->second));
        auto const direct = host.actors().readActorState(guard, {actor.uniqueId, actor.runtimeId}, ActorDetail::WithSpawn);
        ASSERT_TRUE(isOk(direct));
        ASSERT_TRUE(std::get<0>(direct).has_value());
        EXPECT_EQ(actorFields(actor), actorFields(*std::get<0>(direct)));
        expected.erase(it);
    }
    EXPECT_TRUE(expected.empty());
}

TEST(CapabilitiesContractTest, ActorCaptureAndDirectReadParity) {
    runBothBackends({.actorCalls = 1 + 257}, checkActors);
}

void checkTerrain(IPlatformHost& host, FakeBackend& backend) {
    auto& terrain = host.terrain();
    auto const guard = backend.advance();
    ColumnKey const key{-3, 4};
    SerializedColumn const source{{1, "level"}, {{2, "sub"}}, "persistent"};
    backend.terrain(key, source);
    EXPECT_EQ(std::get<0>(terrain.enumerateLoadedColumns(guard, key, 1)), std::vector<ColumnKey>{key});
    EXPECT_TRUE(std::get<0>(terrain.readColumnState(guard, key)).ready());
    auto const lease = std::get<0>(terrain.retainColumn(guard, key));
    EXPECT_EQ(lease.guard, guard);
    EXPECT_EQ(lease.key, key);
    EXPECT_EQ(backend.replay().leases.size(), 1u);
    auto const data = std::get<0>(terrain.serializeColumn(guard, key, true));
    EXPECT_EQ(data.level, source.level);
    ASSERT_EQ(data.subs, source.subs);
    EXPECT_EQ(data.persistentChunk, source.persistentChunk);
    EXPECT_TRUE(std::get<0>(terrain.serializeColumn(guard, key, false)).persistentChunk.empty());
    ASSERT_TRUE(isOk(terrain.applyLevelChunk(guard, data.level.payload)));
    ASSERT_TRUE(isOk(terrain.applySubChunk(guard, data.subs.front().payload)));
    ASSERT_TRUE(isOk(terrain.releaseColumn(lease)));
    EXPECT_TRUE(backend.replay().leases.empty());
    backend.advance();
    expectError(terrain.retainColumn(guard, key));
    expectError(terrain.serializeColumn(guard, key, true));
    expectError(terrain.applyLevelChunk(guard, "late"));
    expectError(terrain.applySubChunk(guard, "late"));
    EXPECT_EQ(backend.actions().levelChunks, std::vector<std::string>{"level"});
    EXPECT_EQ(backend.actions().subChunks, std::vector<std::string>{"sub"});
}

TEST(CapabilitiesContractTest, TerrainLeaseSerializationAndGuardedWrites) {
    runBothBackends({.terrainCalls = 12}, checkTerrain);
}

void checkPersistent(IPlatformHost& host, FakeBackend& backend) {
    auto& persistent = host.persistentWorld();
    auto const guard = backend.advance();
    PersistentUpdates source;
    source.blocks.push_back({1, 2, 3, 0, "block"});
    source.items.push_back({17, 82, core::format::PersistentItemSlotKind::Offhand, true, "item"});
    backend.persistent({7, "update"}, source);
    auto const decoded = std::get<0>(persistent.readPersistentUpdates(guard, 7, "update"));
    EXPECT_EQ(decoded.blocks, source.blocks);
    ASSERT_EQ(decoded.items, source.items);
    auto const blockResult = persistent.applyPersistentBlockUpdates(guard, decoded.blocks);
    ASSERT_TRUE(isOk(blockResult));
    auto const& blockOutcome = std::get<PersistentBlockApplyOutcome>(blockResult);
    EXPECT_EQ(blockOutcome.applied, decoded.blocks.size());
    EXPECT_EQ(blockOutcome.failed, 0u);
    EXPECT_TRUE(blockOutcome.deferred.empty());
    ASSERT_TRUE(isOk(persistent.applyPersistentItemUpdate(guard, decoded.items.front())));
    backend.advance();
    for (auto invalid : {WorldGuard{}, guard}) {
        expectError(persistent.readPersistentUpdates(invalid, 7, "update"));
        expectError(persistent.applyPersistentBlockUpdates(invalid, decoded.blocks));
        expectError(persistent.applyPersistentItemUpdate(invalid, decoded.items.front()));
    }
    EXPECT_EQ(backend.actions().blocks, source.blocks);
    EXPECT_EQ(backend.actions().items, source.items);
}

TEST(CapabilitiesContractTest, PersistentUpdatesRejectInvalidAndExpiredGuards) {
    runBothBackends({.persistentWorldCalls = 9}, checkPersistent);
}

TEST(CapabilitiesContractTest, CameraClearControlsPendingServerObserver) {
    using Mode = ClearCameraMode;
    auto checkCamera = [](Mode mode, IPlatformHost& host, FakeBackend& backend) {
        auto completions = std::make_shared<std::vector<Status>>();
        auto& camera = host.camera();
        auto const guard = backend.advance();
        Presentation active;
        active.camera.mode = CameraMode::Override;
        active.camera.pose = CameraPose{};
        ASSERT_TRUE(isOk(camera.applyPresentation(guard, active)));
        ASSERT_TRUE(isOk(camera.setServerObserverFeet(guard, {1, 2, 3}, 4, 5,
            [completions](Status status) { completions->push_back(std::move(status)); })));
        Presentation clear;
        clear.camera.clearMode = static_cast<Mode>(255);
        expectError(camera.applyPresentation(guard, clear), ErrorCode::InvalidArgument);
        EXPECT_TRUE(completions->empty());
        EXPECT_EQ(backend.replay().view.camera.mode, CameraMode::Override);
        clear.camera.clearMode = mode;
        ASSERT_TRUE(isOk(camera.applyPresentation(guard, clear)));
        EXPECT_EQ(backend.replay().lastClearCameraMode, mode);
        if (mode == Mode::RestoreAndCancel) {
            EXPECT_FALSE(backend.runTask());
            ASSERT_EQ(completions->size(), 1u);
            expectError(completions->front(), ErrorCode::Cancelled);
            EXPECT_FALSE(backend.replay().serverObserver.has_value());
        } else {
            EXPECT_TRUE(completions->empty());
            ASSERT_TRUE(backend.runTask());
            ASSERT_EQ(completions->size(), 1u);
            EXPECT_TRUE(isOk(completions->front()));
            auto const observer = backend.replay().serverObserver;
            ASSERT_TRUE(observer.has_value());
            EXPECT_FLOAT_EQ(observer->position.x, 1.f);
        }
        backend.advance();
        expectError(camera.applyPresentation(guard, clear));
    };
    for (auto mode : {Mode::ParkAtPose, Mode::PreserveLiveUserInput, Mode::RestoreAndCancel}) {
        runBothBackends({.cameraCalls = 5}, std::bind_front(checkCamera, mode));
    }
}

void checkRender(IPlatformHost& host, FakeBackend& backend) {
    auto frames = std::make_shared<std::vector<FrameCaptureReceipt>>();
    auto const guard = backend.advance();
    backend.surface({8, 4, 1.5f});
    auto const metrics = std::get<0>(host.render().surfaceMetrics());
    EXPECT_EQ(metrics.width, 8u);
    EXPECT_EQ(metrics.height, 4u);
    EXPECT_FLOAT_EQ(metrics.dpiScale, 1.5f);
    auto request = [&] {
        return host.render().requestFrameCapture(guard, {CapturePurpose::Thumbnail, 8, 4, 9},
            [frames](FrameCaptureReceipt frame) { frames->push_back(std::move(frame)); });
    };
    backend.frameHook(false);
    EXPECT_FALSE(host.clientSession().capabilityBits().has(CapBit::FrameCapture));
    expectError(request(), ErrorCode::Unavailable);
    backend.frameHook(true);
    EXPECT_TRUE(host.clientSession().capabilityBits().has(CapBit::FrameCapture));
    auto const ticket = request();
    ASSERT_TRUE(isOk(ticket));
    ASSERT_TRUE(backend.finishFrame());
    ASSERT_EQ(frames->size(), 1u);
    EXPECT_EQ(frames->front().ticket, std::get<0>(ticket));
    EXPECT_EQ(frames->front().error.code, ErrorCode::None);
    EXPECT_EQ(frames->front().frameIndex, 9u);
    EXPECT_EQ(frames->front().rgbaBytes.size(), 8u * 4u * 4u);
}

TEST(CapabilitiesContractTest, SurfaceAndFrameCaptureFollowHookAvailability) {
    runBothBackends({.clientSessionCalls = 2, .renderCalls = 3}, checkRender);
}

void checkAudio(IPlatformHost& host, FakeBackend& backend) {
    auto chunks = std::make_shared<std::vector<AudioChunk>>();
    auto receipts = std::make_shared<std::vector<AudioReceipt>>();
    auto& audio = host.audio();
    ASSERT_TRUE(isOk(audio.setListener({1, 2, 3, true, true})));
    auto const listener = backend.replay().listener;
    EXPECT_TRUE(listener.valid);
    EXPECT_TRUE(listener.followingRecorder);
    EXPECT_FLOAT_EQ(listener.z, 3.f);
    auto const ticket = audio.startCapture([chunks](AudioChunk chunk) { chunks->push_back(std::move(chunk)); },
        [receipts](AudioReceipt receipt) { receipts->push_back(std::move(receipt)); });
    ASSERT_TRUE(isOk(ticket));
    AudioChunk chunk;
    chunk.interleavedPcm = {0.25f, -0.25f, 0.5f, -0.5f};
    backend.audioChunk(chunk);
    ASSERT_TRUE(isOk(audio.stopCapture()));
    backend.audioChunk(chunk);
    ASSERT_TRUE(isOk(audio.drainReceipts()));
    ASSERT_EQ(chunks->size(), 1u);
    EXPECT_EQ(chunks->front().interleavedPcm, chunk.interleavedPcm);
    ASSERT_EQ(receipts->size(), 1u);
    EXPECT_EQ(receipts->front().ticket, std::get<0>(ticket));
    EXPECT_EQ(receipts->front().outcome, TaskOutcome::Executed);
    EXPECT_EQ(receipts->front().framesDelivered, 2u);
    backend.enableAll(false);
    expectError(audio.setListener({4, 5, 6, true}), ErrorCode::Unavailable);
    ASSERT_TRUE(isOk(audio.setListener({})));
    EXPECT_FALSE(backend.replay().listener.valid);
}

TEST(CapabilitiesContractTest, OfflineAudioCaptureAndSpatialListener) {
    runBothBackends({.audioCalls = 6}, checkAudio);
}

void checkHost(IPlatformHost& host, FakeBackend& backend) {
    constexpr std::array<std::string_view, 7> names{
        "session", "packet_bridge", "actor_access", "terrain_access", "persistent_world",
        "camera_presentation", "render_audio"
    };
    ASSERT_EQ(kCapabilityDomains.size(), names.size());
    for (std::size_t i = 0; i < names.size(); ++i) {
        auto const& descriptor = kCapabilityDomains[i];
        EXPECT_EQ(descriptor.domain, static_cast<CapabilityDomain>(i));
        EXPECT_EQ(descriptor.name, names[i]);
        EXPECT_TRUE(descriptor.header.starts_with("playback/game/caps/"));
        EXPECT_TRUE(PlatformHost::supportsDomain(descriptor.domain));
    }
    EXPECT_FALSE(PlatformHost::supportsDomain(CapabilityDomain::Count));
    PlatformHost const fromContext(backend.ctx);
    EXPECT_EQ(&fromContext.context(), &backend.ctx);
    EXPECT_EQ(&fromContext.raw(), &backend.owner.host());
    EXPECT_EQ(&host.context(), &backend.ctx);
    EXPECT_EQ(&std::as_const(host).context(), &backend.ctx);
    fake::setGameVersion(backend.ctx, "1.26.60");
    EXPECT_EQ(host.system().gameVersion(), "1.26.60");
    auto previous = host.capabilityBits().revision;
    EXPECT_EQ(fromContext.capabilityBits().revision, previous);
    for (bool enabled : {false, true}) {
        backend.enableAll(enabled);
        auto const bits = host.capabilityBits();
        EXPECT_GT(bits.revision, previous);
        previous = bits.revision;
        EXPECT_EQ(bits, capabilityBitsOf(host.capabilityReport()));
        EXPECT_EQ(fromContext.capabilityBits(), bits);
        EXPECT_EQ(capabilityBitsOf(fromContext.capabilityReport()), bits);
        for (unsigned i = 0; i < static_cast<unsigned>(CapBit::Count); ++i) {
            EXPECT_EQ(bits.has(static_cast<CapBit>(i)), enabled);
        }
    }
    CapabilityReport mixed;
    mixed.revision = previous + 1;
    mixed.packetReplay.available = true;
    mixed.nativeSpatialAudio.available = true;
    backend.report(mixed);
    CapabilityBits expected{0, mixed.revision};
    expected.set(CapBit::PacketReplay, true);
    expected.set(CapBit::NativeSpatialAudio, true);
    EXPECT_EQ(host.capabilityBits(), expected);
    EXPECT_EQ(capabilityBitsOf(host.capabilityReport()), expected);
    EXPECT_EQ(fromContext.capabilityBits(), expected);
    EXPECT_EQ(capabilityBitsOf(fromContext.capabilityReport()), expected);
}

TEST(CapabilitiesContractTest, HostDomainsAndRevisionedReportBits) {
    runBothBackends({.systemCalls = 1, .clientSessionCalls = 7}, checkHost);
}

struct LocalSelectionTest : ::testing::Test {
    static constexpr auto         equipment = core::protocol::PacketIds::PlayerEquipment;
    static constexpr auto         target    = core::protocol::kRecordedPlayerRuntimeId;
    FakeBackend                   backend;
    RecordingSpyPlatformHost      host{backend.owner.host()};
    core::recording::WorldCapture capture{host};
    SessionState                  session;
    fake::RecordingInputs         inputs;
    int                           selected{}, encoded{};

    static Packet hand(uint64_t runtime, int slot) {
        core::format::ByteBuffer wire;
        wire.writeUnsignedVarInt64(runtime);
        // Manual item descriptor: slot zero is empty, other slots contain one item.
        wire.writeVarInt(slot ? 1 : 0);
        if (slot) {
            wire.write("\x01\0", 2); // little-endian count
            wire.writeUnsignedVarInt(0);
            wire.writeBool(false);
            wire.writeVarInt(0);
            wire.writeString(std::string(10, '\0'));
        }
        wire.writeByte(static_cast<uint8_t>(slot));
        wire.writeByte(static_cast<uint8_t>(slot));
        wire.writeByte(0);
        return {equipment, std::move(wire.mBuffer)};
    }

    void SetUp() override {
        session.guard   = {1, 42, 0};
        session.inWorld = session.worldReady = session.playerAvailable = session.clientAvailable = true;
        session.readyToRender = session.networkReady = session.localIdentityTrusted = true;
        session.localActorId                                                        = 42;
        session.localRuntimeId                                                      = 123;
        backend.session(session);
        inputs.localActor = ActorState{
            .uniqueId    = 42,
            .runtimeId   = 123,
            .displayName = "Recorder",
            .position    = {0, 65, 0},
            .isPlayer    = true
        };
        inputs.nativeRemap = [](uint16_t         id,
                                std::string_view bytes,
                                auto const&      spec,
                                std::optional<uint32_t>) -> core::protocol::LocalPlayerRemapResult {
            using Status = core::protocol::LocalPlayerRemapStatus;
            if (id != equipment || core::protocol::readVarUInt(bytes) != spec.sourceRuntimeId)
                return {Status::Failed, {}};
            core::format::ByteBuffer wire;
            wire.writeUnsignedVarInt64(spec.targetRuntimeId);
            wire.mBuffer.append(bytes);
            return {Status::Remapped, std::move(wire.mBuffer)};
        };
        fake::setRecordingInputs(backend.ctx, inputs);
        host.actors().supplySelection = [&](auto const& options, auto& batch) {
            if (batch.localActor && core::recording::needsLocalMainHand(options.previousLocalSlot, selected)) {
                ++encoded;
                batch.localMainHand = hand(batch.localActor->runtimeId, selected);
            }
        };
        capture.onRecordingStarted(session, {17, {}});
    }

    void tick(int slot, bool changed) {
        selected = slot;
        core::recording::RecordingTickDelta delta;
        capture.collectTickStateDelta(delta, nullptr);
        ASSERT_TRUE(delta.failure.empty()) << delta.failure;
        ASSERT_EQ(delta.packets.size(), changed ? 2u : 0u);
        if (!changed) return;
        EXPECT_EQ(delta.packets[0].packetId, 48);
        EXPECT_EQ(delta.packets[0].payload, std::string({static_cast<char>(slot), char(0), char(1)}));
        EXPECT_EQ(delta.packets[1].packetId, equipment);
        EXPECT_EQ(delta.packets[1].payload, hand(target, slot).payload);
    }

    void snapshotInventory(int slot) {
        inputs.inventoryByRuntimeId[123] = {
            {48, std::string{static_cast<char>(slot), char(0), char(1)}},
            hand(123, slot)
        };
        fake::setRecordingInputs(backend.ctx, inputs);
    }
};

TEST_F(LocalSelectionTest, RecordsOnlyValidChangesWithoutInboundPacketsOrInventoryScans) {
    fake::clearTrace(backend.ctx);
    tick(0, true);
    tick(2, true);
    tick(2, false);
    tick(-1, false);
    tick(9, false);
    tick(2, false);
    tick(0, true);
    EXPECT_EQ(encoded, 3);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(backend.ctx), "readInventoryAndHud"), 7);
    session.guard.dimensionId      = 1;
    inputs.localActor->dimensionId = 1;
    backend.session(session);
    fake::setRecordingInputs(backend.ctx, inputs);
    capture.commitDimensionTransition(1);
    capture.onDimensionChanged(0, 1);
    tick(0, true);
    tick(0, false);

    auto slotPacket = [](uint32_t containerId, uint32_t slot, uint8_t itemId) {
        core::format::ByteBuffer wire;
        wire.writeUnsignedVarInt(containerId);
        wire.writeUnsignedVarInt(slot);
        wire.writeByte(0);
        wire.writeByte(0);
        wire.writeByte(itemId);
        return Packet{50, std::move(wire.mBuffer)};
    };
    inputs.inventoryByRuntimeId[123] = {
        slotPacket(0, 0, 1),
        slotPacket(120, 1, 2),
        {39, "ignored"}
    };
    fake::setRecordingInputs(backend.ctx, inputs);
    core::recording::RecordingTickDelta initialHud;
    capture.collectTickStateDelta(initialHud, nullptr);
    ASSERT_TRUE(initialHud.failure.empty()) << initialHud.failure;
    ASSERT_EQ(initialHud.packets.size(), 2u);
    EXPECT_EQ(initialHud.packets[0].packetId, 50);
    EXPECT_EQ(initialHud.packets[0].payload, slotPacket(0, 0, 1).payload);
    EXPECT_EQ(initialHud.packets[1].packetId, 50);
    EXPECT_EQ(initialHud.packets[1].payload, slotPacket(120, 1, 2).payload);

    core::recording::RecordingTickDelta unchangedHud;
    capture.collectTickStateDelta(unchangedHud, nullptr);
    ASSERT_TRUE(unchangedHud.failure.empty()) << unchangedHud.failure;
    EXPECT_TRUE(unchangedHud.packets.empty());

    inputs.inventoryByRuntimeId[123] = {
        slotPacket(0, 0, 1),
        slotPacket(120, 1, 3),
        {39, "ignored"}
    };
    fake::setRecordingInputs(backend.ctx, inputs);
    core::recording::RecordingTickDelta changedArmor;
    capture.collectTickStateDelta(changedArmor, nullptr);
    ASSERT_TRUE(changedArmor.failure.empty()) << changedArmor.failure;
    ASSERT_EQ(changedArmor.packets.size(), 1u);
    EXPECT_EQ(changedArmor.packets[0].packetId, 50);
    EXPECT_EQ(changedArmor.packets[0].payload, slotPacket(120, 1, 3).payload);
}

TEST_F(LocalSelectionTest, SnapshotSeedsSelectionAndRotationPreservesOneClosingDelta) {
    using Status           = core::recording::RecordingSnapshotStatus;
    inputs.protocolVersion = 944;
    inputs.profiles[0]     = {
        0,
        "Overworld",
        {-32, 192}
    };
    core::format::ByteBuffer registry;
    registry.writeUnsignedVarInt(1);
    registry.writeString("minecraft:stone");
    registry.write("\x01\0\0\0\x0a\0\0", 7);
    inputs.itemRegistry = registry.mBuffer;
    snapshotInventory(0);
    auto initial = capture.stepInitialSnapshot(true, true);
    ASSERT_EQ(initial.status, Status::Ready) << initial.error;
    capture.onChunkSnapshotCommitted(initial);
    tick(0, false);
    tick(0, false);
    snapshotInventory(2);
    ASSERT_TRUE(capture.beginRotationSnapshot(nullptr));
    auto rotation = capture.stepRotationSnapshot(true);
    ASSERT_EQ(rotation.status, Status::Ready) << rotation.error;
    auto handPacket = std::ranges::find(rotation.entityPackets, equipment, &Packet::packetId);
    ASSERT_TRUE(handPacket != rotation.entityPackets.end());
    EXPECT_EQ(handPacket->payload, hand(target, 2).payload);
    tick(2, true);
    capture.onChunkSnapshotCommitted(rotation);
    tick(2, false);
    EXPECT_EQ(encoded, 0);
    snapshotInventory(0);
    ASSERT_TRUE(capture.beginRotationSnapshot(nullptr));
    auto catchup = capture.stepRotationSnapshot(true);
    ASSERT_EQ(catchup.status, Status::Ready) << catchup.error;
    capture.discardTickActorBatch();
    tick(0, false);
    tick(2, true);
    EXPECT_EQ(encoded, 1);
}

TEST_F(LocalSelectionTest, KeepsMatchingEchoAndIgnoresOtherActorsWhenFillingMissingHand) {
    selected = 2;
    core::recording::RecordingTickDelta echo;
    echo.packets = {
        {48, std::string("\x02\0\x01", 3)},
        hand(target, 2)
    };
    capture.collectTickStateDelta(echo, nullptr);
    EXPECT_TRUE(echo.failure.empty());
    EXPECT_EQ(echo.packets.size(), 2u);
    selected = 0;
    core::recording::RecordingTickDelta partial;
    partial.packets = {
        {48, std::string("\0\0\x01", 3)},
        hand(789, 0)
    };
    capture.collectTickStateDelta(partial, nullptr);
    EXPECT_TRUE(partial.failure.empty());
    ASSERT_EQ(partial.packets.size(), 3u);
    EXPECT_EQ(partial.packets.back().payload, hand(target, 0).payload);
}

TEST_F(LocalSelectionTest, RejectsOffhandAndMismatchedRemapWithoutWritingPartialSelection) {
    host.actors().supplySelection = [](auto const&, auto& batch) {
        batch.localMainHand                 = hand(123, 1);
        batch.localMainHand->payload.back() = 119;
    };
    core::recording::RecordingTickDelta invalid;
    capture.collectTickStateDelta(invalid, nullptr);
    EXPECT_FALSE(invalid.failure.empty());
    EXPECT_TRUE(invalid.packets.empty());
    host.actors().supplySelection = [](auto const&, auto& batch) { batch.localMainHand = hand(123, 1); };
    inputs.nativeRemap            = [](auto&&...) -> core::protocol::LocalPlayerRemapResult {
        return {core::protocol::LocalPlayerRemapStatus::NotMatched, {}};
    };
    fake::setRecordingInputs(backend.ctx, inputs);
    core::recording::RecordingTickDelta mismatch;
    capture.collectTickStateDelta(mismatch, nullptr);
    EXPECT_FALSE(mismatch.failure.empty());
    EXPECT_TRUE(mismatch.packets.empty());
}

TEST(CapabilitiesContractTest, WorldDriverFinishesActorTicksDuringPlaybackAndBulkCatchUp) {
    FakeBackend backend;
    RecordingSpyPlatformHost spy(backend.owner.host());
    core::replay::WorldDriver driver(spy);
    driver.enterLiveSession();
    auto const guard = backend.advance();
    auto const before = spy.calls.actorCalls;
    driver.afterReplayTickAdvanced(false);
    driver.afterReplayTickAdvanced(true);
    EXPECT_EQ(spy.calls.actorCalls, before + 2);
    auto const& ticks = spy.actors().finishedTicks;
    ASSERT_EQ(ticks.size(), 2u);
    EXPECT_EQ(ticks[0], std::make_pair(guard, false));
    EXPECT_EQ(ticks[1], std::make_pair(guard, true));
    backend.advance();
    expectError(world::finishReplayActorTick(backend.ctx, guard, false));
}

TEST(CapabilitiesContractTest, StaleReplayLaunchCancellationPreservesNewerRequest) {
    FakeBackend backend;
    backend.enableAll(true);
    RecordingSpyPlatformHost spy(backend.owner.host());
    LaunchWorldRequest request{};
    request.levelId = "newer";
    request.usePersistentChunks = false;
    ASSERT_TRUE(isOk(spy.worldSession().launchReplayWorld(request)));
    ASSERT_TRUE(isOk(spy.worldSession().cancelPendingReplayLaunch("older")));
    EXPECT_EQ(spy.calls.worldSessionCalls, 2);
    auto const replay = backend.replay();
    EXPECT_EQ(replay.cancelledLaunchIds, std::vector<std::string>{"older"});
    ASSERT_TRUE(replay.launchRequest);
    EXPECT_EQ(replay.launchRequest->levelId, request.levelId);
    EXPECT_EQ(std::get<0>(world::launchStatus(backend.ctx)).progress, NativeProgress::Pending);
    EXPECT_FALSE(client::sessionState(backend.ctx).leaveDone);
}

TEST(CapabilitiesContractTest, ReplayLaunchConfigPrepareAndClear) {
    FakeBackend backend;
    LaunchConfigPayloads const payloads{
        .startGame = "start",
        .itemRegistry = "items",
        .resourcePacksInfo = "packs-info",
        .resourcePackStack = "pack-stack",
        .enableServerResourcePacks = true,
    };
    ASSERT_TRUE(isOk(world::prepareReplayLaunchConfig(backend.ctx, payloads)));
    auto prepared = backend.replay();
    ASSERT_TRUE(prepared.launchConfig.has_value());
    EXPECT_EQ(prepared.launchConfig->startGame, "start");
    EXPECT_EQ(prepared.launchConfig->itemRegistry, "items");
    EXPECT_EQ(prepared.launchConfig->resourcePacksInfo, "packs-info");
    EXPECT_EQ(prepared.launchConfig->resourcePackStack, "pack-stack");
    EXPECT_TRUE(prepared.launchConfig->enableServerResourcePacks);
    EXPECT_FALSE(prepared.launchConfigCleared);
    EXPECT_EQ(prepared.launchConfigClearCount, 0u);
    ASSERT_TRUE(isOk(world::clearReplayLaunchConfig(backend.ctx)));
    auto cleared = backend.replay();
    ASSERT_TRUE(cleared.launchConfig.has_value());
    EXPECT_EQ(cleared.launchConfig->startGame, "start");
    EXPECT_TRUE(cleared.launchConfigCleared);
    EXPECT_EQ(cleared.launchConfigClearCount, 1u);
}

TEST(CapabilitiesContractTest, DirectPlatformHostInjectionRoutesProductionConsumersThroughOverrides) {
    FakeBackend backend;
    RecordingSpyPlatformHost spyHost(backend.owner.host());
    core::recording::WorldCapture capture(spyHost);
    core::replay::WorldDriver driver(spyHost);
    PlatformHost const platform(spyHost);
    EXPECT_EQ(&capture.host(), &platform.raw());
    EXPECT_EQ(&driver.host(), &platform.raw());
    EXPECT_EQ(&platform.raw(), static_cast<IPlatformHost*>(&spyHost));
    EXPECT_EQ(&platform.context(), &backend.ctx);
    for (bool enabled : {true, false}) {
        backend.enableAll(enabled);
        auto const before = spyHost.calls.clientSessionCalls;
        EXPECT_EQ(capture.capabilities().packetCapture, enabled);
        EXPECT_EQ(spyHost.calls.clientSessionCalls, before + 1);
        EXPECT_EQ(driver.capabilities().supportsLiveWorld, enabled);
        EXPECT_EQ(spyHost.calls.clientSessionCalls, before + 2);
        EXPECT_EQ(playback::audio::exportcap::isAvailable(spyHost), enabled);
        EXPECT_EQ(spyHost.calls.clientSessionCalls, before + 3);
        EXPECT_EQ(platform.capabilityBits().has(CapBit::PacketCapture), enabled);
        EXPECT_EQ(spyHost.calls.clientSessionCalls, before + 4);
    }
}

} // namespace
} // namespace playback::game
