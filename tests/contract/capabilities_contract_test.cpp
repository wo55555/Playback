#include "playback/game/caps/ActorAccessCap.h"
#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/PersistentWorldCap.h"
#include "playback/game/caps/RenderAudioCap.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/game/caps/TerrainAccessCap.h"
#include "playback/game/PlatformHost.h"
#include "playback/core/protocol/PacketIds.h"

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace playback::game {
namespace {

// Only the adapter drives external inputs, advances queues and observes side effects.
// The contract calls the linked capability implementations through Context directly.
struct FakeBackend {
    fake::ScopedFakeContext owner;
    Context& ctx = owner.get();

    FakeBackend() { enableAll(true); }
    void enableAll(bool enabled) { fake::setAllCapabilitiesAvailable(ctx, enabled); }
    void report(CapabilityReport value) { fake::setCapabilities(ctx, std::move(value)); }
    WorldGuard advance(int dimension = 1) { return fake::advanceWorldGuard(ctx, dimension); }
    void session(SessionState state) { fake::setSessionState(ctx, std::move(state)); }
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

using Backend = FakeBackend;

template <class T>
void expectError(Result<T> const& result, ErrorCode code = ErrorCode::StaleSession) {
    ASSERT_NE(errorOf(result), nullptr);
    EXPECT_EQ(errorOf(result)->code, code);
}

TEST(CapabilitiesContractTest, SessionTransitionsAndDimensionDefinitionsFollowGuard) {
    Backend backend;
    auto& ctx = backend.ctx;
    auto const before = client::sessionState(ctx);
    EXPECT_FALSE(before.inWorld);
    auto const guard = backend.advance();
    EXPECT_NE(guard, before.guard);
    SessionState session;
    session.guard = guard;
    session.inWorld = true;
    backend.session(session);
    EXPECT_FALSE(std::get<bool>(world::isWorldReady(ctx, guard)));
    session.worldReady = true;
    backend.session(session);
    EXPECT_TRUE(client::sessionState(ctx).inWorld);
    EXPECT_TRUE(std::get<bool>(world::isWorldReady(ctx, guard)));
    backend.definitions("definitions");
    DimensionProfile profile;
    profile.dimensionId = guard.dimensionId;
    profile.name = "custom";
    ASSERT_TRUE(isOk(world::installDimensionDefinition(ctx, guard, profile)));
    ASSERT_TRUE(isOk(world::registerDimension(ctx, guard, profile)));
    auto const actual = std::get<DimensionProfile>(world::readDimensionProfile(ctx, guard));
    EXPECT_EQ(actual.dimensionId, guard.dimensionId);
    EXPECT_EQ(actual.name, profile.name);
    EXPECT_EQ(std::get<0>(world::readDimensionDefinitions(ctx, guard)), std::optional<std::string>{"definitions"});
    ASSERT_TRUE(isOk(world::leaveReplayWorld(ctx, guard)));
    auto const left = client::sessionState(ctx);
    EXPECT_TRUE(left.leaveDone);
    EXPECT_FALSE(left.inWorld);
    EXPECT_FALSE(left.worldReady);
    EXPECT_NE(left.guard, guard);
    expectError(world::isWorldReady(ctx, guard));
    expectError(world::readDimensionProfile(ctx, guard));
    expectError(world::readDimensionDefinitions(ctx, guard));
    expectError(world::installDimensionDefinition(ctx, guard, profile));
}

TEST(CapabilitiesContractTest, PacketCaptureModesAndDispatch) {
    std::vector<std::string> seen;
    Backend backend;
    auto& ctx = backend.ctx;
    auto const guard = backend.advance();
    Events events;
    events.packet = [&](PacketView const& packet) {
        EXPECT_EQ(packet.guard, guard);
        seen.emplace_back(packet.payload);
    };
    ASSERT_TRUE(isOk(client::installEvents(ctx, events)));
    expectError(client::installEvents(ctx, events), ErrorCode::Busy);
    using Mode = PacketCaptureMode;
    for (auto mode : {Mode::Off, Mode::Passive, Mode::Recording, Mode::Paused, Mode::ReplayRequests}) {
        ASSERT_TRUE(isOk(client::setPacketCaptureMode(ctx, mode)));
        EXPECT_EQ(backend.captureMode(), mode);
        seen.clear();
        backend.receive({.guard = guard, .packetId = 7, .payload = "data"});
        if (mode == Mode::Off || mode == Mode::ReplayRequests) EXPECT_TRUE(seen.empty());
        else EXPECT_EQ(seen, std::vector<std::string>{"data"});
    }
    backend.receive({.guard = guard, .packetId = core::protocol::PacketIds::SubChunkRequestPacket,
                     .direction = PacketDirection::Outbound, .payload = "request"});
    EXPECT_EQ(seen, std::vector<std::string>{"request"});
    ASSERT_TRUE(isOk(client::uninstallEvents(ctx)));
    EXPECT_EQ(backend.captureMode(), Mode::Off);
    ASSERT_TRUE(isOk(client::setPacketCaptureMode(ctx, Mode::Recording)));
    backend.receive({.guard = guard, .packetId = 7, .payload = "late"});
    EXPECT_EQ(seen.size(), 1u);
    std::string const bytes("a\0b", 3);
    ASSERT_TRUE(isOk(world::applyPacket(ctx, guard, 7, bytes)));
    backend.advance();
    expectError(world::applyPacket(ctx, guard, 7, bytes));
    auto const packets = backend.actions().packets;
    ASSERT_EQ(packets.size(), 1u);
    EXPECT_EQ(packets.front().guard, guard);
    EXPECT_EQ(packets.front().packetId, 7u);
    EXPECT_EQ(packets.front().payload, bytes);
}

TEST(CapabilitiesContractTest, LocalPlayerRemapRequiresMatchingSourceIdentity) {
    Backend backend;
    LocalPlayerRemapSpec spec;
    spec.targetUuid.fill(2);
    std::string const payload = std::string(16, '\1') + "tail";
    auto remap = [&] {
        return client::remapLocalPlayerPacket(backend.ctx, core::protocol::PacketIds::PlayerSkin, payload, spec);
    };
    EXPECT_EQ(remap().status, LocalPlayerRemapStatus::SourceUnresolved);
    spec.sourceUuid = UuidBytes{};
    EXPECT_EQ(remap().status, LocalPlayerRemapStatus::NotMatched);
    spec.sourceUuid->fill(1);
    auto const result = remap();
    EXPECT_EQ(result.status, LocalPlayerRemapStatus::Remapped);
    EXPECT_EQ(result.payload, std::string(16, '\2') + "tail");
}

auto actorFields(ActorState const& a) {
    return std::tie(a.uniqueId, a.runtimeId, a.dimensionId, a.typeId, a.displayName,
                    a.position.x, a.position.y, a.position.z, a.yaw, a.pitch, a.headYaw,
                    a.isPlayer, a.onGround, a.bodyYaw, a.alive, a.spawnPacket);
}

TEST(CapabilitiesContractTest, ActorCaptureAndDirectReadParity) {
    Backend backend;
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
    auto const result = world::captureActorStates(backend.ctx, guard, {});
    ASSERT_TRUE(isOk(result));
    auto const& batch = std::get<0>(result).actors;
    ASSERT_EQ(batch.size(), expected.size());
    for (auto const& actor : batch) {
        SCOPED_TRACE(actor.uniqueId);
        auto const it = expected.find(actor.uniqueId);
        ASSERT_NE(it, expected.end());
        EXPECT_EQ(actorFields(actor), actorFields(it->second));
        auto const direct = world::readActorState(backend.ctx, guard, {actor.uniqueId, actor.runtimeId}, ActorDetail::WithSpawn);
        ASSERT_TRUE(isOk(direct));
        ASSERT_TRUE(std::get<0>(direct).has_value());
        EXPECT_EQ(actorFields(actor), actorFields(*std::get<0>(direct)));
        expected.erase(it);
    }
    EXPECT_TRUE(expected.empty());
}

TEST(CapabilitiesContractTest, TerrainLeaseSerializationAndGuardedWrites) {
    Backend backend;
    auto& ctx = backend.ctx;
    auto const guard = backend.advance();
    ColumnKey const key{-3, 4};
    SerializedColumn const source{{1, "level"}, {{2, "sub"}}, "persistent"};
    backend.terrain(key, source);
    EXPECT_EQ(std::get<0>(world::enumerateLoadedColumns(ctx, guard, key, 1)), std::vector<ColumnKey>{key});
    EXPECT_TRUE(std::get<0>(world::readColumnState(ctx, guard, key)).ready());
    auto const lease = std::get<0>(world::retainColumn(ctx, guard, key));
    EXPECT_EQ(lease.guard, guard);
    EXPECT_EQ(lease.key, key);
    EXPECT_EQ(backend.replay().leases.size(), 1u);
    auto const data = std::get<0>(world::serializeColumn(ctx, guard, key, true));
    EXPECT_EQ(data.level, source.level);
    ASSERT_EQ(data.subs, source.subs);
    EXPECT_EQ(data.persistentChunk, source.persistentChunk);
    EXPECT_TRUE(std::get<0>(world::serializeColumn(ctx, guard, key, false)).persistentChunk.empty());
    ASSERT_TRUE(isOk(world::applyLevelChunk(ctx, guard, data.level.payload)));
    ASSERT_TRUE(isOk(world::applySubChunk(ctx, guard, data.subs.front().payload)));
    ASSERT_TRUE(isOk(world::releaseColumn(ctx, lease)));
    EXPECT_TRUE(backend.replay().leases.empty());
    backend.advance();
    expectError(world::retainColumn(ctx, guard, key));
    expectError(world::serializeColumn(ctx, guard, key, true));
    expectError(world::applyLevelChunk(ctx, guard, "late"));
    expectError(world::applySubChunk(ctx, guard, "late"));
    EXPECT_EQ(backend.actions().levelChunks, std::vector<std::string>{"level"});
    EXPECT_EQ(backend.actions().subChunks, std::vector<std::string>{"sub"});
}

TEST(CapabilitiesContractTest, PersistentUpdatesRejectInvalidAndExpiredGuards) {
    Backend backend;
    auto& ctx = backend.ctx;
    auto const guard = backend.advance();
    PersistentUpdates source;
    source.blocks.push_back({1, 2, 3, 0, "block"});
    source.items.push_back({17, 82, core::format::PersistentItemSlotKind::Offhand, true, "item"});
    backend.persistent({7, "update"}, source);
    auto const decoded = std::get<0>(world::readPersistentUpdates(ctx, guard, 7, "update"));
    EXPECT_EQ(decoded.blocks, source.blocks);
    ASSERT_EQ(decoded.items, source.items);
    ASSERT_TRUE(isOk(world::applyPersistentBlockUpdates(ctx, guard, decoded.blocks)));
    ASSERT_TRUE(isOk(world::applyPersistentItemUpdate(ctx, guard, decoded.items.front())));
    backend.advance();
    for (auto invalid : {WorldGuard{}, guard}) {
        expectError(world::readPersistentUpdates(ctx, invalid, 7, "update"));
        expectError(world::applyPersistentBlockUpdates(ctx, invalid, decoded.blocks));
        expectError(world::applyPersistentItemUpdate(ctx, invalid, decoded.items.front()));
    }
    EXPECT_EQ(backend.actions().blocks, source.blocks);
    EXPECT_EQ(backend.actions().items, source.items);
}

TEST(CapabilitiesContractTest, CameraClearControlsPendingServerObserver) {
    using Mode = ClearCameraMode;
    for (auto mode : {Mode::ParkAtPose, Mode::PreserveLiveUserInput, Mode::RestoreAndCancel}) {
        std::vector<Status> completions;
        Backend backend;
        auto& ctx = backend.ctx;
        auto const guard = backend.advance();
        Presentation active;
        active.camera.mode = CameraMode::Override;
        active.camera.pose = CameraPose{};
        ASSERT_TRUE(isOk(view::applyPresentation(ctx, guard, active)));
        ASSERT_TRUE(isOk(view::setServerObserverFeet(ctx, guard, {1, 2, 3}, 4, 5,
            [&](Status status) { completions.push_back(std::move(status)); })));
        Presentation clear;
        clear.camera.clearMode = static_cast<Mode>(255);
        expectError(view::applyPresentation(ctx, guard, clear), ErrorCode::InvalidArgument);
        EXPECT_TRUE(completions.empty());
        EXPECT_EQ(backend.replay().view.camera.mode, CameraMode::Override);
        clear.camera.clearMode = mode;
        ASSERT_TRUE(isOk(view::applyPresentation(ctx, guard, clear)));
        EXPECT_EQ(backend.replay().lastClearCameraMode, mode);
        if (mode == Mode::RestoreAndCancel) {
            EXPECT_FALSE(backend.runTask());
            ASSERT_EQ(completions.size(), 1u);
            expectError(completions.front(), ErrorCode::Cancelled);
            EXPECT_FALSE(backend.replay().serverObserver.has_value());
        } else {
            EXPECT_TRUE(completions.empty());
            ASSERT_TRUE(backend.runTask());
            ASSERT_EQ(completions.size(), 1u);
            EXPECT_TRUE(isOk(completions.front()));
            auto const observer = backend.replay().serverObserver;
            ASSERT_TRUE(observer.has_value());
            EXPECT_FLOAT_EQ(observer->position.x, 1.f);
        }
        backend.advance();
        expectError(view::applyPresentation(ctx, guard, clear));
    }
}

TEST(CapabilitiesContractTest, SurfaceAndFrameCaptureFollowHookAvailability) {
    std::vector<FrameCaptureReceipt> frames;
    Backend backend;
    auto& ctx = backend.ctx;
    auto const guard = backend.advance();
    backend.surface({8, 4, 1.5f});
    auto const metrics = std::get<0>(render::surfaceMetrics(ctx));
    EXPECT_EQ(metrics.width, 8u);
    EXPECT_EQ(metrics.height, 4u);
    EXPECT_FLOAT_EQ(metrics.dpiScale, 1.5f);
    auto request = [&] {
        return render::requestFrameCapture(ctx, guard, {CapturePurpose::Thumbnail, 8, 4, 9},
            [&](FrameCaptureReceipt frame) { frames.push_back(std::move(frame)); });
    };
    backend.frameHook(false);
    EXPECT_FALSE(client::capabilityBits(ctx).has(CapBit::FrameCapture));
    expectError(request(), ErrorCode::Unavailable);
    backend.frameHook(true);
    EXPECT_TRUE(client::capabilityBits(ctx).has(CapBit::FrameCapture));
    auto const ticket = request();
    ASSERT_TRUE(isOk(ticket));
    ASSERT_TRUE(backend.finishFrame());
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames.front().ticket, std::get<0>(ticket));
    EXPECT_EQ(frames.front().error.code, ErrorCode::None);
    EXPECT_EQ(frames.front().frameIndex, 9u);
    EXPECT_EQ(frames.front().rgbaBytes.size(), 8u * 4u * 4u);
}

TEST(CapabilitiesContractTest, OfflineAudioCaptureAndSpatialListener) {
    std::vector<AudioChunk> chunks;
    std::vector<AudioReceipt> receipts;
    Backend backend;
    auto& ctx = backend.ctx;
    ASSERT_TRUE(isOk(audio::setListener(ctx, {1, 2, 3, true, true})));
    auto const listener = backend.replay().listener;
    EXPECT_TRUE(listener.valid);
    EXPECT_TRUE(listener.followingRecorder);
    EXPECT_FLOAT_EQ(listener.z, 3.f);
    auto const ticket = audio::startCapture(ctx, [&](AudioChunk chunk) { chunks.push_back(std::move(chunk)); },
        [&](AudioReceipt receipt) { receipts.push_back(std::move(receipt)); });
    ASSERT_TRUE(isOk(ticket));
    AudioChunk chunk;
    chunk.interleavedPcm = {0.25f, -0.25f, 0.5f, -0.5f};
    backend.audioChunk(chunk);
    ASSERT_TRUE(isOk(audio::stopCapture(ctx)));
    backend.audioChunk(chunk);
    ASSERT_TRUE(isOk(audio::drainReceipts(ctx)));
    ASSERT_EQ(chunks.size(), 1u);
    EXPECT_EQ(chunks.front().interleavedPcm, chunk.interleavedPcm);
    ASSERT_EQ(receipts.size(), 1u);
    EXPECT_EQ(receipts.front().ticket, std::get<0>(ticket));
    EXPECT_EQ(receipts.front().outcome, TaskOutcome::Executed);
    EXPECT_EQ(receipts.front().framesDelivered, 2u);
    backend.enableAll(false);
    expectError(audio::setListener(ctx, {4, 5, 6, true}), ErrorCode::Unavailable);
    ASSERT_TRUE(isOk(audio::setListener(ctx, {})));
    EXPECT_FALSE(backend.replay().listener.valid);
}

TEST(CapabilitiesContractTest, HostDomainsAndRevisionedReportBits) {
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
    Backend backend;
    PlatformHost const host(backend.ctx);
    EXPECT_EQ(&host.context(), &backend.ctx);
    auto previous = host.capabilityBits().revision;
    for (bool enabled : {false, true}) {
        backend.enableAll(enabled);
        auto const bits = host.capabilityBits();
        EXPECT_GT(bits.revision, previous);
        previous = bits.revision;
        EXPECT_EQ(bits, capabilityBitsOf(host.capabilityReport()));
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
}

} // namespace
} // namespace playback::game
