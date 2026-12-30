#include "playback/CompatApi.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/protocol/WorldConfiguration.h"
#include "playback/core/replay/CameraSubjectPolicy.h"
#include "playback/core/replay/ChunkInjectionQueue.h"
#include "playback/core/replay/PreviewFramePolicy.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayHandPolicy.h"
#include "playback/core/model/ReplayWorldSpec.h"
#include "playback/core/replay/WorldDriver.h"
#include "playback/game/caps/TerrainAccessCap.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "fakes/FakeGame.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

namespace fake = game::fake;
namespace ids  = protocol::PacketIds;
using Drain    = ChunkDrainStatus;
using Mode     = format::ReplayCompatibilityMode;

TEST(WorldConfigurationTest, WorldDimensionIdBoundaries) {
    using Kind = protocol::WorldDimensionKind;
    auto const levelId = createReplayWorldId();
    auto check = [&](std::int32_t id, Kind kind) {
        EXPECT_EQ(protocol::classifyWorldDimension(id), kind);
        EXPECT_EQ(isReplayInitialDimension(id), kind == Kind::Vanilla);
        EXPECT_EQ(isValidReplayLaunchTarget(levelId, id), kind == Kind::Vanilla);
    };
    check(-1, Kind::Invalid);
    check(0, Kind::Vanilla);
    check(1, Kind::Vanilla);
    check(2, Kind::Vanilla);
    check(3, Kind::Invalid);
    check(999, Kind::Invalid);
    check(1000, Kind::Custom);
    check(65534, Kind::Custom);
    check(65535, Kind::Invalid);
    EXPECT_EQ(protocol::worldVanillaDimensionName(0), "minecraft:overworld");
    EXPECT_EQ(protocol::worldVanillaDimensionName(1), "minecraft:nether");
    EXPECT_EQ(protocol::worldVanillaDimensionName(2), "minecraft:the_end");
    EXPECT_TRUE(protocol::worldVanillaDimensionName(1000).empty());
}

TEST(WorldConfigurationTest, WorldDimensionProfileConflicts) {
    using protocol::DimensionProfile;
    using Match = protocol::WorldDimensionMatch;
    DimensionProfile const profile{1000, "test:sky", {-64, 320, true}, 1};
    EXPECT_TRUE(validWorldCustomProfile(profile));
    EXPECT_FALSE(protocol::validWorldCustomProfile({999, "test:sky", {}}));
    EXPECT_FALSE(protocol::validWorldCustomProfile({1000, "", {}}));
    EXPECT_FALSE(protocol::validWorldCustomProfile({1000, std::string("test:\0sky", 9), {}}));
    EXPECT_FALSE(protocol::validWorldCustomProfile({1000, "test:sky", {-2049, 320}}));
    EXPECT_FALSE(protocol::validWorldCustomProfile({1000, "test:sky", {-64, 2049}}));
    EXPECT_FALSE(protocol::validWorldCustomProfile({1000, "test:sky", {64, 64}}));
    EXPECT_TRUE(protocol::matchesWorldVanillaProfile({1, "minecraft:nether", {}}));
    EXPECT_FALSE(protocol::matchesWorldVanillaProfile({1, "minecraft:overworld", {}}));
    EXPECT_FALSE(protocol::matchesWorldVanillaProfile({1, "minecraft:nether", {}, 2}));
    EXPECT_FALSE(protocol::matchesWorldVanillaProfile({1000, "", {}}));

    EXPECT_EQ(matchWorldDimensionIdentity(profile, 1001, "test:moon"), Match::Missing);
    EXPECT_EQ(matchWorldDimensionIdentity(profile, 1001, "test:sky"), Match::Conflict);
    EXPECT_EQ(matchWorldDimensionIdentity(profile, 1000, "test:moon"), Match::Conflict);
    EXPECT_EQ(matchWorldDimensionIdentity(profile, 1000, "test:sky"), Match::Exact);

    std::vector<DimensionProfile> definitions{{1001, "test:moon", {}}};
    EXPECT_EQ(matchWorldDimensionDefinitions(profile, definitions), Match::Missing);
    definitions.push_back({1000, "test:sky", {-64, 320, false, true}, 1});
    EXPECT_EQ(matchWorldDimensionDefinitions(profile, definitions), Match::Exact);
    definitions.back().bounds.maxY = 256;
    EXPECT_EQ(matchWorldDimensionDefinitions(profile, definitions), Match::Conflict);
    definitions.back() = profile;
    definitions.back().generatorType = 2;
    EXPECT_EQ(matchWorldDimensionDefinitions(profile, definitions), Match::Conflict);
    definitions.back() = profile;
    definitions.push_back(profile);
    EXPECT_EQ(matchWorldDimensionDefinitions(profile, definitions), Match::Conflict);
    definitions.back().name = "test:other";
    EXPECT_EQ(matchWorldDimensionDefinitions(profile, definitions), Match::Conflict);
}

TEST(WorldConfigurationTest, ReplayCreationDefaults) {
    EXPECT_EQ(protocol::kWorldDefaultCloudHeight, 128);
    EXPECT_EQ(protocol::kWorldDefaultBiome, "minecraft:ocean");
    for (bool useVoid : {false, true}) {
        auto const rules = replayCreationRules(useVoid);
        EXPECT_EQ(rules.mode, ReplayCreationMode::Spectator);
        EXPECT_EQ(rules.generator, useVoid ? ReplayCreationGenerator::Void : ReplayCreationGenerator::Flat);
        EXPECT_EQ(rules.commands, ReplayCommandAccess::Owner);
        EXPECT_EQ(rules.player, ReplayPlayerAccess::Operator);
        EXPECT_FALSE(rules.forceMode);
        EXPECT_FALSE(rules.immutable);
        EXPECT_FALSE(rules.multiplayer);
        EXPECT_FALSE(rules.lan);
        EXPECT_FALSE(rules.disableInteractions);
        EXPECT_TRUE(rules.cheatsEnabled);
        EXPECT_TRUE(rules.commandsEnabled);
        EXPECT_TRUE(rules.lockTime);
        EXPECT_TRUE(rules.lockGameRules);
    }

    std::filesystem::path const replayFile{"replay.zip"};
    protocol::LaunchWorldRequest request;
    auto const defaults = makeReplayLaunchSpec(request, replayFile);
    EXPECT_EQ(defaults.levelName, "Playback Replay");
    EXPECT_TRUE(defaults.replayFile.empty());
    request.worldName                 = "Test world";
    request.initialDimensionId        = 2;
    request.spawnX                    = -12;
    request.spawnY                    = 90;
    request.spawnZ                    = 17;
    request.worldTime                 = 12345;
    request.seed                      = 12345678901LL;
    request.voidGenerator             = false;
    request.networkVersion            = 100;
    request.enableServerResourcePacks = true;
    auto const spec = makeReplayLaunchSpec(request, replayFile);
    EXPECT_EQ(spec.levelName, request.worldName);
    EXPECT_EQ(spec.initialDimensionId, request.initialDimensionId);
    EXPECT_EQ(spec.spawnX, request.spawnX);
    EXPECT_EQ(spec.spawnY, request.spawnY);
    EXPECT_EQ(spec.spawnZ, request.spawnZ);
    EXPECT_EQ(spec.timeOfDay, request.worldTime);
    EXPECT_EQ(spec.randomSeed, request.seed);
    EXPECT_EQ(spec.useVoidGenerator, request.voidGenerator);
    EXPECT_EQ(spec.networkVersion, request.networkVersion);
    EXPECT_EQ(spec.replayFile, replayFile);
}

std::string levelChunk() {
    format::ByteBuffer wire;
    wire.writeVarInt(0); // x
    wire.writeVarInt(0); // z
    wire.writeVarInt(0); // dimension
    wire.writeUnsignedVarInt(0);
    wire.writeBool(false); // No optional subchunk limit.
    wire.writeBool(false); // No cache.
    wire.writeUnsignedVarInt(0); // Empty blob hash vector.
    wire.writeString("terrain");
    return wire.mBuffer;
}

template <class Host>
struct BasicWorldDriverTest : ::testing::Test {
    fake::ScopedFakeContext ctx;
    Host                    platform{ctx.host()};
    WorldDriver             driver{platform};

    void SetUp() override {
        fake::setAllCapabilitiesAvailable(ctx, true);
        game::StoragePaths paths;
        paths.worldsRoot = "worlds";
        fake::setStoragePaths(ctx, paths);
        auto session            = game::client::sessionState(ctx);
        session.clientAvailable = true;
        session.leaveDone       = true;
        fake::setSessionState(ctx, session);
    }

    void join(Mode mode = Mode::SameProtocol) {
        ReplayArchiveContext archive;
        archive.filePath                 = "replay.zip";
        archive.compatibilityReport.mode = mode;
        archive.usingPersistentChunks    = mode == Mode::Upgrade;
        ASSERT_TRUE(driver.onArchiveOpened(archive));
        ASSERT_TRUE(driver.enterReplayWorld({}));
        EXPECT_TRUE(driver.worldState().transitioning);
        EXPECT_FALSE(driver.beginClientTick());
        auto const request = fake::replayState(ctx).launchRequest;
        ASSERT_TRUE(request);
        // WorldSync owns the archive; a pack-free native launch gets no archive path.
        EXPECT_TRUE(request->replayFilePath.empty());
        EXPECT_FALSE(request->enableServerResourcePacks);
        EXPECT_EQ(driver.sync().serverResourcePackStatus(), ServerResourcePackStatus::None);
        EXPECT_EQ(request->usePersistentChunks, archive.usingPersistentChunks);
        auto session = game::client::sessionState(ctx);
        ++session.guard.sessionId;
        session.inWorld         = true;
        session.leaveDone       = false;
        session.worldReady      = true;
        session.networkReady    = true;
        session.playerAvailable = true;
        session.gameType        = 6;
        session.screenName      = "hud_screen";
        session.screenOpen      = false;
        session.scheduledPopCount = 0;
        session.levelId         = request->levelId;
        session.worldName       = request->worldName;
        fake::setSessionState(ctx, session);
        fake::setLaunchWorldStatus(ctx, {game::NativeProgress::Ready, session.levelId, {}});
        driver.tickWorldLifecycle(0.25f);
        EXPECT_FALSE(driver.hasJoinedReplayWorld());
        driver.tickWorldLifecycle(0.25f);
        ASSERT_TRUE(driver.hasJoinedReplayWorld());
    }

    void spawnRemotePlayer() {
        protocol::MinimalAddPlayerSpec player{};
        player.uuid      = {1, 2, 3, 4};
        player.name      = "Alice";
        player.runtimeId = 5001;
        player.uniqueId  = 5001;
        driver.injectGamePacket(ids::AddPlayer, protocol::encodeMinimalAddPlayer(player));
        driver.streamer().pumpOnGameThread();
    }

    void setTopScreen(std::string name, bool open, int pops = 0) {
        auto session              = game::client::sessionState(ctx);
        session.screenName        = std::move(name);
        session.screenOpen        = open;
        session.scheduledPopCount = pops;
        fake::setSessionState(ctx, session);
    }

    void makeColumnReady() {
        auto inputs = fake::recordingInputs(ctx);
        inputs.columns.try_emplace(game::ColumnKey{0, 0});
        fake::setRecordingInputs(ctx, inputs);
    }

    void queueUpdates() {
        driver.applyPersistentBlockUpdates({
            0,
            {{1, 2, 3, 0, "stone"}, {4, 5, 6, 1, "water"}}
        });
        driver.applyPersistentItemUpdate({42, 73, format::PersistentItemSlotKind::Offhand, true, "tool"});
    }
};

using WorldDriverTest = BasicWorldDriverTest<game::IPlatformHost&>;

TEST_F(WorldDriverTest, DerivesProviderCapabilitiesFromTheCurrentSnapshot) {
    game::CapabilitySnapshot caps{};
    fake::setCapabilities(ctx, caps);
    auto const none = driver.capabilities();
    EXPECT_FALSE(none.supportsLiveWorld);
    EXPECT_FALSE(none.supportsSeekFreeze);
    EXPECT_FALSE(none.supportsDimensionChange);
    EXPECT_FALSE(none.supportsPersistentChunks);
    EXPECT_FALSE(none.supportsResourcePacks);
    EXPECT_FALSE(none.supportsMemoryAudio);
    EXPECT_FALSE(none.supportsScreenPreview);
    EXPECT_FALSE(none.supportsBlockRaycast);
    EXPECT_FALSE(none.supportsAsyncWorldReload);
    EXPECT_FALSE(none.supportsCameraRoll);
    EXPECT_FALSE(none.supportsHideParticles);
    EXPECT_FALSE(none.supportsSolidSky);
    EXPECT_TRUE(none.supportsModData); // The channel registry belongs to the core.

    caps.worldLaunch.available   = true;
    caps.cameraRoll.available    = true;
    caps.memoryAudio.available   = true;
    caps.screenPreview.available = true;
    fake::setCapabilities(ctx, caps);
    auto const selected = driver.capabilities();
    EXPECT_TRUE(selected.supportsLiveWorld);
    EXPECT_TRUE(selected.supportsAsyncWorldReload);
    EXPECT_TRUE(selected.supportsCameraRoll);
    EXPECT_TRUE(selected.supportsMemoryAudio);
    EXPECT_TRUE(selected.supportsScreenPreview);
    EXPECT_FALSE(selected.supportsSeekFreeze);
    EXPECT_FALSE(selected.supportsDimensionChange);
    EXPECT_FALSE(selected.supportsResourcePacks);
    EXPECT_FALSE(selected.supportsBlockRaycast);
    EXPECT_FALSE(selected.supportsHideParticles);
    EXPECT_FALSE(selected.supportsSolidSky);

    caps                           = {};
    caps.seekFreeze.available      = true;
    caps.dimensionChange.available = true;
    caps.resourcePacks.available   = true;
    caps.blockRaycast.available    = true;
    caps.hideParticles.available   = true;
    caps.solidSky.available        = true;
    fake::setCapabilities(ctx, caps);
    auto const remaining = driver.capabilities();
    EXPECT_TRUE(remaining.supportsSeekFreeze);
    EXPECT_TRUE(remaining.supportsDimensionChange);
    EXPECT_TRUE(remaining.supportsResourcePacks);
    EXPECT_TRUE(remaining.supportsBlockRaycast);
    EXPECT_TRUE(remaining.supportsHideParticles);
    EXPECT_TRUE(remaining.supportsSolidSky);
    EXPECT_FALSE(remaining.supportsLiveWorld);
    EXPECT_FALSE(remaining.supportsAsyncWorldReload);
    EXPECT_FALSE(remaining.supportsCameraRoll);
    EXPECT_FALSE(remaining.supportsMemoryAudio);
    EXPECT_FALSE(remaining.supportsScreenPreview);
}

TEST_F(WorldDriverTest, TracksSolidSkyAndHideParticlesBitsIndependently) {
    game::CapabilitySnapshot caps{};
    for (bool solidSky : {true, false, true}) {
        caps.solidSky.available      = solidSky;
        caps.hideParticles.available = !solidSky;
        fake::setCapabilities(ctx, caps);

        auto const bits   = game::client::capabilityBits(ctx);
        auto const replay = driver.capabilities();
        EXPECT_EQ(bits.has(game::CapBit::SolidSky), solidSky);
        EXPECT_EQ(bits.has(game::CapBit::HideParticles), !solidSky);
        EXPECT_EQ(replay.supportsSolidSky, solidSky);
        EXPECT_EQ(replay.supportsHideParticles, !solidSky);
    }
}

TEST_F(WorldDriverTest, PersistentReplayRequiresWireCodecAndBothUpdateProviders) {
    game::CapabilitySnapshot caps{};
    caps.persistentChunks.available = true;
    caps.packetReplay.available     = true;
    caps.packetCodec.available      = true;
    caps.persistentBlocks.available = true;
    caps.persistentItems.available  = true;
    fake::setCapabilities(ctx, caps);
    EXPECT_TRUE(driver.capabilities().supportsPersistentChunks);
    for (auto* field : {&caps.persistentChunks, &caps.packetReplay, &caps.packetCodec, &caps.persistentBlocks, &caps.persistentItems}) {
        field->available = false;
        fake::setCapabilities(ctx, caps);
        EXPECT_FALSE(driver.capabilities().supportsPersistentChunks);
        field->available = true;
    }
}

TEST_F(WorldDriverTest, ArchiveLaunchSettlesBeforeJoiningAndStopReleasesSimulation) {
    EXPECT_FALSE(driver.worldState().active);
    join();
    auto const world = driver.worldState();
    EXPECT_TRUE(world.joined);
    EXPECT_TRUE(world.ready);
    EXPECT_FALSE(world.transitioning);
    driver.setSimulationPaused(true);
    driver.setSimulationTimeScale(0.5f);
    driver.endClientTick(true);
    driver.requestStop();
    auto const state = fake::replayState(ctx);
    EXPECT_FALSE(state.simulation.paused);
    EXPECT_FALSE(state.simulation.levelPaused);
    EXPECT_FLOAT_EQ(state.simulation.timeScale, 1.0f);
    EXPECT_FALSE(driver.streamer().hasActiveStream());
    EXPECT_FALSE(driver.worldState().ready);
    EXPECT_EQ(driver.sync().phase(), WorldSync::Phase::Leaving);
}

TEST_F(WorldDriverTest, DeliversConfigurationSnapshotAndTimelineInOrderAndControlsFreeze) {
    join();
    ASSERT_TRUE(driver.beginClientTick());
    format::PlaybackSnapshotContext const snapshot{};
    ASSERT_EQ(driver.prepareSnapshot(0, snapshot), SnapshotPrepareResult::Ready);
    format::SerializedPacket const config[] = {
        {ids::DimensionDataPacket, "dimensions"}
    };
    format::SerializedPacket const packets[] = {
        {ids::SetTime, "snapshot"}
    };
    driver.injectConfigurationPackets(config);
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Completed);
    driver.injectSnapshotPackets(snapshot, packets);
    driver.injectGamePacket(ids::SetTime, "timeline");
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::HoldsReplay);
    EXPECT_TRUE(driver.chunkInjectionHoldsReplay());
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Completed);
    EXPECT_TRUE(driver.isReplaySettled());
    auto const sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 3u);
    EXPECT_EQ(sent[0].packetId, ids::DimensionDataPacket);
    EXPECT_EQ(sent[0].payload, "dimensions");
    EXPECT_EQ(sent[1].payload, "snapshot");
    EXPECT_EQ(sent[2].payload, "timeline");
    driver.endClientTick(true);
    EXPECT_TRUE(fake::replayState(ctx).simulation.levelPaused);
    ASSERT_TRUE(driver.beginClientTick());
    driver.endClientTick(false);
    EXPECT_FALSE(fake::replayState(ctx).simulation.levelPaused);
}

TEST_F(WorldDriverTest, NonSpectatorReleasesLevelPauseAndSubTickSuppressionWhilePaused) {
    join();
    driver.onPausedChanged(true);
    driver.endClientTick(true);
    auto state = fake::replayState(ctx).simulation;
    EXPECT_TRUE(state.levelPaused);
    EXPECT_TRUE(state.suppressServerSubTick);

    auto session            = game::client::sessionState(ctx);
    session.gameType        = 1;
    session.playerAvailable = true;
    fake::setSessionState(ctx, session);
    driver.endClientTick(true);
    state = fake::replayState(ctx).simulation;
    EXPECT_FALSE(state.levelPaused);
    EXPECT_FALSE(state.suppressServerSubTick);

    session.gameType = 6;
    fake::setSessionState(ctx, session);
    driver.endClientTick(true);
    state = fake::replayState(ctx).simulation;
    EXPECT_TRUE(state.levelPaused);
    EXPECT_TRUE(state.suppressServerSubTick);
}

TEST_F(WorldDriverTest, RecorderSlotRequiresAcceptedInventorySelectionAndSurvivesForwardSeek) {
    join();
    auto& stream = driver.streamer();
    driver.injectGamePacket(48, std::string{3, 0, 1});
    EXPECT_FALSE(stream.recordedHotbarSlot());
    stream.pumpOnGameThread();
    ASSERT_EQ(stream.recordedHotbarSlot(), 3);

    for (std::string const& invalid : {
             std::string{},
             std::string{4, 0},
             std::string{4, 0, 1, 0},
             std::string{9, 0, 1},
             std::string{char(0xff), 0, 1},
             std::string{4, 119, 1},
             std::string{4, 0, 0},
             std::string{4, 0, 2}
    }) {
        ASSERT_TRUE(stream.injectGamePacket(48, invalid));
        stream.pumpOnGameThread();
        EXPECT_EQ(stream.recordedHotbarSlot(), 3);
    }
    ASSERT_TRUE(stream.injectGamePacket(50, std::string{5, 0, 1}));
    stream.pumpOnGameThread();
    EXPECT_EQ(stream.recordedHotbarSlot(), 3);
    fake::failNextReplayCall(ctx, "applyPacket");
    auto rejected = stream.injectGamePacket(48, std::string{7, 0, 1});
    ASSERT_TRUE(rejected);
    stream.pumpOnGameThread();
    EXPECT_EQ(stream.packetTicketState(*rejected), PacketStreamer::PacketTicketState::Rejected);
    EXPECT_EQ(stream.recordedHotbarSlot(), 3);

    driver.onSeekRequested(10, false, false);
    driver.setBulkSeekMode(true);
    driver.injectGamePacket(48, std::string{8, 0, 1});
    EXPECT_EQ(stream.recordedHotbarSlot(), 3);
    stream.pumpOnGameThread();
    driver.setBulkSeekMode(false);
    driver.onSeekFinished(10, false);
    EXPECT_EQ(stream.recordedHotbarSlot(), 8);
}

TEST_F(WorldDriverTest, RecorderSlotResetsOnSnapshotReentryAndRejectsLateDelivery) {
    join();
    auto&                          stream    = driver.streamer();
    format::SerializedPacket const packets[] = {
        {48, std::string{0, 0, 1}}
    };
    driver.injectSnapshotPackets({}, packets);
    EXPECT_FALSE(stream.recordedHotbarSlot());
    stream.pumpOnGameThread();
    EXPECT_EQ(stream.recordedHotbarSlot(), 0);

    driver.injectGamePacket(48, std::string{4, 0, 1});
    stream.dispatchInjectBatch();
    ASSERT_TRUE(stream.hasInFlight());
    driver.beginSnapshot(1, {});
    EXPECT_FALSE(stream.recordedHotbarSlot());
    driver.injectGamePacket(48, std::string{6, 0, 1});
    driver.endSnapshot(1);
    ASSERT_TRUE(fake::runNextTask(ctx));
    EXPECT_FALSE(stream.recordedHotbarSlot());
    stream.pumpOnGameThread();
    EXPECT_EQ(stream.recordedHotbarSlot(), 6);
    driver.injectGamePacket(48, std::string{5, 0, 1});
    stream.dispatchInjectBatch();
    stream.clearAcceptedNativeEntities();
    ASSERT_TRUE(fake::runNextTask(ctx));
    EXPECT_FALSE(stream.recordedHotbarSlot());
    driver.injectGamePacket(48, std::string{1, 0, 1});
    stream.pumpOnGameThread();
    EXPECT_EQ(stream.recordedHotbarSlot(), 1);
    stream.resetDimensionScopedState(0);
    EXPECT_FALSE(stream.recordedHotbarSlot());
    driver.injectGamePacket(48, std::string{2, 0, 1});
    stream.pumpOnGameThread();
    EXPECT_EQ(stream.recordedHotbarSlot(), 2);
    driver.requestStop();
    EXPECT_FALSE(stream.recordedHotbarSlot());
}

TEST_F(WorldDriverTest, RecorderSlotFollowsOnlyTheRecorderHudAndRefreshesCopiedPresentations) {
    join();
    driver.syncNativeFollowPresentation(protocol::kRecordedPlayerUniqueId, true, true, false);
    auto const before = driver.presentation();
    EXPECT_FALSE(before.observer.recordedHotbarSlot);
    driver.injectGamePacket(48, std::string{3, 0, 1});
    driver.streamer().pumpOnGameThread();
    ASSERT_TRUE(game::isOk(driver.present(driver.sync().activeGuard(), before)));
    EXPECT_EQ(fake::replayState(ctx).view.observer.recordedHotbarSlot, 3);
    driver.setThirdPerson(true);
    EXPECT_FALSE(driver.presentation().observer.recordedHotbarSlot);
    driver.syncNativeFollowPresentation(42, true, false, false);
    EXPECT_FALSE(driver.presentation().observer.recordedHotbarSlot);
    driver.syncNativeFollowPresentation(protocol::kRecordedPlayerUniqueId, true, true, false);
    EXPECT_EQ(driver.presentation().observer.recordedHotbarSlot, 3);
    driver.syncNativeFollowPresentation({}, false, false, false);
    EXPECT_FALSE(fake::replayState(ctx).view.observer.recordedHotbarSlot);
}

TEST(RecorderHotbarOverrideTest, RestoresOnlyItsOwnSelectionAndSkipsRedundantWrites) {
    core::replay::RecorderHotbarOverride selection;
    int                          live = 1;
    std::vector<int>             writes;
    auto                         select = [&](int slot) {
        writes.push_back(slot);
        live = slot;
        return true;
    };
    EXPECT_TRUE(selection.sync(live, 3, select));
    EXPECT_TRUE(selection.sync(live, 3, select));
    EXPECT_TRUE(selection.sync(live, 7, select));
    EXPECT_TRUE(selection.sync(live, std::nullopt, select));
    EXPECT_EQ(writes, (std::vector<int>{3, 7, 1}));
    EXPECT_TRUE(selection.sync(live, 3, select));
    live = 5;
    EXPECT_TRUE(selection.sync(live, 3, select));
    EXPECT_TRUE(selection.sync(live, std::nullopt, select));
    EXPECT_EQ(live, 5);
    EXPECT_TRUE(selection.sync(live, 3, select));
    live = 8;
    EXPECT_TRUE(selection.sync(live, std::nullopt, select));
    EXPECT_EQ(live, 8);
    EXPECT_FALSE(selection.sync(live, 0, [](int) { return false; }));
    EXPECT_TRUE(selection.sync(live, std::nullopt, select));
    EXPECT_EQ(live, 8);
}

TEST_F(WorldDriverTest, NativeInjectionHoldsTheReaderUntilDrainedAndFlushesAtLanding) {
    join();
    makeColumnReady();
    format::SerializedPacket const packets[] = {{ids::FullChunkData, levelChunk()}};
    driver.injectSnapshotPackets({}, packets);
    EXPECT_TRUE(driver.chunkInjectionHoldsReplay());
    EXPECT_TRUE(driver.worldState().readerBoundaryPending);
    EXPECT_EQ(driver.drainPendingInjection(WorldSync::Clock::now(), true), Drain::HoldsReplay);
    EXPECT_TRUE(fake::actions(ctx).levelChunks.empty());
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, true), Drain::Completed);
    EXPECT_EQ(fake::actions(ctx).levelChunks, std::vector<std::string>{levelChunk()});
    EXPECT_FALSE(driver.chunkInjectionHoldsReplay());
    fake::clearTrace(ctx);
    driver.setBulkSeekMode(true);
    driver.injectGamePacket(ids::FullChunkData, levelChunk());
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Completed);
    EXPECT_TRUE(fake::actions(ctx).dirty.empty());
    EXPECT_EQ(fake::replayState(ctx).leases.size(), 1u);
    EXPECT_TRUE(driver.flushSeekLandingChunks());
    EXPECT_EQ(fake::actions(ctx).dirty.size(), 1u);
    EXPECT_TRUE(fake::replayState(ctx).leases.empty());
    EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
}

TEST_F(WorldDriverTest, SnapshotAppliesColumnBeforeDependentSection) {
    join();
    makeColumnReady();
    auto const section = buildSubChunkWirePacket({});
    format::SerializedPacket const packets[] = {
        {ids::SubChunkPacket, section},
        {ids::FullChunkData, levelChunk()}
    };
    driver.injectSnapshotPackets({}, packets);
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::CompletedYieldOneTick);
    auto const actions = fake::actions(ctx);
    EXPECT_EQ(actions.levelChunks, std::vector<std::string>{levelChunk()});
    EXPECT_EQ(actions.subChunks, std::vector<std::string>{section});
    auto const calls = fake::traceSnapshot(ctx);
    EXPECT_TRUE(std::ranges::find(calls, "applyLevelChunk") < std::ranges::find(calls, "applySubChunk"));
    EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
}

TEST_F(WorldDriverTest, MissingNativeInjectionUsesOnlyWireDelivery) {
    auto caps                     = game::client::capabilities(ctx);
    caps.chunkInjection.available = false;
    fake::setCapabilities(ctx, caps);
    join();
    fake::clearTrace(ctx);
    driver.injectGamePacket(ids::FullChunkData, levelChunk());
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Completed);
    EXPECT_FALSE(driver.chunkInjectionHoldsReplay());
    EXPECT_TRUE(driver.flushSeekLandingChunks());
    auto const sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent.front().packetId, ids::FullChunkData);
    EXPECT_EQ(sent.front().payload, levelChunk());
    EXPECT_TRUE(fake::actions(ctx).levelChunks.empty());
    EXPECT_TRUE(fake::actions(ctx).subChunks.empty());
}

TEST_F(WorldDriverTest, PersistentUpdatesWaitForTerrainAndFlushOnce) {
    join(Mode::Upgrade);
    format::SerializedPacket const packets[] = {{ids::FullChunkData, levelChunk()}};
    driver.injectSnapshotPackets({}, packets);
    queueUpdates();
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::HoldsReplay);
    EXPECT_TRUE(fake::tracePersistentBlocks(ctx).empty());
    EXPECT_TRUE(fake::tracePersistentItems(ctx).empty());
    makeColumnReady();
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::CompletedYieldOneTick);
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Idle);
    auto const blocks = fake::tracePersistentBlocks(ctx);
    auto const items  = fake::tracePersistentItems(ctx);
    ASSERT_EQ(blocks.size(), 2u);
    EXPECT_EQ(blocks[0].blockNbt, "stone");
    EXPECT_EQ(blocks[1].blockNbt, "water");
    EXPECT_EQ(blocks[1].layer, 1u);
    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items.front().actorRuntimeId, 73u);
    EXPECT_EQ(items.front().slot, format::PersistentItemSlotKind::Offhand);
    EXPECT_EQ(items.front().itemNbt, "tool");
    EXPECT_TRUE(driver.isReplaySettled());
}

TEST_F(WorldDriverTest, ReapplyBlockOverridesRetriesDeferredWithoutDropping) {
    join(Mode::Upgrade);
    auto const dim = game::client::sessionState(ctx).guard.dimensionId;
    model::BlockOverrideSet overrides;
    overrides.set({dim, 1, 64, 2, 0u, "minecraft:air", std::nullopt});
    overrides.set({dim, 33, 64, 2, 0u, "minecraft:stone", std::nullopt});
    overrides.set({dim + 1, 5, 64, 2, 0u, "minecraft:dirt", std::nullopt});
    driver.setBlockOverrides(overrides);

    constexpr char primitive[] = "applyPersistentBlockUpdates";
    auto attempts = [&] { return std::ranges::count(fake::traceSnapshot(ctx), primitive); };
    auto drops    = [&] {
        format::ReplayCompatibilityReport report{};
        driver.mergeCompatibilityStats(report);
        return report.droppedBlocks;
    };
    constexpr char appliedTag[]   = "Applied 2 persistent block override(s)";
    constexpr char failedPrefix[] = "applyPersistentBlockUpdates:";
    auto countLogs = [&](std::size_t start, char const* needle) {
        auto const  logs  = fake::logMessages(ctx);
        std::size_t count = 0;
        for (std::size_t i = start; i < logs.size(); ++i) {
            if (logs[i].find(needle) != std::string::npos) ++count;
        }
        return count;
    };
    auto const before = fake::logMessages(ctx).size();
    fake::failNextCall(ctx, primitive, game::ErrorCode::Unavailable, "chunk unloaded");
    driver.reapplyBlockOverrides();
    ASSERT_EQ(attempts(), 1);
    EXPECT_TRUE(fake::tracePersistentBlocks(ctx).empty());
    EXPECT_EQ(drops(), 0u);
    EXPECT_EQ(countLogs(before, appliedTag), 0u);
    EXPECT_EQ(countLogs(before, failedPrefix), 0u);
    EXPECT_EQ(fake::logMessages(ctx).size(), before);
    EXPECT_FALSE(driver.shouldInterruptCurrentTick());

    // Each drain flushes persistent operations once. Retry the same revision after 30 skipped flushes.
    for (int i = 0; i < 30; ++i) {
        ASSERT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Idle);
    }
    EXPECT_EQ(attempts(), 1);
    ASSERT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Idle);
    ASSERT_EQ(attempts(), 2);
    auto const blocks = fake::tracePersistentBlocks(ctx);
    ASSERT_EQ(blocks.size(), 2u);
    EXPECT_EQ(blocks[0].x, 1);
    EXPECT_EQ(blocks[1].x, 33);
    EXPECT_EQ(countLogs(before, appliedTag), 1u);
    EXPECT_EQ(countLogs(before, failedPrefix), 0u);
    EXPECT_EQ(fake::logMessages(ctx).size(), before + 1);
    for (int i = 0; i < 31; ++i) driver.reapplyBlockOverrides();
    EXPECT_EQ(attempts(), 2);

    overrides.set({dim, 33, 64, 2, 0u, "minecraft:dirt", std::nullopt});
    driver.setBlockOverrides(overrides);
    auto const beforeSecondUnavailable = fake::logMessages(ctx).size();
    fake::failNextCall(ctx, primitive, game::ErrorCode::Unavailable, "chunk unloaded");
    driver.reapplyBlockOverrides();
    ASSERT_EQ(attempts(), 3);
    EXPECT_EQ(drops(), 0u);
    EXPECT_EQ(countLogs(beforeSecondUnavailable, appliedTag), 0u);
    EXPECT_EQ(countLogs(beforeSecondUnavailable, failedPrefix), 0u);
    EXPECT_EQ(fake::logMessages(ctx).size(), beforeSecondUnavailable);
    auto const beforeForcedOk = fake::logMessages(ctx).size();
    driver.reapplyBlockOverrides(true);
    ASSERT_EQ(fake::tracePersistentBlocks(ctx).size(), 4u);
    EXPECT_EQ(countLogs(beforeForcedOk, appliedTag), 1u);
    EXPECT_EQ(countLogs(beforeForcedOk, failedPrefix), 0u);
    EXPECT_EQ(fake::logMessages(ctx).size(), beforeForcedOk + 1);
    driver.reapplyBlockOverrides();
    EXPECT_EQ(attempts(), 4);

    auto const beforeFailed = fake::logMessages(ctx).size();
    fake::failNextCall(ctx, primitive, game::ErrorCode::Failed, "block write failed");
    driver.reapplyBlockOverrides(true);
    EXPECT_EQ(attempts(), 5);
    EXPECT_EQ(drops(), 2u); // Only the two entries in the active dimension were submitted.
    auto const logs = fake::logMessages(ctx);
    EXPECT_EQ(countLogs(beforeFailed, appliedTag), 0u);
    EXPECT_EQ(countLogs(beforeFailed, failedPrefix), 1u);
    EXPECT_EQ(countLogs(before, appliedTag), 2u);
    ASSERT_EQ(logs.size(), beforeFailed + 2);
    EXPECT_NE(logs[beforeFailed].find("applyPersistentBlockUpdates: block write failed"), std::string::npos);
    EXPECT_NE(logs.back().find("Persistent block override revision "), std::string::npos);
    EXPECT_NE(logs.back().find(" exhausted in dimension " + std::to_string(dim) + " after 0 retries"), std::string::npos);
}

TEST_F(WorldDriverTest, StaleSessionDropsQueuedUpdatesWithoutRetryingInReplacementWorld) {
    join(Mode::Upgrade);
    queueUpdates();
    ASSERT_FALSE(driver.isReplaySettled());
    fake::advanceWorldGuard(ctx, 0);
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Completed);
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Idle);
    EXPECT_TRUE(fake::tracePersistentBlocks(ctx).empty());
    EXPECT_TRUE(fake::tracePersistentItems(ctx).empty());
    format::ReplayCompatibilityReport report;
    driver.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedBlocks, 2u);
    EXPECT_EQ(report.droppedItems, 1u);
}

TEST_F(WorldDriverTest, ClientCameraCaptureNeverFallsBackToTheLivePose) {
    join();
    auto inputs = fake::recordingInputs(ctx);
    inputs.playerPose = game::PlayerPose{1, 72, 3, 45, -15, 80, true, true, true, true};
    fake::setRecordingInputs(ctx, inputs);
    auto const live = driver.readLivePose();
    ASSERT_TRUE(live.valid);
    EXPECT_TRUE(live.isComplete());
    EXPECT_FLOAT_EQ(live.x, 1.0f);
    EXPECT_FLOAT_EQ(live.y, 72.0f);
    EXPECT_FLOAT_EQ(live.z, 3.0f);
    EXPECT_FLOAT_EQ(live.yaw, 45.0f);
    EXPECT_FLOAT_EQ(live.pitch, -15.0f);
    EXPECT_FLOAT_EQ(live.fov, 80.0f);
    EXPECT_FALSE(driver.captureClientCamera());

    fake::setClientCameraCapture(
        ctx,
        {
            {11, 12, 13},
            90,
            25,
            -5,
            65,
            true
    }
    );
    auto const camera = driver.captureClientCamera();
    ASSERT_TRUE(camera);
    EXPECT_EQ(camera->toRenderState(), (keyframe::CameraRenderState{11, 12, 13, 90, 25, -5, 65}));
    EXPECT_FLOAT_EQ(driver.readLivePose().x, live.x);
}

TEST_F(WorldDriverTest, ObserverFollowAndRayClippingUseTheActiveWorld) {
    join();
    driver.setObserverPose({2, 3, 4, 30, 20, 10, 60});
    auto const observer = fake::replayState(ctx).view.camera.pose;
    ASSERT_TRUE(observer);
    EXPECT_FLOAT_EQ(observer->position.x, 2.0f);
    EXPECT_FLOAT_EQ(observer->yaw, 30.0f);
    driver.moveExportObserver({8, 9, 10, 60, 40, 20, 75});
    driver.setThirdPerson(true);
    driver.setHudHidden(true);
    driver.syncNativeFollowPresentation(42, true, false, true);
    auto const view = fake::replayState(ctx).view;
    ASSERT_TRUE(view.camera.pose);
    EXPECT_FLOAT_EQ(view.camera.pose->position.x, 8.0f);
    EXPECT_TRUE(view.camera.thirdPerson);
    EXPECT_TRUE(fake::forceHideHud(ctx));
    EXPECT_TRUE(view.observer.followActive);
    EXPECT_EQ(view.observer.subjectActorId, 42);
    EXPECT_FALSE(view.observer.followingRecorder);
    EXPECT_EQ(view.camera.mode, game::CameraMode::FollowThirdPerson);
    fake::setNextBlockPickResult(ctx, {.hit = true, .hitPos = {3, 0, 0}});
    auto const clipped = driver.clipCameraRay({}, {10, 0, 0});
    EXPECT_TRUE(clipped.x > 0.0f && clipped.x < 4.0f);
    EXPECT_FLOAT_EQ(driver.clipCameraRay({}, {10, 0, 0}).x, 10.0f);
    driver.requestStop();
    EXPECT_FALSE(fake::forceHideHud(ctx));
    EXPECT_FALSE(fake::replayState(ctx).view.observer.followActive);
}

TEST_F(WorldDriverTest, FirstPersonFollowHidesSubjectBeforeRuntimeIdIsKnown) {
    join();
    driver.syncNativeFollowPresentation(-42, true, false, false);
    auto const view = fake::replayState(ctx).view;
    ASSERT_EQ(view.observer.subjectActorId, -42);
    ASSERT_EQ(view.observer.followedRuntimeId, 0u);
    EXPECT_TRUE(view.visibility.hideSubject);

    driver.setThirdPerson(true);
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.hideSubject);
    driver.setThirdPerson(false);
    EXPECT_TRUE(fake::replayState(ctx).view.visibility.hideSubject);
    driver.syncNativeFollowPresentation(-42, false, false, false);
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.hideSubject);
}

TEST_F(WorldDriverTest, FirstPersonFollowRequiresValidSubjectAndHidingCapability) {
    join();
    driver.syncNativeFollowPresentation({}, true, false, false);
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.hideSubject);
    driver.syncNativeFollowPresentation(0, true, false, false);
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.hideSubject);
    driver.syncNativeFollowPresentation(-1, true, false, false);
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.hideSubject);

    driver.syncNativeFollowPresentation(42, true, false, false);
    ASSERT_TRUE(fake::replayState(ctx).view.visibility.hideSubject);
    auto caps                    = game::client::capabilities(ctx);
    caps.subjectHidden.available = false;
    fake::setCapabilities(ctx, caps);
    driver.syncNativeFollowPresentation(42, true, false, false);
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.hideSubject);
}

TEST(SubjectHandPassTest, MatchesOnlyTheSameWorldSubjectAndVisibleFirstPersonRequest) {
    game::WorldGuard const guard{1, 2, 3};
    game::Presentation     view;
    view.observer     = {-42, 7, true, true, true, true, std::nullopt};
    auto const failed = core::replay::subjectHandPass(view, guard);
    ASSERT_TRUE(failed.has_value());
    EXPECT_TRUE(failed == core::replay::subjectHandPass(view, guard));
    EXPECT_FALSE(failed == core::replay::subjectHandPass(view, {1, 2, 4}));
    EXPECT_FALSE(failed == core::replay::subjectHandPass(view, {1, 3, 3}));
    EXPECT_FALSE(failed == core::replay::subjectHandPass(view, {2, 2, 3}));

    auto next                    = view;
    next.observer.subjectActorId = -43;
    EXPECT_FALSE(failed == core::replay::subjectHandPass(next, guard));
    next                            = view;
    next.observer.followedRuntimeId = 8;
    EXPECT_FALSE(failed == core::replay::subjectHandPass(next, guard));
    for (auto flag :
         {&game::ObserverState::followingRecorder, &game::ObserverState::mirrorSkin, &game::ObserverState::mirrorHud}) {
        next                = view;
        next.observer.*flag = false;
        EXPECT_FALSE(failed == core::replay::subjectHandPass(next, guard));
    }
    next                    = view;
    next.camera.thirdPerson = true;
    EXPECT_FALSE(core::replay::subjectHandPass(next, guard).has_value());
    next                                    = view;
    next.visibility.firstPersonHandsVisible = false;
    EXPECT_FALSE(core::replay::subjectHandPass(next, guard).has_value());
    next                       = view;
    next.observer.followActive = false;
    EXPECT_FALSE(core::replay::subjectHandPass(next, guard).has_value());
}

// FakeGame's failNextCall uses the call name as the error primitive. Inject a specific native
// primitive here and leave all successful presentation handling to the existing fake.
struct FollowHost final : game::IPlatformHost, game::ICameraPresentationCap {
    explicit FollowHost(game::IPlatformHost& target) : base(target) {}

    game::IPlatformHost&            base;
    std::optional<game::Error>      failure;
    std::vector<game::Presentation> attempts;
    bool                            cancelServerSubmit{};
    bool                            holdServerMoves{};
    std::vector<model::Vec3>        serverTargets;
    std::vector<std::function<void(game::Status)>> completions;

    game::Status applyPresentation(game::WorldGuard guard, game::Presentation const& value) override {
        attempts.push_back(value);
        if (auto error = std::exchange(failure, std::nullopt)) return *error;
        return base.camera().applyPresentation(guard, value);
    }

    game::Context&                 context() noexcept override { return base.context(); }
    game::Context const&           context() const noexcept override { return std::as_const(base).context(); }
    game::ISystemCap&              system() noexcept override { return base.system(); }
    game::IClientSessionCap&       clientSession() noexcept override { return base.clientSession(); }
    game::IWorldSessionCap&        worldSession() noexcept override { return base.worldSession(); }
    game::IClientPacketCap&        clientPackets() noexcept override { return base.clientPackets(); }
    game::IWorldPacketCap&         worldPackets() noexcept override { return base.worldPackets(); }
    game::IActorAccessCap&         actors() noexcept override { return base.actors(); }
    game::ITerrainAccessCap&       terrain() noexcept override { return base.terrain(); }
    game::IPersistentWorldCap&     persistentWorld() noexcept override { return base.persistentWorld(); }
    game::ICameraPresentationCap&  camera() noexcept override { return *this; }
    game::IRenderCap&              render() noexcept override { return base.render(); }
    game::IAudioCap&               audio() noexcept override { return base.audio(); }
    game::Result<game::PlayerPose> readPlayerPose(game::WorldGuard g) override {
        return base.camera().readPlayerPose(g);
    }
    game::Result<game::RenderedCamera> readRenderedCamera(game::WorldGuard g) override {
        return base.camera().readRenderedCamera(g);
    }
    game::Result<float> readRenderedFov(game::WorldGuard g, uint64_t frame) override {
        return base.camera().readRenderedFov(g, frame);
    }
    game::Status setObserverFeet(game::WorldGuard g, model::Vec3 feet, float yaw, float pitch) override {
        return base.camera().setObserverFeet(g, feet, yaw, pitch);
    }
    game::Result<game::Ticket> setServerObserverFeet(
        game::WorldGuard                  g,
        model::Vec3                       feet,
        float                             yaw,
        float                             pitch,
        std::function<void(game::Status)> done
    ) override {
        serverTargets.push_back(feet);
        if (cancelServerSubmit) return game::makeError(game::ErrorCode::Cancelled, {}, "setServerObserverFeet", {});
        if (holdServerMoves) {
            completions.push_back(std::move(done));
            return game::Ticket{g.generation, completions.size()};
        }
        return base.camera().setServerObserverFeet(g, feet, yaw, pitch, std::move(done));
    }
    game::Status resetMovementCorrection(game::WorldGuard g) override {
        return base.camera().resetMovementCorrection(g);
    }
    game::Status setInputAuthority(game::InputAuthorityState const& state) override {
        return base.camera().setInputAuthority(state);
    }
    game::Status clearParticles(game::WorldGuard g) override { return base.camera().clearParticles(g); }
};

using FollowPreviewTest = BasicWorldDriverTest<FollowHost>;

TEST_F(FollowPreviewTest, PresentationRetryDisablesOnlyTheUnavailableFeature) {
    join();
    auto const bits = game::client::capabilityBits(ctx);
    ASSERT_TRUE(bits.has(game::CapBit::ObserverSkinHud));
    ASSERT_TRUE(bits.has(game::CapBit::FirstPersonHands));
    driver.syncNativeFollowPresentation(protocol::kRecordedPlayerUniqueId, true, true, false);
    auto const full = driver.presentation();
    ASSERT_TRUE(full.observer.mirrorSkin && full.observer.mirrorHud && full.visibility.firstPersonHandsVisible);
    for (std::string const primitive : {"observerSkinHud", "firstPersonHands"}) {
        platform.attempts.clear();
        platform.failure = game::makeError(game::ErrorCode::Unavailable, {}, primitive, "preview failed");
        ASSERT_TRUE(game::isOk(driver.present(driver.sync().activeGuard(), full)));
        ASSERT_EQ(platform.attempts.size(), 2u);
        auto const& retry = platform.attempts.back();
        EXPECT_EQ(retry.observer.mirrorSkin, primitive == "firstPersonHands");
        EXPECT_EQ(retry.observer.mirrorHud, primitive == "firstPersonHands");
        EXPECT_EQ(retry.visibility.firstPersonHandsVisible, primitive == "observerSkinHud");
    }
}

TEST_F(FollowPreviewTest, RecorderPreviewKeepsCameraAndSubjectThenRequestsFullPresentationAgain) {
    join();
    driver.injectGamePacket(48, std::string{3, 0, 1});
    driver.streamer().pumpOnGameThread();
    ASSERT_TRUE(driver.setObserverPose({2, 3, 4, 30, 20, 0, 60}, true));
    for (std::string const primitive : {"observerSkinHud", "firstPersonHands"}) {
        platform.attempts.clear();
        platform.failure = game::makeError(game::ErrorCode::Unavailable, {}, primitive, "preview failed");
        driver.syncNativeFollowPresentation(protocol::kRecordedPlayerUniqueId, true, true, false);
        ASSERT_EQ(platform.attempts.size(), 2u);
        auto const& full = platform.attempts.front();
        EXPECT_EQ(full.observer.recordedHotbarSlot, 3);
        EXPECT_TRUE(full.observer.mirrorSkin && full.observer.mirrorHud && full.visibility.firstPersonHandsVisible);
        auto const view = fake::replayState(ctx).view;
        EXPECT_TRUE(view.observer.followActive && view.observer.followingRecorder);
        EXPECT_EQ(view.observer.subjectActorId, protocol::kRecordedPlayerUniqueId);
        EXPECT_EQ(view.observer.followedRuntimeId, protocol::kRecordedPlayerRuntimeId);
        EXPECT_EQ(view.observer.mirrorSkin, primitive == "firstPersonHands");
        EXPECT_EQ(view.observer.mirrorHud, primitive == "firstPersonHands");
        EXPECT_EQ(
            view.observer.recordedHotbarSlot,
            primitive == "firstPersonHands" ? std::optional<int>{3} : std::nullopt
        );
        EXPECT_EQ(view.visibility.firstPersonHandsVisible, primitive == "observerSkinHud");
        EXPECT_TRUE(view.visibility.hideSubject);
        EXPECT_EQ(view.camera.mode, game::CameraMode::Override);
        ASSERT_TRUE(view.camera.pose);
        EXPECT_FLOAT_EQ(view.camera.pose->position.x, 2.0f);
        EXPECT_EQ(driver.presentation().visibility.firstPersonHandsVisible, primitive == "observerSkinHud");
        EXPECT_TRUE(std::ranges::any_of(fake::logMessages(ctx), [&](std::string const& message) {
            return message.find(primitive + ": preview failed") != std::string::npos;
        }));

        driver.syncNativeFollowPresentation(protocol::kRecordedPlayerUniqueId, true, true, false);
        ASSERT_EQ(platform.attempts.size(), 3u);
        auto const restored = fake::replayState(ctx).view;
        EXPECT_EQ(restored.observer.recordedHotbarSlot, 3);
        EXPECT_TRUE(restored.observer.mirrorSkin && restored.observer.mirrorHud);
        EXPECT_TRUE(restored.visibility.firstPersonHandsVisible);
    }
}

TEST_F(FollowPreviewTest, FailedSecondPresentationLeavesPreviousStateAndReportsBothErrors) {
    join();
    driver.syncNativeFollowPresentation(42, true, false, true);
    platform.attempts.clear();
    platform.failure = game::makeError(game::ErrorCode::Unavailable, {}, "observerSkinHud", "mirror failed");
    fake::failNextCall(ctx, "applyPresentation", game::ErrorCode::Unavailable, "second attempt failed");
    auto const before = fake::logMessages(ctx).size();
    driver.syncNativeFollowPresentation(protocol::kRecordedPlayerUniqueId, true, true, false);
    EXPECT_EQ(platform.attempts.size(), 2u);
    EXPECT_EQ(driver.presentation().observer.subjectActorId, 42);
    EXPECT_TRUE(fake::replayState(ctx).view.camera.thirdPerson);
    auto const logs = fake::logMessages(ctx);
    ASSERT_EQ(logs.size(), before + 2);
    EXPECT_NE(logs[before].find("mirror failed"), std::string::npos);
    EXPECT_NE(logs[before + 1].find("second attempt failed"), std::string::npos);
}

TEST_F(FollowPreviewTest, OnlyRetriesUnavailableRequestedFeatures) {
    join();
    auto expectSingleAttempt = [&](game::ErrorCode code, std::string primitive, bool thirdPerson = false) {
        platform.attempts.clear();
        platform.failure = game::makeError(code, {}, std::move(primitive), "observerSkinHud");
        driver.syncNativeFollowPresentation(protocol::kRecordedPlayerUniqueId, true, true, thirdPerson);
        EXPECT_EQ(platform.attempts.size(), 1u);
        EXPECT_FALSE(driver.presentation().observer.followActive);
    };
    using Code = game::ErrorCode;
    expectSingleAttempt(Code::StaleSession, "observerSkinHud");
    expectSingleAttempt(Code::InvalidArgument, "firstPersonHands");
    expectSingleAttempt(Code::Unavailable, "applyPresentation");
    expectSingleAttempt(Code::Unavailable, "firstPersonHands", true);
    auto caps                       = game::client::capabilities(ctx);
    caps.observerSkinHud.available  = false;
    caps.firstPersonHands.available = false;
    fake::setCapabilities(ctx, caps);
    expectSingleAttempt(Code::Unavailable, "observerSkinHud");
    expectSingleAttempt(Code::Unavailable, "firstPersonHands");
}

TEST_F(FollowPreviewTest, ExportCommitsFirstFrameAndCutsWithTheMatchingSubject) {
    join();
    using Camera = model::CameraKeyframeMode;
    driver.onExportTimeline(true);
    platform.attempts.clear();
    keyframe::CameraRenderState pose{1, 2, 3, 30, 10, 0, 70};
    ASSERT_TRUE(driver.moveExportObserver(pose, Camera::FirstPerson, protocol::kRecordedPlayerUniqueId));
    ASSERT_EQ(platform.attempts.size(), 1u);
    auto const first = platform.attempts.front();
    ASSERT_TRUE(first.camera.pose);
    EXPECT_EQ(first.camera.mode, game::CameraMode::ExportDriven);
    EXPECT_FLOAT_EQ(first.camera.pose->position.x, 1.f);
    EXPECT_TRUE(first.observer.followActive && first.observer.followingRecorder);
    EXPECT_EQ(first.observer.followedRuntimeId, protocol::kRecordedPlayerRuntimeId);
    EXPECT_TRUE(first.visibility.hideSubject && first.visibility.firstPersonHandsVisible);

    pose.x = 9;
    ASSERT_TRUE(driver.moveExportObserver(pose, Camera::FirstPerson, -42));
    ASSERT_EQ(platform.attempts.size(), 2u);
    auto const cut = fake::replayState(ctx).view;
    ASSERT_TRUE(cut.camera.pose);
    EXPECT_FLOAT_EQ(cut.camera.pose->position.x, 9.f);
    EXPECT_EQ(cut.observer.subjectActorId, -42);
    EXPECT_EQ(cut.observer.followedRuntimeId, 0u);
    EXPECT_FALSE(cut.observer.followingRecorder);
    EXPECT_TRUE(cut.visibility.hideSubject);
    EXPECT_FALSE(cut.visibility.firstPersonHandsVisible);
    EXPECT_FALSE(cut.observer.mirrorSkin || cut.observer.mirrorHud);

    ASSERT_TRUE(driver.moveExportObserver(pose, Camera::ThirdPerson, -42));
    EXPECT_TRUE(driver.presentation().camera.thirdPerson);
    EXPECT_FALSE(driver.presentation().visibility.hideSubject);
    ASSERT_TRUE(driver.moveExportObserver(pose, Camera::Interpolated, std::nullopt));
    EXPECT_FALSE(driver.presentation().observer.followActive);
    EXPECT_FALSE(driver.presentation().observer.subjectActorId);
    EXPECT_FALSE(driver.presentation().camera.thirdPerson);
    platform.failure = game::makeError(game::ErrorCode::StaleSession, {}, "applyPresentation", "expired");
    EXPECT_FALSE(driver.moveExportObserver(pose, Camera::FirstPerson, -42));
    EXPECT_FALSE(driver.presentation().observer.followActive);
}

TEST_F(FollowPreviewTest, RemotePlayerMirrorsInPreviewAndKeepsBodyHiddenOnExportMirrorFailure) {
    join();
    spawnRemotePlayer();
    ASSERT_TRUE(driver.streamer().roster().isKnownPlayer(5001));
    driver.syncNativeFollowPresentation(5001, true, false, false);
    auto const view = fake::replayState(ctx).view;
    EXPECT_TRUE(view.visibility.hideSubject && view.visibility.firstPersonHandsVisible);
    EXPECT_TRUE(view.observer.mirrorSkin && view.observer.mirrorHud);
    EXPECT_FALSE(view.observer.followingRecorder);
    EXPECT_FALSE(view.observer.recordedHotbarSlot);
    driver.onExportTimeline(true);
    driver.onSeekRequested(40, true, false);
    for (std::string const primitive : {"observerSkinHud", "firstPersonHands"}) {
        platform.attempts.clear();
        platform.failure = game::makeError(game::ErrorCode::Unavailable, {}, primitive, "export failed");
        ASSERT_TRUE(driver.moveExportObserver({1, 2, 3, 30, 10, 0, 70}, model::CameraKeyframeMode::FirstPerson, 5001));
        ASSERT_EQ(platform.attempts.size(), 2u);
        auto const reduced = fake::replayState(ctx).view;
        EXPECT_EQ(reduced.observer.followedRuntimeId, 5001u);
        EXPECT_TRUE(reduced.visibility.hideSubject);
        EXPECT_EQ(reduced.visibility.firstPersonHandsVisible, primitive == "observerSkinHud");
        EXPECT_EQ(reduced.observer.mirrorHud, primitive == "firstPersonHands");
    }
}

TEST_F(WorldDriverTest, PausedFirstPersonParkKeepsSubjectHiddenThroughNativeHandoff) {
    join();
    keyframe::CameraRenderState const eye{1, 2, 3, 30, 10, 0, 70};
    driver.syncNativeFollowPresentation(-42, true, false, false);
    auto const paused = driver.pausedPreviewPresentation(eye, 0.5f);
    ASSERT_TRUE(game::isOk(driver.present(driver.sync().activeGuard(), paused)));
    EXPECT_TRUE(driver.presentation().visibility.hideSubject);
    EXPECT_EQ(driver.presentation().observer.subjectActorId, -42);
    EXPECT_EQ(driver.presentation().environment.partialTickOverride, 0.5f);
    driver.onPausedChanged(true);
    ASSERT_TRUE(driver.setObserverPose(eye, true));
    ASSERT_TRUE(driver.clearCameraOverride(game::ClearCameraMode::ParkAtPose));
    auto const view = fake::replayState(ctx).view;
    EXPECT_EQ(view.observer.subjectActorId, -42);
    EXPECT_TRUE(view.visibility.hideSubject);
    LivePose live{1, 2, 3, 90, 10, 70, true, true, true};
    EXPECT_TRUE(stillAtParkedEye(live, eye));
    live.x += 1.f;
    EXPECT_FALSE(stillAtParkedEye(live, eye));
    driver.syncNativeFollowPresentation({}, false, false, false);
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.hideSubject);
}

TEST_F(WorldDriverTest, CompatModHudRequiresFirstPersonPlayerAndVisibleHotbarAndHud) {
    join();
    auto const* api = playback_acquire_api(PLAYBACK_API_VERSION);
    ASSERT_NE(api, nullptr);
    auto const hotbar = visuals::HudElement::Hotbar;
    bool const shown = visuals::isHudElementShown(hotbar);
    bool const active = visuals::isReplayHudContextActive();
    visuals::setReplayHudContextActive(true);
    visuals::setHudElementShown(hotbar, true);
    auto visible = [&] {
        PlaybackState state{};
        EXPECT_TRUE(api->getState(&state));
        return (state.flags & PLAYBACK_STATE_SHOW_MOD_HUD) != 0;
    };
    driver.syncNativeFollowPresentation(protocol::kRecordedPlayerUniqueId, true, true, false);
    EXPECT_TRUE(visible());
    visuals::setHudElementShown(hotbar, false);
    driver.publishCompatSnapshot();
    EXPECT_FALSE(visible());
    visuals::setHudElementShown(hotbar, true);
    driver.setHudHidden(true);
    EXPECT_FALSE(visible());
    driver.setHudHidden(false);
    EXPECT_TRUE(visible());
    driver.setThirdPerson(true);
    EXPECT_FALSE(visible());
    driver.syncNativeFollowPresentation(-42, true, false, false);
    EXPECT_FALSE(visible());
    spawnRemotePlayer();
    driver.onExportTimeline(true);
    driver.onExportCompatCameraChanged(model::CameraKeyframeMode::FirstPerson, "entity:5001");
    EXPECT_TRUE(driver.moveExportObserver({1, 2, 3, 30, 10, 0, 70}));
    EXPECT_TRUE(visible());
    visuals::setHudElementShown(hotbar, shown);
    visuals::setReplayHudContextActive(active);
}

TEST_F(WorldDriverTest, SameColumnMovementRotationHeightAndSnapbackStayLocal) {
    join();
    fake::clearTrace(ctx);
    ASSERT_TRUE(driver.setObserverPose({1, 3, 4, 0, 0, 0, 60}));
    ASSERT_TRUE(fake::runNextTask(ctx));
    for (int x = 2; x <= 15; ++x) {
        ASSERT_TRUE(driver.setObserverPose({static_cast<float>(x), 3, 4, 0, 0, 0, 60}));
    }
    ASSERT_TRUE(driver.setObserverPose({15, 3, 4, 60, 10, 0, 60}));
    ASSERT_TRUE(driver.setObserverPose({15, 103, 4, 60, 10, 0, 60}));
    auto inputs = fake::recordingInputs(ctx);
    inputs.world.observerFeet = model::Vec3{0, 0, 0};
    fake::setRecordingInputs(ctx, inputs);
    ASSERT_TRUE(driver.beginClientTick());
    driver.endClientTick(false);
    auto const trace = fake::traceSnapshot(ctx);
    EXPECT_EQ(std::count(trace.begin(), trace.end(), "setServerObserverFeet"), 1);
    EXPECT_EQ(std::count(trace.begin(), trace.end(), "setObserverFeet"), 18);
    EXPECT_FALSE(driver.observerPending());
    EXPECT_FALSE(fake::runNextTask(ctx));
    ASSERT_TRUE(driver.setObserverPose({15, 103, 4, 60, 10, 0, 60}, true));
    EXPECT_TRUE(fake::runNextTask(ctx));
}

TEST_F(WorldDriverTest, NegativeColumnEdgesAndReturnToLastSuccessfulColumn) {
    join();
    ASSERT_TRUE(driver.setObserverPose({0, 3, -16, 0, 0, 0, 60}));
    ASSERT_TRUE(fake::runNextTask(ctx));
    ASSERT_TRUE(driver.setObserverPose({-0.001f, 3, -16, 0, 0, 0, 60}));
    ASSERT_TRUE(driver.setObserverPose({0, 3, -16, 0, 0, 0, 60}));
    ASSERT_TRUE(fake::runNextTask(ctx));
    ASSERT_TRUE(driver.observerPending());
    ASSERT_TRUE(driver.beginClientTick());
    driver.endClientTick(false);
    ASSERT_TRUE(fake::runNextTask(ctx));
    auto const returned = fake::replayState(ctx).serverObserver;
    ASSERT_TRUE(returned);
    EXPECT_FLOAT_EQ(returned->position.x, 0.0f);
    ASSERT_TRUE(driver.setObserverPose({0, 3, -16.001f, 0, 0, 0, 60}));
    EXPECT_TRUE(fake::runNextTask(ctx));
}

TEST_F(WorldDriverTest, InFlightMoveCoalescesColumnsAndPreservesExplicitPark) {
    join();
    ASSERT_TRUE(driver.setObserverPose({1, 3, 4, 0, 0, 0, 60}));
    ASSERT_TRUE(driver.setObserverPose({17, 3, 4, 0, 0, 0, 60}));
    ASSERT_TRUE(driver.setObserverPose({33, 3, 4, 0, 0, 0, 60}));
    ASSERT_TRUE(driver.setObserverPose({34, 3, 4, 0, 0, 0, 60}));
    ASSERT_TRUE(fake::runNextTask(ctx));
    ASSERT_TRUE(driver.beginClientTick());
    driver.endClientTick(false);
    ASSERT_TRUE(driver.setObserverPose({35, 3, 4, 0, 0, 0, 60}, true));
    ASSERT_TRUE(fake::runNextTask(ctx));
    auto const first = fake::replayState(ctx).serverObserver;
    ASSERT_TRUE(first);
    EXPECT_FLOAT_EQ(first->position.x, 34.0f);
    ASSERT_TRUE(driver.observerPending());
    ASSERT_TRUE(driver.beginClientTick());
    driver.endClientTick(false);
    ASSERT_TRUE(fake::runNextTask(ctx));
    auto const parked = fake::replayState(ctx).serverObserver;
    ASSERT_TRUE(parked);
    EXPECT_FLOAT_EQ(parked->position.x, 35.0f);
    EXPECT_FALSE(driver.observerPending());
}

TEST_F(FollowPreviewTest, CancelledCurrentMoveRetriesAfterCameraClearButNotAfterRestore) {
    join();
    platform.holdServerMoves = true;
    ASSERT_TRUE(driver.setObserverPose({1, 3, 4, 0, 0, 0, 60}));
    ASSERT_TRUE(driver.clearCameraOverride());
    ASSERT_EQ(platform.completions.size(), 1u);
    auto const cancelled = game::makeError(game::ErrorCode::Cancelled, {}, "setServerObserverFeet", {});
    platform.completions[0](cancelled);
    EXPECT_TRUE(driver.observerPending());
    ASSERT_TRUE(driver.beginClientTick());
    driver.endClientTick(false);
    ASSERT_EQ(platform.completions.size(), 2u);
    EXPECT_FLOAT_EQ(platform.serverTargets.back().x, 1.0f);
    ASSERT_TRUE(driver.clearCameraOverride(game::ClearCameraMode::RestoreAndCancel));
    platform.completions[1](cancelled);
    ASSERT_TRUE(driver.beginClientTick());
    driver.endClientTick(false);
    EXPECT_EQ(platform.completions.size(), 2u);
    EXPECT_FALSE(driver.observerPending());
}

TEST_F(FollowPreviewTest, OldSuccessAndSupersededCancellationCannotReplaceLatestTarget) {
    join();
    platform.holdServerMoves = true;
    ASSERT_TRUE(driver.setObserverPose({1, 3, 4, 0, 0, 0, 60}));
    ASSERT_TRUE(driver.clearCameraOverride(game::ClearCameraMode::RestoreAndCancel));
    ASSERT_TRUE(driver.setObserverPose({17, 3, 4, 0, 0, 0, 60}));
    ASSERT_EQ(platform.completions.size(), 2u);
    platform.completions[0](game::okStatus());
    EXPECT_TRUE(driver.observerPending());
    ASSERT_TRUE(driver.setObserverPose({33, 3, 4, 0, 0, 0, 60}));
    platform.completions[1](game::makeError(game::ErrorCode::Cancelled, {}, "setServerObserverFeet", {}));
    ASSERT_TRUE(driver.beginClientTick());
    driver.endClientTick(false);
    ASSERT_EQ(platform.completions.size(), 3u);
    EXPECT_FLOAT_EQ(platform.serverTargets.back().x, 33.0f);
    platform.completions[2](game::okStatus());
    EXPECT_FALSE(driver.observerPending());
}

TEST_F(FollowPreviewTest, ExpiredGuardDiscardsInFlightAndQueuedMoves) {
    join();
    platform.holdServerMoves = true;
    ASSERT_TRUE(driver.setObserverPose({1, 3, 4, 0, 0, 0, 60}));
    ASSERT_TRUE(driver.setObserverPose({17, 3, 4, 0, 0, 0, 60}));
    auto session = game::client::sessionState(ctx);
    ++session.guard.sessionId;
    fake::setSessionState(ctx, session);
    EXPECT_FALSE(driver.setObserverPose({33, 3, 4, 0, 0, 0, 60}));
    ASSERT_EQ(platform.completions.size(), 1u);
    platform.completions[0](game::makeError(game::ErrorCode::Cancelled, {}, "setServerObserverFeet", {}));
    EXPECT_FALSE(driver.observerPending());
}

TEST_F(FollowPreviewTest, SynchronousCancellationBacksOffAcrossClientTicks) {
    join();
    platform.cancelServerSubmit = true;
    ASSERT_FALSE(driver.setObserverPose({1, 3, 4, 0, 0, 0, 60}));
    ASSERT_TRUE(driver.observerPending());
    for (int tick = 1; tick <= 6; ++tick) {
        ASSERT_TRUE(driver.beginClientTick());
        driver.endClientTick(false);
        EXPECT_TRUE(driver.observerPending());
    }
    EXPECT_EQ(platform.serverTargets.size(), 3u); // Initial, tick 1, tick 3.
    platform.cancelServerSubmit = false;
    ASSERT_TRUE(driver.beginClientTick());
    driver.endClientTick(false);
    ASSERT_TRUE(fake::runNextTask(ctx));
    EXPECT_FALSE(driver.observerPending());
}

TEST_F(WorldDriverTest, LocalObserverMovesWhileOlderServerMoveIsPending) {
    join();
    ASSERT_TRUE(driver.setObserverPose({2, 3, 4, 30, 20, 0, 60}, true));
    ASSERT_TRUE(driver.observerPending());
    driver.setObserverPose({42, 3, 4, 60, 10, 0, 60}, true);
    auto const local = fake::replayState(ctx);
    ASSERT_TRUE(local.observer);
    EXPECT_FLOAT_EQ(local.observer->position.x, 42.0f);
    EXPECT_FLOAT_EQ(local.observer->yaw, 60.0f);
    EXPECT_FALSE(local.serverObserver);
    ASSERT_TRUE(fake::runNextTask(ctx));
    auto const first = fake::replayState(ctx).serverObserver;
    ASSERT_TRUE(first);
    EXPECT_FLOAT_EQ(first->position.x, 2.0f);
    EXPECT_TRUE(driver.observerPending());
    ASSERT_TRUE(driver.beginClientTick());
    driver.endClientTick(false);
    EXPECT_TRUE(driver.observerPending());
    ASSERT_TRUE(fake::runNextTask(ctx));
    auto const latest = fake::replayState(ctx).serverObserver;
    ASSERT_TRUE(latest);
    EXPECT_FLOAT_EQ(latest->position.x, 42.0f);
    EXPECT_FLOAT_EQ(latest->yaw, 60.0f);
    EXPECT_FALSE(driver.observerPending());
}

TEST(CameraClearPolicyTest, TeardownTakesPriorityOverLiveInput) {
    using Clear = game::ClearCameraMode;
    EXPECT_EQ(resolveCameraClearMode({}), Clear::ParkAtPose);
    EXPECT_EQ(resolveCameraClearMode({.userTakeoverActive = true}), Clear::PreserveLiveUserInput);
    EXPECT_EQ(resolveCameraClearMode({.teardownOrReset = true}), Clear::RestoreAndCancel);
    EXPECT_EQ(resolveCameraClearMode({.userTakeoverActive = true, .teardownOrReset = true}), Clear::RestoreAndCancel);
}

TEST_F(WorldDriverTest, ParkAndTakeoverKeepPendingServerMoveThroughHudUpdate) {
    using Clear = game::ClearCameraMode;
    join();
    float x = 2.0f;
    for (auto mode : {Clear::ParkAtPose, Clear::PreserveLiveUserInput}) {
        ASSERT_TRUE(driver.setObserverPose({x, 3, 4, 30, 20, 0, 60}, true));
        ASSERT_TRUE(driver.observerPending());
        ASSERT_TRUE(driver.clearCameraOverride(mode));
        auto const cleared = fake::replayState(ctx);
        EXPECT_EQ(cleared.view.camera.mode, game::CameraMode::NativeFree);
        EXPECT_FALSE(cleared.view.camera.pose);
        EXPECT_EQ(cleared.view.camera.clearMode, mode);
        EXPECT_EQ(cleared.lastClearCameraMode, mode);
        EXPECT_TRUE(driver.observerPending());

        driver.setHudHidden(!cleared.view.visibility.hideHud);
        auto const hud = fake::replayState(ctx);
        EXPECT_NE(hud.view.visibility.hideHud, cleared.view.visibility.hideHud);
        EXPECT_EQ(hud.view.camera.clearMode, Clear::ParkAtPose);
        EXPECT_TRUE(driver.observerPending());
        ASSERT_TRUE(fake::runNextTask(ctx));
        auto const server = fake::replayState(ctx).serverObserver;
        ASSERT_TRUE(server);
        EXPECT_FLOAT_EQ(server->position.x, x);
        EXPECT_FALSE(driver.observerPending());
        x += 40.0f;
    }
}

TEST_F(WorldDriverTest, FailedRestoreKeepsObserverPendingUntilSuccessfulRetry) {
    using Clear = game::ClearCameraMode;
    join();
    ASSERT_TRUE(driver.setObserverPose({2, 3, 4, 30, 20, 0, 60}, true));
    ASSERT_TRUE(driver.observerPending());

    fake::failNextCall(ctx, "applyPresentation");
    ASSERT_FALSE(driver.clearCameraOverride(Clear::RestoreAndCancel));
    EXPECT_TRUE(driver.observerPending());
    EXPECT_TRUE(fake::activeCameraOverride(ctx));

    ASSERT_TRUE(driver.clearCameraOverride(Clear::RestoreAndCancel));
    EXPECT_EQ(fake::replayState(ctx).lastClearCameraMode, Clear::RestoreAndCancel);
    EXPECT_FALSE(driver.observerPending());
    EXPECT_FALSE(fake::runNextTask(ctx));
    EXPECT_FALSE(fake::replayState(ctx).serverObserver);
}

TEST_F(WorldDriverTest, RestoreCancelsQueuedAndDeferredObserverMovesOnlyOnce) {
    using Clear = game::ClearCameraMode;
    join();
    ASSERT_TRUE(driver.setObserverPose({2, 3, 4, 30, 20, 0, 60}, true));
    ASSERT_TRUE(driver.setObserverPose({42, 3, 4, 60, 10, 0, 60}, true));
    ASSERT_TRUE(driver.observerPending());
    bool ran = false;
    auto const task = game::client::postToGameThread(ctx, driver.sync().activeGuard(), [&] { ran = true; }, {});
    ASSERT_FALSE(game::errorOf(task));
    ASSERT_TRUE(driver.clearCameraOverride(Clear::RestoreAndCancel));
    auto const cleared = fake::replayState(ctx);
    EXPECT_EQ(cleared.view.camera.mode, game::CameraMode::NativeFree);
    EXPECT_EQ(cleared.view.camera.clearMode, Clear::RestoreAndCancel);
    EXPECT_EQ(cleared.lastClearCameraMode, Clear::RestoreAndCancel);
    EXPECT_FALSE(driver.observerPending());
    ASSERT_TRUE(fake::runNextTask(ctx));
    EXPECT_TRUE(ran);
    EXPECT_FALSE(fake::runNextTask(ctx));

    driver.setHudHidden(!cleared.view.visibility.hideHud);
    auto const hud = fake::replayState(ctx);
    EXPECT_NE(hud.view.visibility.hideHud, cleared.view.visibility.hideHud);
    EXPECT_EQ(hud.view.camera.clearMode, Clear::ParkAtPose);
    ASSERT_TRUE(driver.beginClientTick());
    driver.endClientTick(false);
    EXPECT_FALSE(fake::runNextTask(ctx));
    EXPECT_FALSE(fake::replayState(ctx).serverObserver);
}

TEST_F(WorldDriverTest, ClearingOverridePreservesLatestServerObserverAndRetriesEviction) {
    join();
    ASSERT_TRUE(driver.setObserverPose({2, 3, 4, 30, 20, 0, 60}, true));
    ASSERT_TRUE(driver.setObserverPose({42, 3, 4, 60, 10, 0, 60}, true));
    ASSERT_TRUE(driver.clearCameraOverride());
    EXPECT_FALSE(fake::replayState(ctx).view.camera.pose);
    ASSERT_TRUE(fake::runNextTask(ctx));
    ASSERT_TRUE(driver.observerPending());
    fake::setMaxPendingTasks(ctx, 0);
    fake::clearTrace(ctx);
    ASSERT_TRUE(driver.beginClientTick());
    driver.endClientTick(false);
    auto const trace = fake::traceSnapshot(ctx);
    EXPECT_EQ(std::count(trace.begin(), trace.end(), "setServerObserverFeet"), 1);
    EXPECT_TRUE(driver.observerPending());
    auto const first = fake::replayState(ctx).serverObserver;
    ASSERT_TRUE(first);
    EXPECT_FLOAT_EQ(first->position.x, 2.0f);
    fake::setMaxPendingTasks(ctx, 64);
    ASSERT_TRUE(driver.beginClientTick());
    driver.endClientTick(false);
    ASSERT_TRUE(fake::runNextTask(ctx));
    auto const latest = fake::replayState(ctx).serverObserver;
    ASSERT_TRUE(latest);
    EXPECT_FLOAT_EQ(latest->position.x, 42.0f);
    EXPECT_FLOAT_EQ(latest->yaw, 60.0f);
    EXPECT_FALSE(driver.observerPending());
}

TEST(CameraTimelineRegistryTest, GenerationChangeRejectsCachedAndLatePreviewPoses) {
    keyframe::CameraRenderState const pose{1, 2, 3, 30, 10, 0, 70};
    keyframe::bumpPreviewPoseGeneration();
    auto const old = keyframe::previewPoseGeneration();
    keyframe::setLastPreviewPose(pose, old);
    keyframe::bumpPreviewPoseGeneration();
    EXPECT_NE(old, keyframe::previewPoseGeneration());
    EXPECT_FALSE(keyframe::takeLastPreviewPose());
    keyframe::setLastPreviewPose(pose, old);
    EXPECT_FALSE(keyframe::takeLastPreviewPose());
    keyframe::setLastPreviewPose(pose, keyframe::previewPoseGeneration());
    EXPECT_EQ(keyframe::takeLastPreviewPose(), pose);
}

TEST(PreviewFramePolicyTest, WorldFreezeAloneDoesNotPauseCamera) {
    EXPECT_TRUE(isPreviewPaused(false, true, false));
    EXPECT_FALSE(isCameraPreviewPaused(false, false));
    EXPECT_TRUE(isCameraPreviewPaused(true, false));
    EXPECT_TRUE(isCameraPreviewPaused(false, true));
}

TEST(PreviewFramePolicyTest, RunningCameraUsesClockDuringWorldFreezeAndSlowPlayback) {
    PreviewPartialState state;
    auto sample = [&](bool worldPaused, float speed) {
        return resolveCameraPreviewPartial(state, 0.2f, {}, false, false, false, 1, worldPaused, speed, 0.7f);
    };
    EXPECT_FLOAT_EQ(sample(true, 1.0f), 0.7f);
    EXPECT_FLOAT_EQ(sample(false, 0.5f), 0.7f);
    EXPECT_FLOAT_EQ(sample(false, 1.0f), 0.2f);
}

TEST(PreviewFramePolicyTest, AnyPauseSourceFreezesPreview) {
    EXPECT_FALSE(isPreviewPaused(false, false, false));
    EXPECT_TRUE(isPreviewPaused(true, false, false));
    EXPECT_TRUE(isPreviewPaused(false, true, false));
    EXPECT_TRUE(isPreviewPaused(false, false, true));
}

TEST(PreviewFramePolicyTest, ParkUpdatesFractionAndReleaseLatchesUntilSeekOrResume) {
    PreviewPartialState state;
    EXPECT_FLOAT_EQ(resolvePreviewPartial(state, 0.1f, std::nullopt, true, false, false, 1), 0.0f);
    EXPECT_FLOAT_EQ(resolvePreviewPartial(state, 0.1f, 0.25f, true, true, false, 1), 0.25f);
    EXPECT_FLOAT_EQ(resolvePreviewPartial(state, 0.1f, 0.75f, true, true, false, 1), 0.75f);
    EXPECT_FLOAT_EQ(resolvePreviewPartial(state, 0.2f, 0.25f, true, false, false, 1), 0.75f);
    EXPECT_FLOAT_EQ(resolvePreviewPartial(state, 0.2f, 0.5f, true, false, true, 1), 0.5f);
    EXPECT_FALSE(state.frozenPartial);
    EXPECT_FLOAT_EQ(resolvePreviewPartial(state, 0.2f, 0.25f, true, false, false, 1), 0.25f);
    // A seek may start and finish between two frames.
    EXPECT_FLOAT_EQ(resolvePreviewPartial(state, 0.2f, 0.5f, true, false, false, 2), 0.5f);
    EXPECT_FLOAT_EQ(resolvePreviewPartial(state, 0.3f, 0.5f, false, false, false, 3), 0.3f);
    EXPECT_FALSE(state.frozenPartial);
    EXPECT_EQ(state.seekGeneration, 3u);
    EXPECT_FLOAT_EQ(resolvePreviewPartial(state, 0.3f, 0.75f, true, false, false, 3), 0.75f);
    state.reset();
    EXPECT_FALSE(state.frozenPartial);
    EXPECT_EQ(state.seekGeneration, 0u);
}

constexpr float nonFiniteValues[] = {
    std::numeric_limits<float>::quiet_NaN(),
    std::numeric_limits<float>::infinity(),
    -std::numeric_limits<float>::infinity(),
};

TEST(PreviewFramePolicyTest, NonFiniteFractionsResolveToZeroBeforeLatching) {
    for (float invalid : nonFiniteValues) {
        PreviewPartialState state;
        EXPECT_FLOAT_EQ(resolvePreviewPartial(state, invalid, 0.5f, false, false, false, 1), 0.0f);
        EXPECT_FALSE(state.frozenPartial);
        EXPECT_FLOAT_EQ(resolvePreviewPartial(state, 0.5f, invalid, true, false, true, 1), 0.0f);
        EXPECT_FALSE(state.frozenPartial);
        EXPECT_FLOAT_EQ(resolvePreviewPartial(state, 0.5f, invalid, true, true, false, 1), 0.0f);
        EXPECT_FLOAT_EQ(state.frozenPartial.value_or(-1.0f), 0.0f);
        EXPECT_FLOAT_EQ(resolvePreviewPartial(state, 0.5f, 0.25f, true, false, false, 1), 0.0f);
    }
}

TEST(PreviewFramePolicyTest, LiveSamplingRequiresAnEligiblePlayheadAndTimeline) {
    EXPECT_TRUE(canSamplePreview(0, false, false, false, false, true));
    EXPECT_FALSE(canSamplePreview(-1, false, false, false, false, true));
    EXPECT_FALSE(canSamplePreview(0, true, false, false, false, true));
    EXPECT_FALSE(canSamplePreview(0, false, true, false, false, true));
    EXPECT_FALSE(canSamplePreview(0, false, false, true, false, true));
    EXPECT_FALSE(canSamplePreview(0, false, false, false, true, true));
    EXPECT_FALSE(canSamplePreview(0, false, false, false, false, false));
}

TEST(PreviewFramePolicyTest, CameraViewUsesPerAxisToleranceAndWrappedAngles) {
    keyframe::CameraRenderState const a{0, 0, 0, 179.75f, -179.75f};
    keyframe::CameraRenderState b{0.05f, -0.05f, 0.05f, -179.75f, 179.75f, 30, 90};
    EXPECT_TRUE(sameCameraView(a, b));
    b.z = 0.051f;
    EXPECT_FALSE(sameCameraView(a, b));
    b.z   = 0;
    b.yaw = -179.5f;
    EXPECT_FALSE(sameCameraView(a, b));
    b.yaw   = a.yaw;
    b.pitch = 179.5f;
    EXPECT_FALSE(sameCameraView(a, b));
}

TEST(PreviewFramePolicyTest, CameraViewRejectsNonFinitePositionsAndAnglesOnEitherSide) {
    using View = keyframe::CameraRenderState;
    View const valid{};
    for (float invalid : nonFiniteValues) {
        for (auto field : {&View::x, &View::y, &View::z, &View::yaw, &View::pitch}) {
            auto view   = valid;
            view.*field = invalid;
            EXPECT_FALSE(sameCameraView(view, valid));
            EXPECT_FALSE(sameCameraView(valid, view));
        }
    }
}

TEST(PreviewFramePolicyTest, OfflineRenderLimitsApplyAfterSupersamplingWithoutOverflow) {
    EXPECT_TRUE(validateOfflineRenderSpec({}));
    EXPECT_FALSE(validateOfflineRenderSpec({.sampleCount = 2}));
    EXPECT_FALSE(validateOfflineRenderSpec({640, 0}));
    EXPECT_FALSE(validateOfflineRenderSpec({640, 360, 0}));
    EXPECT_FALSE(validateOfflineRenderSpec({640, 360, 1, 0}));
    EXPECT_TRUE(validateOfflineRenderSpec({16384, 16384}));
    EXPECT_FALSE(validateOfflineRenderSpec({16385, 1}));
    EXPECT_TRUE(validateOfflineRenderSpec({8192, 8192, 1, 2}));
    EXPECT_FALSE(validateOfflineRenderSpec({8193, 8192, 1, 2}));
    EXPECT_FALSE(validateOfflineRenderSpec({8192, 8193, 1, 2}));
    EXPECT_FALSE(validateOfflineRenderSpec({0x80000000u, 1, 1, 2}));
    EXPECT_FALSE(validateOfflineRenderSpec({1, 0x80000000u, 1, 2}));
}

TEST(PreviewFramePolicyTest, ExportCaptureInheritsSizeAndRequiresConsistentOpenTapKey) {
    using Result = RenderValidationResult;
    OfflineRenderSpec const offline{640, 360, 1, 2};
    FrameCaptureSpec        spec{.isExport = true, .hasCallback = true, .alphaKey = 0x123456u};
    EXPECT_EQ(validateFrameCaptureSpec(spec, offline, std::nullopt, false), Result::Ok);
    EXPECT_EQ(validateFrameCaptureSpec(spec, offline, std::nullopt, true), Result::AlphaKeyMismatch);
    EXPECT_EQ(validateFrameCaptureSpec(spec, offline, 0x123457u, true), Result::AlphaKeyMismatch);
    EXPECT_EQ(validateFrameCaptureSpec(spec, offline, 0x123456u, true), Result::Ok);

    spec.targetWidth  = 640;
    spec.targetHeight = 360;
    EXPECT_EQ(validateFrameCaptureSpec(spec, offline, spec.alphaKey, true), Result::Ok);
    spec.targetHeight = 361;
    EXPECT_EQ(validateFrameCaptureSpec(spec, offline, spec.alphaKey, true), Result::SizeMismatch);
    spec.isExport = false;
    EXPECT_EQ(validateFrameCaptureSpec(spec, offline, std::nullopt, true), Result::Ok);
    spec.purposeValid = false;
    EXPECT_EQ(validateFrameCaptureSpec(spec, offline, std::nullopt, true), Result::Invalid);
    spec.purposeValid = true;
    spec.alphaKey     = 0x1000000u;
    EXPECT_EQ(validateFrameCaptureSpec(spec, offline, std::nullopt, false), Result::Invalid);
}

TEST(PreviewFramePolicyTest, RenderSampleRequiresValidTimesAndMatchingCapturePass) {
    using Spec = RenderSampleSpec;
    Spec const valid{true, true, true, true, true, true};
    EXPECT_TRUE(validateRenderSampleSpec(valid));
    for (auto field : {&Spec::hasCallback, &Spec::replayTimeValid, &Spec::clientTimeValid, &Spec::hasCapture,
                       &Spec::passValid, &Spec::passIsCapture}) {
        auto sample   = valid;
        sample.*field = false;
        EXPECT_FALSE(validateRenderSampleSpec(sample));
    }
    auto sample          = valid;
    sample.hasCapture    = false;
    sample.passIsCapture = false;
    EXPECT_TRUE(validateRenderSampleSpec(sample));
    sample.wholeTicks = -1;
    EXPECT_FALSE(validateRenderSampleSpec(sample));
    sample.wholeTicks = 0;
    sample.deltaTicks = -0.5f;
    EXPECT_FALSE(validateRenderSampleSpec(sample));
    for (float invalid : nonFiniteValues) {
        sample.deltaTicks = invalid;
        EXPECT_FALSE(validateRenderSampleSpec(sample));
    }
}

TEST(PreviewFramePolicyTest, DirectScaleRequiresSizedThumbnailWithoutChromaKey) {
    EXPECT_TRUE(canUseDirectThumbnailScale(true, std::nullopt, 160, 90));
    EXPECT_FALSE(canUseDirectThumbnailScale(false, std::nullopt, 160, 90));
    EXPECT_FALSE(canUseDirectThumbnailScale(true, 0u, 160, 90));
    EXPECT_FALSE(canUseDirectThumbnailScale(true, std::nullopt, 0, 90));
    EXPECT_FALSE(canUseDirectThumbnailScale(true, std::nullopt, 160, 0));
}

TEST(PreviewFramePolicyTest, ReplayCaptureSelectionPrefersExportWithoutFallback) {
    struct Entry {
        bool thumbnail{};
        bool submitted{};
    };
    std::vector<std::pair<std::uint64_t, Entry>> const queue{
        {10, {false, false}},
        {11, {true, true}},
        {12, {true, false}},
        {13, {true, false}},
    };
    auto const eligible = [](Entry const& entry) { return entry.thumbnail && !entry.submitted; };

    std::size_t predicateCalls = 0;
    auto const  counting       = [&](Entry const& entry) {
        ++predicateCalls;
        return eligible(entry);
    };
    EXPECT_EQ(selectReplayCaptureSequence(std::uint64_t{42}, queue, counting), std::uint64_t{42});
    EXPECT_EQ(selectReplayCaptureSequence(std::uint64_t{0}, queue, counting), std::uint64_t{0});
    EXPECT_EQ(predicateCalls, 0u);

    EXPECT_EQ(selectReplayCaptureSequence(std::nullopt, queue, eligible), std::uint64_t{12});

    std::vector<std::pair<std::uint64_t, Entry>> const noneEligible{
        {20, {false, false}},
        {21, {true, true}},
    };
    EXPECT_EQ(selectReplayCaptureSequence(std::nullopt, noneEligible, eligible), std::nullopt);
    EXPECT_EQ(selectReplayCaptureSequence(std::uint64_t{99}, noneEligible, eligible), std::uint64_t{99});
    std::vector<std::pair<std::uint64_t, Entry>> const empty{};
    EXPECT_EQ(selectReplayCaptureSequence(std::nullopt, empty, eligible), std::nullopt);
}

TEST(PreviewFramePolicyTest, ReplayCaptureAdmissionEnforcesCapsAndInheritsOfflineSize) {
    OfflineRenderSpec const offline{640, 360, 2, 1};
    FrameCaptureSpec const  exportSpec{.isExport = true, .hasCallback = true, .targetWidth = 320, .targetHeight = 180};

    auto const first = planReplayCaptureAdmission(exportSpec, offline, {.exportCount = 0, .exportOpen = false});
    EXPECT_FALSE(first.busy);
    EXPECT_TRUE(first.lockKey);
    EXPECT_EQ(first.width, 640u);
    EXPECT_EQ(first.height, 360u);

    auto const secondLocked = planReplayCaptureAdmission(exportSpec, offline, {.exportCount = 1, .exportOpen = true});
    EXPECT_FALSE(secondLocked.busy);
    EXPECT_FALSE(secondLocked.lockKey);
    EXPECT_EQ(secondLocked.width, 640u);
    EXPECT_EQ(secondLocked.height, 360u);

    auto const exportFull = planReplayCaptureAdmission(exportSpec, offline, {.exportCount = 2, .exportOpen = false});
    EXPECT_TRUE(exportFull.busy);
    EXPECT_FALSE(exportFull.lockKey);

    auto const noOffline = planReplayCaptureAdmission(exportSpec, std::nullopt, {.exportCount = 0, .exportOpen = false});
    EXPECT_TRUE(noOffline.busy);
    EXPECT_FALSE(noOffline.lockKey);

    auto const keepZeroOffline =
        planReplayCaptureAdmission(exportSpec, OfflineRenderSpec{0, 0, 1, 1}, {.exportCount = 0, .exportOpen = false});
    EXPECT_FALSE(keepZeroOffline.busy);
    EXPECT_TRUE(keepZeroOffline.lockKey);
    EXPECT_EQ(keepZeroOffline.width, 320u);
    EXPECT_EQ(keepZeroOffline.height, 180u);

    auto const partialWidth =
        planReplayCaptureAdmission(exportSpec, OfflineRenderSpec{640, 0, 1, 1}, {.exportCount = 0, .exportOpen = false});
    EXPECT_EQ(partialWidth.width, 320u);
    EXPECT_EQ(partialWidth.height, 180u);

    auto const partialHeight =
        planReplayCaptureAdmission(exportSpec, OfflineRenderSpec{0, 360, 1, 1}, {.exportCount = 0, .exportOpen = false});
    EXPECT_EQ(partialHeight.width, 320u);
    EXPECT_EQ(partialHeight.height, 180u);

    FrameCaptureSpec const thumbSpec{.isExport = false, .hasCallback = true, .targetWidth = 160, .targetHeight = 90};
    auto const             thumbOk = planReplayCaptureAdmission(thumbSpec, offline, {});
    EXPECT_FALSE(thumbOk.busy);
    EXPECT_FALSE(thumbOk.lockKey);
    EXPECT_EQ(thumbOk.width, 160u);
    EXPECT_EQ(thumbOk.height, 90u);

    auto const thumbFull = planReplayCaptureAdmission(thumbSpec, offline, {.thumbnailPending = true});
    EXPECT_TRUE(thumbFull.busy);
    EXPECT_FALSE(thumbFull.lockKey);
}

TEST(PreviewFramePolicyTest, ReplayCaptureAdmissionEnforcesCrossPurposeMutex) {
    OfflineRenderSpec const offline{640, 360, 2, 1};
    FrameCaptureSpec const  exportSpec{.isExport = true, .hasCallback = true, .targetWidth = 640, .targetHeight = 360};
    FrameCaptureSpec const  thumbSpec{.isExport = false, .hasCallback = true, .targetWidth = 160, .targetHeight = 90};

    auto const thumbWithExportQueued =
        planReplayCaptureAdmission(thumbSpec, offline, {.exportCount = 1, .exportOpen = false});
    EXPECT_TRUE(thumbWithExportQueued.busy);
    EXPECT_FALSE(thumbWithExportQueued.lockKey);

    auto const thumbWhileExportOpenAfterDrain =
        planReplayCaptureAdmission(thumbSpec, offline, {.exportCount = 0, .exportOpen = true});
    EXPECT_TRUE(thumbWhileExportOpenAfterDrain.busy);
    EXPECT_FALSE(thumbWhileExportOpenAfterDrain.lockKey);

    auto const exportWithThumbPending =
        planReplayCaptureAdmission(exportSpec, offline, {.thumbnailPending = true, .exportOpen = false});
    EXPECT_TRUE(exportWithThumbPending.busy);
    EXPECT_FALSE(exportWithThumbPending.lockKey);

    auto const exportAfterDrainWhileOpen =
        planReplayCaptureAdmission(exportSpec, offline, {.exportCount = 0, .exportOpen = true});
    EXPECT_FALSE(exportAfterDrainWhileOpen.busy);
    EXPECT_FALSE(exportAfterDrainWhileOpen.lockKey);
}

TEST(PreviewFramePolicyTest, ReplayCaptureAdmissionRejectsDuplicateZeroFrameAndAllowsReuse) {
    struct Entry {
        bool          isExport{};
        std::uint64_t frameIndex{};
        bool          submitted{};
        bool          armed{};
    };
    auto const isExport     = [](Entry const& entry) { return entry.isExport; };
    auto const frameIndexOf = [](Entry const& entry) { return entry.frameIndex; };

    OfflineRenderSpec const offline{640, 360, 2, 1};
    FrameCaptureSpec const  exportSpec{.isExport = true, .hasCallback = true, .targetWidth = 640, .targetHeight = 360};

    std::vector<std::pair<std::uint64_t, Entry>> const thumbOnly{{1, {false, 0, false, false}}};
    EXPECT_FALSE(hasDuplicateExportFrameIndex(thumbOnly, 0, isExport, frameIndexOf));

    for (Entry const existing : {Entry{true, 0, false, false}, Entry{true, 0, true, false}, Entry{true, 0, false, true}}) {
        std::vector<std::pair<std::uint64_t, Entry>> queue{{2, existing}};
        bool const duplicate = hasDuplicateExportFrameIndex(queue, 0, isExport, frameIndexOf);
        EXPECT_TRUE(duplicate);
        auto const rejected = planReplayCaptureAdmission(
            exportSpec, offline, {.exportCount = queue.size(), .duplicateExportFrame = duplicate, .exportOpen = true}
        );
        EXPECT_TRUE(rejected.busy);
        EXPECT_FALSE(rejected.lockKey);

        EXPECT_FALSE(hasDuplicateExportFrameIndex(queue, 1, isExport, frameIndexOf));
        auto const nextFrame = planReplayCaptureAdmission(
            exportSpec, offline, {.exportCount = queue.size(), .duplicateExportFrame = false, .exportOpen = true}
        );
        EXPECT_FALSE(nextFrame.busy);
        EXPECT_FALSE(nextFrame.lockKey);

        queue.clear();
        bool const duplicateAfterDone = hasDuplicateExportFrameIndex(queue, 0, isExport, frameIndexOf);
        EXPECT_FALSE(duplicateAfterDone);
        auto const reused = planReplayCaptureAdmission(
            exportSpec,
            offline,
            {.exportCount = queue.size(), .duplicateExportFrame = duplicateAfterDone, .exportOpen = true}
        );
        EXPECT_FALSE(reused.busy);
        EXPECT_FALSE(reused.lockKey);
    }
}

TEST(PreviewFramePolicyTest, ReplayCaptureAdmissionRejectsReentryWhileEnding) {
    OfflineRenderSpec const offline{640, 360, 2, 1};
    FrameCaptureSpec const  exportSpec{.isExport = true, .hasCallback = true, .targetWidth = 640, .targetHeight = 360};
    FrameCaptureSpec const  thumbSpec{.isExport = false, .hasCallback = true, .targetWidth = 160, .targetHeight = 90};

    auto const exportEnding = planReplayCaptureAdmission(exportSpec, offline, {.ending = true});
    EXPECT_TRUE(exportEnding.busy);
    EXPECT_FALSE(exportEnding.lockKey);

    auto const thumbEnding = planReplayCaptureAdmission(thumbSpec, offline, {.ending = true});
    EXPECT_TRUE(thumbEnding.busy);
    EXPECT_FALSE(thumbEnding.lockKey);

    auto const exportEndingNoOffline = planReplayCaptureAdmission(exportSpec, std::nullopt, {.ending = true});
    EXPECT_TRUE(exportEndingNoOffline.busy);
    EXPECT_FALSE(exportEndingNoOffline.lockKey);
}

TEST(PreviewFramePolicyTest, ReplayCaptureKeyLocksOnFirstExportIncludingNullopt) {
    ReplayCaptureKey nullKey{};
    commitReplayCaptureKey(nullKey, {.isExport = false, .alphaKey = 0x112233u});
    EXPECT_FALSE(nullKey.locked);
    EXPECT_FALSE(nullKey.value.has_value());

    commitReplayCaptureKey(nullKey, {.isExport = true, .alphaKey = std::nullopt});
    EXPECT_TRUE(nullKey.locked);
    EXPECT_FALSE(nullKey.value.has_value());

    commitReplayCaptureKey(nullKey, {.isExport = true, .alphaKey = 0x445566u});
    EXPECT_TRUE(nullKey.locked);
    EXPECT_FALSE(nullKey.value.has_value());

    ReplayCaptureKey rgbKey{};
    commitReplayCaptureKey(rgbKey, {.isExport = true, .alphaKey = 0x00ff00u});
    EXPECT_TRUE(rgbKey.locked);
    EXPECT_EQ(rgbKey.value, std::optional<std::uint32_t>{0x00ff00u});

    commitReplayCaptureKey(rgbKey, {.isExport = true, .alphaKey = std::nullopt});
    EXPECT_TRUE(rgbKey.locked);
    EXPECT_EQ(rgbKey.value, std::optional<std::uint32_t>{0x00ff00u});

    commitReplayCaptureKey(rgbKey, {.isExport = true, .alphaKey = 0xff00ffu});
    EXPECT_TRUE(rgbKey.locked);
    EXPECT_EQ(rgbKey.value, std::optional<std::uint32_t>{0x00ff00u});
}

TEST(PreviewFramePolicyTest, RenderUiRequiresEveryStabilityCondition) {
    using Inputs = RenderUiStabilityInputs;
    Inputs const ready{true, true, true, true, true, true};
    EXPECT_TRUE(isRenderUiStable(ready));
    for (auto field : {&Inputs::clockApplied, &Inputs::inWorldNoMenu, &Inputs::noLoadingScreen,
                       &Inputs::noProgressScreen, &Inputs::noWorldProgressScreen, &Inputs::noPendingAck}) {
        auto inputs   = ready;
        inputs.*field = false;
        EXPECT_FALSE(isRenderUiStable(inputs));
    }
}

TEST(PreviewFramePolicyTest, ChromaKeyClearsOnlyAlphaOfExactRgbMatches) {
    using B = std::byte;
    std::vector<B> pixels{B{0x12}, B{0x34}, B{0x56}, B{128}, B{0x12}, B{0x34}, B{0x57}, B{255}};
    auto           expected = pixels;
    expected[3]             = B{0};
    applyChromaKeyRgba(pixels, 0x123456u);
    EXPECT_EQ(pixels, expected);
}

TEST(PreviewFramePolicyTest, BoxDownsampleAveragesEachChannelInPlace) {
    using B = std::byte;
    std::vector<B> pixels{
        B{0}, B{10}, B{20}, B{0}, B{4}, B{14}, B{24}, B{255},
        B{8}, B{18}, B{28}, B{0}, B{12}, B{22}, B{32}, B{255}
    };
    EXPECT_FALSE(boxDownsampleRgba(pixels, 2, 2, 0, 1, pixels));
    EXPECT_FALSE(boxDownsampleRgba(pixels, 2, 2, 3, 1, pixels));
    EXPECT_FALSE(boxDownsampleRgba(pixels, 2, 3, 1, 1, pixels));
    ASSERT_TRUE(boxDownsampleRgba(pixels, 2, 2, 1, 1, pixels));
    EXPECT_EQ(pixels, (std::vector<B>{B{6}, B{16}, B{26}, B{127}}));
}

TEST(PreviewFramePolicyTest, CapturedRowsCheckPitchSkipPaddingAndConvertBgra) {
    using B      = std::byte;
    using Format = CapturePixelFormat;
    std::vector<B> const src{B{1}, B{2}, B{3}, B{4}, B{99}, B{5}, B{6}, B{7}, B{8}, B{99}};
    std::vector<B>       dst;
    EXPECT_FALSE(copyCapturedRowsToRgba(src, 1, 2, 3, Format::Rgba8, dst));
    EXPECT_FALSE(copyCapturedRowsToRgba(src, 1, 2, 6, Format::Rgba8, dst));
    ASSERT_TRUE(copyCapturedRowsToRgba(src, 1, 2, 5, Format::Rgba8, dst));
    EXPECT_EQ(dst, (std::vector<B>{B{1}, B{2}, B{3}, B{4}, B{5}, B{6}, B{7}, B{8}}));
    ASSERT_TRUE(copyCapturedRowsToRgba(src, 1, 2, 5, Format::Bgra8, dst));
    EXPECT_EQ(dst, (std::vector<B>{B{3}, B{2}, B{1}, B{4}, B{7}, B{6}, B{5}, B{8}}));
}

TEST(PreviewFramePolicyTest, NonSpectatorClearsSamplesAndPassesNativePartial) {
    PreviewFrameState state{};
    state.source                   = {.generation = 1, .sessionId = 2, .hasTimeline = true};
    state.worldPause.frozenPartial = 0.75f;
    state.cameraPause.frozenPartial = 0.5f;
    state.camera                   = {.tick = 10, .partial = 0.4f};
    state.entity                   = {.tick = 10, .partial = 0.6f};
    state.initialSubject           = {.tick = 0, .partial = 0.2f};
    state.slowEntity               = true;

    PreviewFrameInputs inputs{};
    inputs.clock         = {.playheadTick = 10, .appliedTick = 10, .effectiveSpeed = 0.5f};
    inputs.source        = {.generation = 1, .sessionId = 2, .following = true, .hasTimeline = true};
    inputs.simPaused     = true;
    inputs.levelPaused   = true;
    inputs.previewPaused = true;
    inputs.nonSpectator  = true;

    auto const out = resolvePreviewFrame(state, inputs, 0.375f);
    EXPECT_FLOAT_EQ(out.worldPartial, 0.375f);
    EXPECT_FALSE(out.worldPaused);
    EXPECT_FALSE(out.cameraPaused);
    EXPECT_FALSE(out.cameraTime);
    EXPECT_FALSE(out.entityTime);
    EXPECT_FALSE(out.followTime);
    EXPECT_EQ(state.source, inputs.source);
    EXPECT_FALSE(state.worldPause.frozenPartial);
    EXPECT_FALSE(state.cameraPause.frozenPartial);
    EXPECT_EQ(state.camera.tick, -1);
    EXPECT_EQ(state.entity.tick, -1);
    EXPECT_EQ(state.initialSubject.tick, -1);
    EXPECT_FALSE(state.slowEntity);

    auto const nonFinite = resolvePreviewFrame(state, inputs, std::numeric_limits<float>::quiet_NaN());
    EXPECT_FLOAT_EQ(nonFinite.worldPartial, 0.0f);
    EXPECT_FALSE(nonFinite.worldPaused);
    EXPECT_FALSE(nonFinite.cameraPaused);
}

TEST_F(WorldDriverTest, EnteringPausedOverrideDoesNotInheritNativeDaylightFraction) {
    join();
    driver.setTimeOfDayOverride(6000.25);
    driver.onPausedChanged(true);
    auto const before = driver.presentation();
    ASSERT_EQ(before.camera.mode, game::CameraMode::NativeFree);
    ASSERT_EQ(before.environment.partialTickOverride, 0.25f);
    driver.setObserverPose({2, 3, 4, 30, 20, 0, 60});
    auto const parked = fake::replayState(ctx).view;
    EXPECT_EQ(parked.camera.mode, game::CameraMode::Override);
    EXPECT_FALSE(parked.environment.partialTickOverride);
}

TEST_F(WorldDriverTest, LeavingPausedFollowDoesNotCarryItsFractionIntoOverride) {
    join();
    driver.setObserverPose({2, 3, 4, 30, 20, 0, 60});
    driver.syncNativeFollowPresentation(42, true, false, false);
    driver.setTimeOfDayOverride(6000.25);
    driver.onPausedChanged(true);
    ASSERT_TRUE(driver.presentation().observer.followActive);
    ASSERT_EQ(driver.presentation().environment.partialTickOverride, 0.25f);
    driver.syncNativeFollowPresentation({}, false, false, false);
    auto const parked = fake::replayState(ctx).view;
    EXPECT_FALSE(parked.observer.followActive);
    EXPECT_EQ(parked.camera.mode, game::CameraMode::Override);
    EXPECT_FALSE(parked.environment.partialTickOverride);
}

TEST_F(WorldDriverTest, PausedWorldTimePreservesParkedFractionOnlyUntilCameraRelease) {
    join();
    driver.setTimeOfDayOverride(6000.25);
    driver.setObserverPose({2, 3, 4, 30, 20, 0, 60});
    auto parked                            = driver.presentation();
    parked.environment.partialTickOverride = 0.75f;
    ASSERT_TRUE(game::isOk(driver.present(driver.sync().activeGuard(), parked)));
    driver.onPausedChanged(true);
    driver.enforceReplayWorldTime();
    auto const frozen = fake::replayState(ctx).view;
    EXPECT_EQ(frozen.camera.mode, game::CameraMode::Override);
    EXPECT_EQ(frozen.environment.partialTickOverride, 0.75f);

    EXPECT_TRUE(driver.clearCameraOverride());
    auto const released = fake::replayState(ctx).view;
    EXPECT_EQ(released.camera.mode, game::CameraMode::NativeFree);
    EXPECT_FALSE(released.environment.partialTickOverride);
    driver.enforceReplayWorldTime();
    EXPECT_EQ(fake::replayState(ctx).view.environment.partialTickOverride, 0.25f);
}

TEST(ReplayCameraControllerTest, ParkedPlayingPreviewReleasesOnceAndTracksPausedNativeMovement) {
    state::editing::model::EditorStateExt project;
    project.totalTicks           = 10;
    auto& track                  = project.cameras.emplace_back();
    track.id                     = "camera";
    track.keysByTick[0].position = {1.0f, 2.0f, 3.0f};
    track.keysByTick[5].position = {5.0f, 2.0f, 3.0f};
    auto const timeline = std::make_shared<keyframe::CameraTimelineEvaluator>(project, track.id);
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);

    ReplayCameraController camera;
    camera.setFullscreenNativeControl(true);
    LivePose         live{1, 2, 3, 30, 10, 70, true, true, true};
    CameraFrameInput input{};
    auto const frame = [&] {
        return camera.evaluateFrame(true, false, ReplaySampleTime{5, 1}, {}, {}, live, {}, {}, {}, input);
    };
    EXPECT_TRUE(frame().applyOverride);
    // The last displayed frame lies between timeline ticks.
    keyframe::CameraRenderState const displayed{4.75f, 2, 3, 30, 10, 0, 70};
    camera.parkPlayingPreviewAt(displayed);
    input.isPaused  = true;
    for (int i = 0; i < 10; ++i) {
        auto const park = frame();
        EXPECT_TRUE(park.applyOverride);
        EXPECT_FALSE(park.clearOverride);
        EXPECT_FLOAT_EQ(park.x, displayed.x);
    }
    live.x             = displayed.x;
    auto const arrived = frame();
    EXPECT_TRUE(arrived.clearOverride);
    EXPECT_FALSE(arrived.applyOverride);
    for (int i = 0; i < 8; ++i) {
        live.x += 1.0f;
        live.yaw += 5.0f;
        auto const out = frame();
        EXPECT_FALSE(out.applyOverride);
        EXPECT_FALSE(out.clearOverride);
        EXPECT_FALSE(keyframe::wasPreviewCameraApplied());
        EXPECT_FLOAT_EQ(camera.freeCamera().x, live.x);
        EXPECT_FLOAT_EQ(camera.freeCamera().yaw, live.yaw);
    }
    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    keyframe::setPreviewCameraApplied(false);
}

TEST_F(WorldDriverTest, WorldExitRestoresTimeWeatherAndSky) {
    join();
    driver.setTimeOfDayOverride(6000.25);
    driver.setWeatherOverride(ReplayWeatherMode::Thunder);
    driver.setSolidSky(true, 0xff0080u);
    driver.enforceReplayWorldTime();
    auto const env = fake::activeWorldEnvironment(ctx);
    ASSERT_TRUE(env);
    EXPECT_EQ(env->timeOfDay, 6000);
    EXPECT_EQ(env->partialTickOverride, 0.25f);
    EXPECT_TRUE(env->stopDaylightCycle);
    EXPECT_TRUE(env->lockWeather);
    EXPECT_EQ(env->rainLevel, 1.0f);
    EXPECT_EQ(env->lightningLevel, 1.0f);
    ASSERT_TRUE(env->solidSkyColor);
    EXPECT_FLOAT_EQ(env->solidSkyColor->x, 1.0f);
    EXPECT_FLOAT_EQ(env->solidSkyColor->y, 0.0f);
    EXPECT_FLOAT_EQ(env->solidSkyColor->z, 128.0f / 255.0f);
    fake::clearTrace(ctx);
    driver.leaveReplayWorld();
    EXPECT_FALSE(fake::activeWorldEnvironment(ctx));
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "applyPresentation"), 1);
}

TEST_F(WorldDriverTest, VisibilityDiffSkipsDuplicatesAndReappliesAfterInvalidation) {
    join();
    model::SceneVisibility visibility;
    visibility.setHidden("entity:42", true);
    visibility.hideParticles = true;
    fake::clearTrace(ctx);
    driver.applyEntityVisibility(visibility, 1);
    driver.applyEntityVisibility(visibility, 1);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "applyPresentation"), 1);
    EXPECT_TRUE(fake::replayState(ctx).view.visibility.scene.hideParticles);
    driver.invalidateEntityVisibility();
    driver.applyEntityVisibility(visibility, 1);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "applyPresentation"), 2);
    driver.clearEntityVisibility();
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.scene.hideParticles);
}

TEST_F(WorldDriverTest, MissingParticleSupportStillAppliesPlayerVisibilityByRuntimeId) {
    join();
    auto caps                    = game::client::capabilities(ctx);
    caps.hideParticles.available = false;
    fake::setCapabilities(ctx, caps);
    game::ActorState actor;
    actor.uniqueId  = 42;
    actor.runtimeId = 73;
    actor.isPlayer  = true;
    fake::setLiveActors(ctx, {actor});
    model::SceneVisibility visibility;
    visibility.setHidden(makeEntityChoice(actor.uniqueId), true);
    visibility.hideParticles = true;
    driver.applyEntityVisibility(visibility, 1);
    driver.applyEntityVisibility(visibility, 1);
    auto const applied = fake::replayState(ctx).view.visibility;
    EXPECT_EQ(applied.hiddenRuntimeIds, std::vector<std::uint64_t>{73});
    EXPECT_FALSE(applied.scene.hideParticles);
    driver.clearEntityVisibility();
    auto const view = fake::replayState(ctx).view;
    EXPECT_TRUE(view.visibility.hiddenRuntimeIds.empty());
    EXPECT_FALSE(view.visibility.scene.hideParticles);
}

TEST_F(WorldDriverTest, MissingPreviewEntityLogsOncePerIntervalAndRetriesWhenAvailable) {
    join();
    driver.setFollowingRecorder(true);
    format::ByteBuffer open;
    open.writeByte(2);
    open.writeByte(0);
    open.writeVarInt(1);
    open.writeVarInt(64);
    open.writeVarInt(3);
    open.writeVarInt64(42);
    auto const missingLogs = [&] {
        return std::ranges::count_if(fake::logMessages(ctx), [](std::string const& message) {
            return message.find("action=skip:entityMissing") != std::string::npos;
        });
    };
    driver.injectGamePacket(ids::ContainerOpen, open.view());
    for (int tick = 1; tick <= 3; ++tick) {
        driver.onTickAdvanced(tick, false);
        driver.afterReplayTickAdvanced(false);
        driver.endClientTick(false);
        EXPECT_FALSE(fake::replayState(ctx).view.visibility.screenPreview);
    }
    EXPECT_EQ(missingLogs(), 1);
    driver.injectGamePacket(ids::ContainerOpen, open.view());
    EXPECT_EQ(missingLogs(), 2);
    game::ActorState actor;
    actor.uniqueId  = 42;
    actor.runtimeId = 73;
    fake::setLiveActors(ctx, {actor});
    driver.onTickAdvanced(4, false);
    driver.afterReplayTickAdvanced(false);
    driver.endClientTick(false);
    EXPECT_TRUE(fake::replayState(ctx).view.visibility.screenPreview);
    EXPECT_EQ(missingLogs(), 2);
}

TEST_F(WorldDriverTest, MissingBlockEntityLogsOnceAndRetriesPreviewWhenAvailable) {
    join();
    driver.setFollowingRecorder(true);
    fake::setBlockEntityPresence(ctx, -3, 64, 7, false);
    format::ByteBuffer open;
    open.writeByte(2);
    open.writeByte(0);
    open.writeVarInt(-3);
    open.writeVarInt(64);
    open.writeVarInt(7);
    open.writeVarInt64(-1);
    driver.injectGamePacket(ids::ContainerOpen, open.view());
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.screenPreview);
    driver.onTickAdvanced(1, false);
    driver.afterReplayTickAdvanced(false);
    driver.endClientTick(false);
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.screenPreview);
    EXPECT_EQ(std::ranges::count_if(fake::logMessages(ctx), [](std::string const& message) {
        return message.find("action=skip:blockEntityMissing") != std::string::npos;
    }), 1);

    fake::setBlockEntityPresence(ctx, -3, 64, 7, true);
    driver.onTickAdvanced(2, false);
    driver.afterReplayTickAdvanced(false);
    driver.endClientTick(false);
    EXPECT_TRUE(fake::replayState(ctx).view.visibility.screenPreview);
}

TEST_F(WorldDriverTest, UnknownBlockEntityAllowsPreviewAndSnapshotPopsResidualScreen) {
    join();
    driver.setFollowingRecorder(true);
    EXPECT_FALSE(driver.isWaitingForScreenClose());
    format::ByteBuffer open;
    open.writeByte(2);
    open.writeByte(0);
    open.writeVarInt(1);
    open.writeVarInt(64);
    open.writeVarInt(3);
    open.writeVarInt64(-1);
    driver.injectGamePacket(ids::ContainerOpen, open.view());
    ASSERT_TRUE(fake::replayState(ctx).view.visibility.screenPreview);
    auto session = game::client::sessionState(ctx);
    session.screenOpen = true;
    session.screenName = "small_chest_screen";
    fake::setSessionState(ctx, session);
    EXPECT_EQ(driver.prepareMutationForSnapshot(), MutationGateStatus::Wait);
    EXPECT_TRUE(driver.isWaitingForScreenClose());
    session = game::client::sessionState(ctx);
    EXPECT_FALSE(session.screenOpen);
    EXPECT_TRUE(session.screenName.empty());
    driver.endClientTick(false);
    EXPECT_EQ(driver.prepareMutationForSnapshot(), MutationGateStatus::Wait);
    setTopScreen("hud_screen", false);
    driver.endClientTick(false);
    EXPECT_EQ(driver.prepareMutationForSnapshot(), MutationGateStatus::Ready);
    EXPECT_FALSE(driver.isWaitingForScreenClose());
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.screenPreview);
}

struct ScreenPreviewOrderHost final : game::IPlatformHost,
                                      game::ICameraPresentationCap,
                                      game::IWorldPacketCap,
                                      game::ITerrainAccessCap {
    explicit ScreenPreviewOrderHost(game::IPlatformHost& target) : base(target) {}

    game::IPlatformHost&       base;
    std::optional<game::Error> presentationFailure;
    bool                       failNextContainerOpen{false};
    bool                       failNextScreenPreviewDisable{false};
    bool                       lastScreenPreview{false};
    std::optional<bool>        sectionReady;
    std::optional<bool>        pendingChunkLoads;
    std::vector<std::string>   events;

    game::Status applyPresentation(game::WorldGuard guard, game::Presentation const& value) override {
        bool const screenPreviewChanged = value.visibility.screenPreview != lastScreenPreview;
        if (screenPreviewChanged) {
            events.push_back(value.visibility.screenPreview ? "screenPreview:true" : "screenPreview:false");
            if (!value.visibility.screenPreview && std::exchange(failNextScreenPreviewDisable, false)) {
                return game::makeError(game::ErrorCode::Unavailable, {}, "screenPreview", "disable failed");
            }
            if (auto error = std::exchange(presentationFailure, std::nullopt)) return *error;
        }
        auto status = base.camera().applyPresentation(guard, value);
        if (game::isOk(status)) lastScreenPreview = value.visibility.screenPreview;
        return status;
    }

    void setReplayDefaultGameType(std::int32_t gameType) noexcept override {
        base.worldPackets().setReplayDefaultGameType(gameType);
    }

    game::Status applyPacket(game::WorldGuard guard, std::uint16_t id, std::string_view payload) override {
        if (id == 49 || id == 50) events.push_back(std::to_string(id) + ":" + std::string(payload));
        if (id == ids::ContainerOpen) {
            events.push_back("packet:ContainerOpen");
            if (std::exchange(failNextContainerOpen, false)) {
                return game::makeError(game::ErrorCode::Failed, {}, "applyPacket", "container open failed");
            }
        }
        return base.worldPackets().applyPacket(guard, id, payload);
    }

    game::Context&                 context() noexcept override { return base.context(); }
    game::Context const&           context() const noexcept override { return std::as_const(base).context(); }
    game::ISystemCap&              system() noexcept override { return base.system(); }
    game::IClientSessionCap&       clientSession() noexcept override { return base.clientSession(); }
    game::IWorldSessionCap&        worldSession() noexcept override { return base.worldSession(); }
    game::IClientPacketCap&        clientPackets() noexcept override { return base.clientPackets(); }
    game::IWorldPacketCap&         worldPackets() noexcept override { return *this; }
    game::IActorAccessCap&         actors() noexcept override { return base.actors(); }
    game::ITerrainAccessCap&       terrain() noexcept override { return *this; }
    game::IPersistentWorldCap&     persistentWorld() noexcept override { return base.persistentWorld(); }
    game::ICameraPresentationCap&  camera() noexcept override { return *this; }
    game::IRenderCap&              render() noexcept override { return base.render(); }
    game::IAudioCap&               audio() noexcept override { return base.audio(); }
    game::Result<game::PlayerPose> readPlayerPose(game::WorldGuard g) override {
        return base.camera().readPlayerPose(g);
    }
    game::Result<game::RenderedCamera> readRenderedCamera(game::WorldGuard g) override {
        return base.camera().readRenderedCamera(g);
    }
    game::Result<float> readRenderedFov(game::WorldGuard g, uint64_t frame) override {
        return base.camera().readRenderedFov(g, frame);
    }
    game::Status setObserverFeet(game::WorldGuard g, model::Vec3 feet, float yaw, float pitch) override {
        return base.camera().setObserverFeet(g, feet, yaw, pitch);
    }
    game::Result<game::Ticket> setServerObserverFeet(
        game::WorldGuard                  g,
        model::Vec3                       feet,
        float                             yaw,
        float                             pitch,
        std::function<void(game::Status)> done
    ) override {
        return base.camera().setServerObserverFeet(g, feet, yaw, pitch, std::move(done));
    }
    game::Status resetMovementCorrection(game::WorldGuard g) override {
        return base.camera().resetMovementCorrection(g);
    }
    game::Status setInputAuthority(game::InputAuthorityState const& state) override {
        return base.camera().setInputAuthority(state);
    }
    game::Status clearParticles(game::WorldGuard g) override { return base.camera().clearParticles(g); }

    game::SubChunkPresence readSubChunkPresence(game::WorldGuard g, game::ColumnKey key, std::int8_t y) override {
        if (sectionReady && key == game::ColumnKey{-1, 0} && y == 4) {
            return {.state = game::SubChunkResidency::Resident, .sectionReady = sectionReady};
        }
        return base.terrain().readSubChunkPresence(g, key, y);
    }
    std::optional<bool> hasPendingChunkLoads(game::WorldGuard g) override {
        return pendingChunkLoads ? pendingChunkLoads : base.terrain().hasPendingChunkLoads(g);
    }
    std::optional<uint64_t> terrainRenderProgress() const noexcept override { return std::nullopt; }
    std::optional<bool> hasBlockEntity(game::WorldGuard g, int x, int y, int z) override {
        return base.terrain().hasBlockEntity(g, x, y, z);
    }
    game::Result<game::WorldSample> sampleWorld(game::WorldGuard g) override { return base.terrain().sampleWorld(g); }
    game::Result<game::BlockPickResult> pickBlock(game::WorldGuard g, game::Vec3 start, game::Vec3 end) override {
        return base.terrain().pickBlock(g, start, end);
    }
    game::Result<std::vector<game::ColumnKey>> enumerateLoadedColumns(
        game::WorldGuard g, game::ColumnKey center, std::int32_t radius
    ) override {
        return base.terrain().enumerateLoadedColumns(g, center, radius);
    }
    game::Result<game::ColumnState> readColumnState(game::WorldGuard g, game::ColumnKey key) override {
        return base.terrain().readColumnState(g, key);
    }
    game::Result<bool> isColumnReadyForInjection(game::WorldGuard g, game::ColumnKey key) override {
        return base.terrain().isColumnReadyForInjection(g, key);
    }
    game::Result<game::SerializedColumn> serializeColumn(game::WorldGuard g, game::ColumnKey key, bool persistent) override {
        return base.terrain().serializeColumn(g, key, persistent);
    }
    game::Status applyLevelChunk(game::WorldGuard g, std::string_view payload) override {
        return base.terrain().applyLevelChunk(g, payload);
    }
    game::Status applySubChunk(game::WorldGuard g, std::string_view payload) override {
        return base.terrain().applySubChunk(g, payload);
    }
    game::Status notifySubChunkLoaded(game::WorldGuard g, game::ColumnKey key, std::int8_t y) override {
        return base.terrain().notifySubChunkLoaded(g, key, y);
    }
    game::Status markChunkDirty(game::WorldGuard g, game::ColumnKey key) override {
        return base.terrain().markChunkDirty(g, key);
    }
    game::Result<game::ColumnLease> retainColumn(game::WorldGuard g, game::ColumnKey key) override {
        return base.terrain().retainColumn(g, key);
    }
    game::Status releaseColumn(game::ColumnLease const& lease) override { return base.terrain().releaseColumn(lease); }
};

using ScreenPreviewOrderTest = BasicWorldDriverTest<ScreenPreviewOrderHost>;

format::ByteBuffer makeContainerOpenPacket(uint8_t containerId, int8_t containerType, int x, int y, int z) {
    format::ByteBuffer open;
    open.writeByte(containerId);
    open.writeByte(static_cast<uint8_t>(containerType));
    open.writeVarInt(x);
    open.writeVarInt(y);
    open.writeVarInt(z);
    open.writeVarInt64(-1);
    return open;
}

std::vector<std::string> containerClosePayloads(game::Context& ctx) {
    std::vector<std::string> payloads;
    for (auto const& packet : fake::traceSentPackets(ctx)) {
        if (packet.packetId == ids::ContainerClose) payloads.push_back(packet.payload);
    }
    return payloads;
}

TEST_F(ScreenPreviewOrderTest, ContinuousPlaybackPumpsPendingInventoryBeforeOpeningChest) {
    join();
    driver.setFollowingRecorder(true);
    driver.onTickAdvanced(1, false);
    ASSERT_TRUE(driver.isReplaySettled());
    driver.injectGamePacket(ReplayScreenPreviewState::kInventorySlotId, "\003slot");
    ASSERT_FALSE(driver.isSeekDrainPending());
    ASSERT_FALSE(driver.chunkInjectionHoldsReplay());
    ASSERT_FALSE(driver.streamer().isSettled());

    driver.injectGamePacket(ids::ContainerOpen, makeContainerOpenPacket(2, 0, 1, 64, 3).view());
    EXPECT_TRUE(driver.telemetry().hasActiveScreenPreview);
    EXPECT_EQ(platform.events, (std::vector<std::string>{"50:\003slot", "screenPreview:true", "packet:ContainerOpen"}));
}

TEST_F(WorldDriverTest, RecordedCloseImmediatelyCancelsUnobservedChestDuringOpenGrace) {
    EXPECT_EQ(ReplayScreenPreviewState::kNativeOpenGraceDuration, std::chrono::seconds(8));
    join();
    driver.setFollowingRecorder(true);
    driver.onTickAdvanced(1, false);
    driver.injectGamePacket(ids::ContainerOpen, makeContainerOpenPacket(2, 0, 1, 64, 3).view());
    driver.onTickAdvanced(2, false);
    ASSERT_TRUE(driver.telemetry().hasActiveScreenPreview);
    ASSERT_FALSE(game::client::sessionState(ctx).screenOpen);

    auto const close = protocol::encodeContainerClose(2, 0, true);
    driver.injectGamePacket(ids::ContainerClose, close);
    EXPECT_FALSE(driver.telemetry().hasActiveScreenPreview);
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.screenPreview);
    EXPECT_EQ(containerClosePayloads(ctx), (std::vector<std::string>{close}));
}

TEST_F(WorldDriverTest, ChestCloseWaitsForIdleHudAndAcknowledgesOnceEvenAfterWaitExpires) {
    join();
    driver.setFollowingRecorder(true);
    driver.injectGamePacket(ids::ContainerOpen, makeContainerOpenPacket(5, 0, 1, 64, 3).view());
    setTopScreen("small_chest_screen", true);
    driver.endClientTick(false);
    ASSERT_TRUE(driver.telemetry().hasActiveScreenPreview);

    // A pending native pop keeps the chest visible beyond the mutation wait budget.
    setTopScreen("small_chest_screen", true, 1);
    ASSERT_EQ(driver.prepareMutationForSnapshot(), MutationGateStatus::Wait);
    std::vector<std::string> expected{protocol::encodeContainerClose(5, 0, true)};
    EXPECT_EQ(containerClosePayloads(ctx), expected);
    for (int i = 0; i < ReplayScreenPreviewState::kMaxCloseWaitTicks; ++i) driver.endClientTick(false);
    EXPECT_EQ(driver.prepareMutationForSnapshot(), MutationGateStatus::Ready);
    EXPECT_EQ(containerClosePayloads(ctx), expected);
    setTopScreen("hud_screen", false, 1);
    driver.endClientTick(false);
    EXPECT_EQ(containerClosePayloads(ctx), expected);
    setTopScreen("hud_screen", false);
    driver.endClientTick(false);
    expected.push_back(protocol::encodeContainerClose(5, -9, false));
    EXPECT_EQ(containerClosePayloads(ctx), expected);
    EXPECT_EQ(driver.telemetry().screenPreviewCloseWaitTicks, 0);
    driver.endClientTick(false);
    EXPECT_EQ(containerClosePayloads(ctx), expected);
}

TEST_F(WorldDriverTest, UnobservedChestAcknowledgesOnFinalIdleWatchTick) {
    join();
    driver.setFollowingRecorder(true);
    driver.injectGamePacket(ids::ContainerOpen, makeContainerOpenPacket(2, 0, 1, 64, 3).view());
    ASSERT_EQ(driver.prepareMutationForSnapshot(), MutationGateStatus::Wait);
    for (int i = 1; i < ReplayScreenPreviewState::kMaxCloseWaitTicks; ++i) driver.endClientTick(false);
    std::vector<std::string> expected{protocol::encodeContainerClose(2, 0, true)};
    EXPECT_EQ(containerClosePayloads(ctx), expected);
    driver.endClientTick(false);
    EXPECT_FALSE(driver.isWaitingForScreenClose());
    expected.push_back(protocol::encodeContainerClose(2, -9, false));
    EXPECT_EQ(containerClosePayloads(ctx), expected);
    driver.endClientTick(false);
    EXPECT_EQ(containerClosePayloads(ctx), expected);
}

TEST_F(WorldDriverTest, OnlyContainerPreviewsRequestKeepOpen) {
    join();
    driver.setFollowingRecorder(true);
    driver.injectGamePacket(ids::ContainerOpen, makeContainerOpenPacket(2, 0, 1, 64, 3).view());
    auto const chest = fake::replayState(ctx).view.visibility;
    ASSERT_TRUE(chest.screenPreview);
    EXPECT_TRUE(chest.containerKeepOpen);

    setTopScreen("small_chest_screen", true);
    driver.endClientTick(false);
    setTopScreen("hud_screen", false);
    driver.endClientTick(false);
    auto const closed = fake::replayState(ctx).view.visibility;
    ASSERT_FALSE(closed.screenPreview);
    EXPECT_FALSE(closed.containerKeepOpen);

    driver.onTickAdvanced(1, false);
    driver.injectGamePacket(ids::ShowModalForm, "\x01\x02{}");
    auto const form = fake::replayState(ctx).view.visibility;
    ASSERT_TRUE(form.screenPreview);
    EXPECT_FALSE(form.containerKeepOpen);
}

TEST_F(WorldDriverTest, ModalPreviewClosesWithoutContainerPackets) {
    join();
    driver.setFollowingRecorder(true);
    driver.injectGamePacket(ids::ShowModalForm, "\x01\x02{}");
    ASSERT_TRUE(driver.telemetry().hasActiveScreenPreview);
    setTopScreen("third_party_server_screen", true);
    driver.endClientTick(false);
    ASSERT_EQ(driver.prepareMutationForSnapshot(), MutationGateStatus::Wait);
    setTopScreen("hud_screen", false);
    driver.endClientTick(false);
    EXPECT_FALSE(driver.isWaitingForScreenClose());
    auto const sent = fake::traceSentPackets(ctx);
    EXPECT_EQ(std::ranges::count(sent, ids::ClientboundCloseScreen, &fake::SentPacket::packetId), 1);
    EXPECT_TRUE(containerClosePayloads(ctx).empty());
}

TEST_F(WorldDriverTest, PausedClientTicksObserveDismissAndCloseWithoutAdvancingReplay) {
    join();
    driver.setFollowingRecorder(true);
    driver.onPausedChanged(true);
    auto const chest = makeContainerOpenPacket(2, 0, 1, 64, 3);
    driver.injectGamePacket(ids::ContainerOpen, chest.view());
    driver.onTickAdvanced(1, false);
    for (int i = 0; i < 6; ++i) driver.endClientTick(true);
    EXPECT_EQ(driver.telemetry().screenPreviewTicks, 6);
    setTopScreen("small_chest_screen", true);
    driver.endClientTick(true);
    setTopScreen("hud_screen", false, -1);
    driver.endClientTick(true);
    EXPECT_TRUE(driver.telemetry().hasActiveScreenPreview);
    setTopScreen("hud_screen", false);
    driver.endClientTick(true);
    EXPECT_FALSE(driver.telemetry().hasActiveScreenPreview);
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.screenPreview);

    driver.syncPreviewAfterSeek();
    ASSERT_TRUE(driver.telemetry().hasActiveScreenPreview);
    ASSERT_EQ(driver.prepareMutationForSnapshot(), MutationGateStatus::Wait);
    driver.endClientTick(true);
    EXPECT_TRUE(driver.isWaitingForScreenClose());
    setTopScreen("small_chest_screen", true);
    driver.endClientTick(true);
    EXPECT_FALSE(game::client::sessionState(ctx).screenOpen);
    EXPECT_TRUE(driver.isWaitingForScreenClose());
    std::vector<std::string> expected{protocol::encodeContainerClose(2, 0, true)};
    EXPECT_EQ(containerClosePayloads(ctx), expected);
    setTopScreen("hud_screen", false);
    driver.endClientTick(true);
    EXPECT_FALSE(driver.isWaitingForScreenClose());
    EXPECT_EQ(driver.telemetry().currentTick, 1);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "popTopScreenIfExpected"), 1);
    expected.push_back(protocol::encodeContainerClose(2, -9, false));
    EXPECT_EQ(containerClosePayloads(ctx), expected);
    driver.endClientTick(true);
    EXPECT_EQ(containerClosePayloads(ctx), expected);
}

TEST_F(WorldDriverTest, UserMenusOnlyBlockMutationsForOneClientTickBudgetWithoutPopping) {
    join();
    for (auto menu : {"inventory_screen", "trade_screen"}) {
        setTopScreen(menu, true);
        for (int i = 0; i < ReplayScreenPreviewState::kMaxCloseWaitTicks; ++i) {
            EXPECT_EQ(driver.prepareMutationForSnapshot(), MutationGateStatus::Wait);
            EXPECT_EQ(driver.prepareMutationForSeek(5, true), MutationGateStatus::Wait);
            EXPECT_EQ(driver.telemetry().screenPreviewCloseWaitTicks, i);
            driver.endClientTick(false);
        }
        EXPECT_FALSE(driver.isWaitingForScreenClose());
        EXPECT_EQ(driver.prepareMutationForSnapshot(), MutationGateStatus::Ready);
        EXPECT_EQ(driver.prepareMutationForSeek(5, true), MutationGateStatus::Ready);
        EXPECT_EQ(game::client::sessionState(ctx).screenName, menu);
        setTopScreen("hud_screen", false);
        driver.endClientTick(false);
        EXPECT_EQ(driver.telemetry().screenPreviewCloseWaitTicks, 0);
    }
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "popTopScreenIfExpected"), 0);
}

TEST_F(ScreenPreviewOrderTest, SeekReopensWithKeepOpenThenOpenerBaselineAndOnlyPastSlots) {
    join();
    driver.setFollowingRecorder(true);
    driver.onSeekRequested(20, false, false);
    driver.onTickAdvanced(10, true);
    driver.injectGamePacket(ids::ContainerOpen, makeContainerOpenPacket(2, 0, 1, 64, 3).view());
    driver.injectGamePacket(49, "\002base");
    driver.onTickAdvanced(15, true);
    driver.injectGamePacket(50, "\002past");
    driver.onTickAdvanced(16, true);
    driver.injectGamePacket(50, "\002atLanding");
    driver.onTickAdvanced(19, true);
    driver.injectGamePacket(50, "\002future");
    driver.streamer().pumpOnGameThread();
    driver.onSeekFinished(20, false);
    driver.onSeekRequested(16, false, false);
    driver.onSeekFinished(16, false);
    platform.events.clear();
    driver.syncPreviewAfterSeek();
    EXPECT_EQ(platform.events, (std::vector<std::string>{
        "screenPreview:true", "packet:ContainerOpen", "49:\002base", "50:\002past"
    }));
}

TEST_F(ScreenPreviewOrderTest, SetScreenPreviewPrecedesContainerOpenAndRollsBackOnFailure) {
    join();
    driver.setFollowingRecorder(true);
    auto const chest = makeContainerOpenPacket(2, 0, 1, 64, 3);

    platform.events.clear();
    platform.failNextContainerOpen = true;
    driver.onTickAdvanced(1, false);
    driver.injectGamePacket(ids::ContainerOpen, chest.view());
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.screenPreview);
    ASSERT_EQ(platform.events.size(), 3u);
    EXPECT_EQ(platform.events[0], "screenPreview:true");
    EXPECT_EQ(platform.events[1], "packet:ContainerOpen");
    EXPECT_EQ(platform.events[2], "screenPreview:false");

    platform.events.clear();
    driver.onTickAdvanced(2, false);
    driver.afterReplayTickAdvanced(false);
    driver.endClientTick(false);
    EXPECT_TRUE(fake::replayState(ctx).view.visibility.screenPreview);
    ASSERT_EQ(platform.events.size(), 2u);
    EXPECT_EQ(platform.events[0], "screenPreview:true");
    EXPECT_EQ(platform.events[1], "packet:ContainerOpen");
}

TEST_F(ScreenPreviewOrderTest, TransientScreenPreviewFailureDoesNotLockTriedOpenTick) {
    join();
    driver.setFollowingRecorder(true);
    auto const chest = makeContainerOpenPacket(2, 0, 1, 64, 3);

    platform.events.clear();
    driver.onTickAdvanced(1, false);
    platform.presentationFailure =
        game::makeError(game::ErrorCode::Unavailable, {}, "screenPreview", "transient failure");
    driver.injectGamePacket(ids::ContainerOpen, chest.view());
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.screenPreview);
    EXPECT_EQ(platform.events, (std::vector<std::string>{"screenPreview:true"}));

    platform.events.clear();
    driver.onTickAdvanced(2, false);
    driver.afterReplayTickAdvanced(false);
    driver.endClientTick(false);
    EXPECT_TRUE(fake::replayState(ctx).view.visibility.screenPreview);
    EXPECT_EQ(platform.events, (std::vector<std::string>{"screenPreview:true", "packet:ContainerOpen"}));
}

TEST_F(ScreenPreviewOrderTest, ChestPreviewRetriesUnreadySectionWithoutMarkingTriedOpenTick) {
    join();
    driver.setFollowingRecorder(true);
    fake::setBlockEntityPresence(ctx, -3, 64, 7, true);
    platform.sectionReady = false;
    platform.events.clear();
    driver.onTickAdvanced(1, false);
    driver.injectGamePacket(ids::ContainerOpen, makeContainerOpenPacket(2, 0, -3, 64, 7).view());
    EXPECT_TRUE(platform.events.empty());
    EXPECT_FALSE(driver.telemetry().hasActiveScreenPreview);
    EXPECT_EQ(driver.telemetry().screenPreviewTriedOpenTick, -1);

    platform.sectionReady = true;
    driver.onTickAdvanced(2, false);
    driver.afterReplayTickAdvanced(false);
    driver.endClientTick(false);
    EXPECT_TRUE(driver.telemetry().hasActiveScreenPreview);
    EXPECT_EQ(driver.telemetry().screenPreviewTriedOpenTick, 1);
    EXPECT_EQ(platform.events, (std::vector<std::string>{"screenPreview:true", "packet:ContainerOpen"}));
}

TEST_F(ScreenPreviewOrderTest, ChestPreviewRetriesAsSoonAsPendingChunkLoadsClear) {
    join();
    driver.setFollowingRecorder(true);
    fake::setBlockEntityPresence(ctx, -3, 64, 7, true);
    platform.sectionReady      = true;
    platform.pendingChunkLoads = true;
    platform.events.clear();
    driver.onTickAdvanced(1, false);
    driver.injectGamePacket(ids::ContainerOpen, makeContainerOpenPacket(2, 0, -3, 64, 7).view());
    driver.onTickAdvanced(2, false);
    driver.afterReplayTickAdvanced(false);
    driver.endClientTick(false);
    EXPECT_TRUE(platform.events.empty());
    EXPECT_FALSE(driver.telemetry().hasActiveScreenPreview);
    EXPECT_EQ(driver.telemetry().screenPreviewTriedOpenTick, -1);

    platform.pendingChunkLoads = false;
    driver.endClientTick(false);
    EXPECT_TRUE(driver.telemetry().hasActiveScreenPreview);
    EXPECT_EQ(driver.telemetry().screenPreviewTriedOpenTick, 1);
    EXPECT_EQ(platform.events, (std::vector<std::string>{"screenPreview:true", "packet:ContainerOpen"}));
}

TEST(ReplayScreenPreviewStateTest, PendingChunkLoadWaitEndsAtFiveSecondsPerOpener) {
    ReplayScreenPreviewState state;
    ReplayScreenPreviewState::Clock::time_point const start{std::chrono::seconds(10)};
    EXPECT_TRUE(state.shouldWaitForChunkLoads(1, start));
    EXPECT_TRUE(state.shouldWaitForChunkLoads(1, start + std::chrono::milliseconds(4999)));
    EXPECT_FALSE(state.shouldWaitForChunkLoads(1, start + std::chrono::seconds(5)));
    EXPECT_FALSE(state.shouldWaitForChunkLoads(1, start + std::chrono::seconds(6)));
    EXPECT_TRUE(state.shouldWaitForChunkLoads(2, start + std::chrono::seconds(6)));
}

TEST_F(ScreenPreviewOrderTest, RollbackFailureRetriesInTickScreenPreview) {
    join();
    driver.setFollowingRecorder(true);
    auto const chest = makeContainerOpenPacket(2, 0, 1, 64, 3);

    platform.events.clear();
    driver.onTickAdvanced(1, false);
    platform.failNextContainerOpen        = true;
    platform.failNextScreenPreviewDisable = true;
    driver.injectGamePacket(ids::ContainerOpen, chest.view());
    EXPECT_TRUE(fake::replayState(ctx).view.visibility.screenPreview);
    EXPECT_EQ(
        platform.events,
        (std::vector<std::string>{"screenPreview:true", "packet:ContainerOpen", "screenPreview:false"})
    );

    setTopScreen("inventory_screen", true);
    platform.events.clear();
    driver.onTickAdvanced(2, false);
    driver.afterReplayTickAdvanced(false);
    driver.endClientTick(false);
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.screenPreview);
    EXPECT_EQ(platform.events, (std::vector<std::string>{"screenPreview:false"}));
    setTopScreen("hud_screen", false);
    platform.events.clear();
    driver.endClientTick(false);
    EXPECT_EQ(platform.events, (std::vector<std::string>{"screenPreview:true", "packet:ContainerOpen"}));
}

TEST_F(WorldDriverTest, PlayerInventoryOpenDoesNotShadowChestAcrossBackwardSeek) {
    join();
    driver.setFollowingRecorder(true);
    auto const chest     = makeContainerOpenPacket(2, 0, 1, 64, 3);
    auto const inventory = makeContainerOpenPacket(0, -1, 0, 0, 0);

    driver.onTickAdvanced(1, false);
    driver.injectGamePacket(ids::ContainerOpen, chest.view());
    ASSERT_TRUE(fake::replayState(ctx).view.visibility.screenPreview);

    driver.onTickAdvanced(3, false);
    driver.injectGamePacket(ids::ContainerOpen, inventory.view());
    EXPECT_TRUE(fake::replayState(ctx).view.visibility.screenPreview);

    setTopScreen("small_chest_screen", true);
    driver.endClientTick(false);
    EXPECT_EQ(driver.prepareMutationForSeek(0, false), MutationGateStatus::Wait);
    setTopScreen("hud_screen", false);
    driver.endClientTick(false);
    ASSERT_EQ(driver.prepareMutationForSeek(0, false), MutationGateStatus::Ready);
    driver.onSeekRequested(0, false, false);
    driver.onSeekFinished(0, true);
    driver.syncPreviewAfterSeek();
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.screenPreview);

    driver.onSeekRequested(4, false, false);
    driver.onSeekFinished(4, true);
    driver.syncPreviewAfterSeek();
    EXPECT_TRUE(fake::replayState(ctx).view.visibility.screenPreview);
    EXPECT_EQ(std::ranges::count_if(fake::logMessages(ctx), [](std::string const& message) {
        return message.find("action=skip:inventory") != std::string::npos;
    }), 0);
}

TEST_F(WorldDriverTest, NonBlockEntityContainerOpensWithoutBlockEntity) {
    join();
    driver.setFollowingRecorder(true);
    fake::setBlockEntityPresence(ctx, 4, 64, 5, false);
    auto const craftingTable = makeContainerOpenPacket(3, 1, 4, 64, 5);
    driver.onTickAdvanced(1, false);
    driver.injectGamePacket(ids::ContainerOpen, craftingTable.view());
    EXPECT_TRUE(fake::replayState(ctx).view.visibility.screenPreview);
}

TEST_F(WorldDriverTest, ListenerAndMemorySoundRespectPauseAndSessionCleanup) {
    join();
    driver.setAudioListenerSample({2, 3, 4, true, true});
    auto const listener = fake::replayState(ctx).listener;
    EXPECT_TRUE(listener.valid);
    EXPECT_TRUE(listener.followingRecorder);
    EXPECT_FLOAT_EQ(listener.x, 2.0f);
    EXPECT_FLOAT_EQ(listener.y, 3.0f);
    EXPECT_FLOAT_EQ(listener.z, 4.0f);
    std::vector<std::uint8_t> const bytes{1, 2, 3};
    ReplayMemorySoundEvent          event;
    event.soundName   = "bell";
    event.contentHash = 17;
    event.is3D        = true;
    event.volume      = 0.5f;
    event.blob        = &bytes;
    ASSERT_TRUE(driver.shouldDispatchMemorySounds());
    driver.dispatchMemorySound(event);
    driver.onPausedChanged(true);
    EXPECT_FALSE(driver.shouldDispatchMemorySounds());
    driver.dispatchMemorySound(event);
    auto const sounds = fake::traceMemorySounds(ctx);
    ASSERT_EQ(sounds.size(), 1u);
    EXPECT_EQ(sounds.front().soundName, "bell");
    EXPECT_EQ(sounds.front().bytes, bytes);
    EXPECT_FLOAT_EQ(sounds.front().volume, 0.5f);
    EXPECT_TRUE(fake::replayState(ctx).memorySoundCache.contains(17));
    driver.requestStop();
    EXPECT_FALSE(fake::replayState(ctx).listener.valid);
}

struct PersistentOutcomeHost final : game::IPlatformHost, game::IPersistentWorldCap {
    explicit PersistentOutcomeHost(game::IPlatformHost& target) : base(target) {}

    struct Call {
        game::WorldGuard                                guard{};
        std::vector<format::PersistentBlockUpdateEntry> updates;
    };

    game::IPlatformHost& base;
    std::vector<Call>    calls;
    std::function<game::Result<game::PersistentBlockApplyOutcome>(
        game::WorldGuard, std::span<format::PersistentBlockUpdateEntry const>
    )>
        handler;

    game::Context&                context() noexcept override { return base.context(); }
    game::Context const&          context() const noexcept override { return std::as_const(base).context(); }
    game::ISystemCap&             system() noexcept override { return base.system(); }
    game::IClientSessionCap&      clientSession() noexcept override { return base.clientSession(); }
    game::IWorldSessionCap&       worldSession() noexcept override { return base.worldSession(); }
    game::IClientPacketCap&       clientPackets() noexcept override { return base.clientPackets(); }
    game::IWorldPacketCap&        worldPackets() noexcept override { return base.worldPackets(); }
    game::IActorAccessCap&        actors() noexcept override { return base.actors(); }
    game::ITerrainAccessCap&      terrain() noexcept override { return base.terrain(); }
    game::IPersistentWorldCap&    persistentWorld() noexcept override { return *this; }
    game::ICameraPresentationCap& camera() noexcept override { return base.camera(); }
    game::IRenderCap&             render() noexcept override { return base.render(); }
    game::IAudioCap&              audio() noexcept override { return base.audio(); }

    game::Result<game::PersistentUpdates> readPersistentUpdates(
        game::WorldGuard g, std::uint16_t id, std::string_view payload
    ) override {
        return base.persistentWorld().readPersistentUpdates(g, id, payload);
    }
    game::Result<game::PersistentBlockApplyOutcome> applyPersistentBlockUpdates(
        game::WorldGuard g, std::span<format::PersistentBlockUpdateEntry const> updates
    ) override {
        calls.push_back({g, {updates.begin(), updates.end()}});
        if (handler) return handler(g, updates);
        return base.persistentWorld().applyPersistentBlockUpdates(g, updates);
    }
    game::Status applyPersistentItemUpdate(
        game::WorldGuard g, format::PersistentItemUpdateEntry const& update
    ) override {
        return base.persistentWorld().applyPersistentItemUpdate(g, update);
    }
};

using PersistentOutcomeTest = BasicWorldDriverTest<PersistentOutcomeHost>;

std::string buildStartGamePayload(int32_t playerGameType, int32_t levelGameType) {
    format::ByteBuffer buf;
    buf.writeVarInt64(-1);
    buf.writeUnsignedVarInt64(1ULL);
    buf.writeVarInt(playerGameType);
    buf.writeFloat(1.0f);
    buf.writeFloat(64.0f);
    buf.writeFloat(-2.0f);
    buf.writeFloat(0.0f);
    buf.writeFloat(90.0f);
    buf.writeUnsignedInt64(7ULL);
    buf.writeByte(0u);
    buf.writeByte(0u);
    buf.writeString("minecraft:plains");
    buf.writeVarInt(0);
    buf.writeVarInt(1);
    buf.writeVarInt(levelGameType);
    buf.writeBool(false);
    buf.writeVarInt(2);
    buf.writeVarInt(0);
    buf.writeVarInt(64);
    buf.writeVarInt(0);
    buf.writeBool(false);
    buf.writeVarInt(0);
    buf.writeBool(false);
    buf.writeBool(false);
    buf.writeBool(false);
    buf.writeVarInt(-1);
    buf.writeUnsignedVarInt(0u);
    buf.writeBool(false);
    buf.writeString("");
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    buf.writeUnsignedVarInt(0u);
    return std::move(buf.mBuffer);
}

TEST_F(WorldDriverTest, PrepareSnapshotConvertsEyeHeightToClampedFeetHeight) {
    join();

    format::PlaybackSnapshotContext snapshot{};
    snapshot.dimensionId        = 1;
    snapshot.dimensionMinHeight = 0;
    snapshot.dimensionMaxHeight = 128;
    snapshot.x                  = 12.5f;
    snapshot.y                  = 65.62f;
    snapshot.z                  = -4.0f;
    ASSERT_EQ(driver.prepareSnapshot(0, snapshot), SnapshotPrepareResult::Deferred);
    auto req = fake::replayState(ctx).dimensionRequest;
    ASSERT_TRUE(req);
    EXPECT_EQ(req->targetDimensionId, 1);
    EXPECT_FLOAT_EQ(req->spawnPos.x, 12.5f);
    EXPECT_FLOAT_EQ(req->spawnPos.y, 64.0f);
    EXPECT_FLOAT_EQ(req->spawnPos.z, -4.0f);

    driver.sync().resetDimensionTracking();
    snapshot.dimensionMinHeight = 16;
    snapshot.y                  = 17.0f; // 17.0 - 1.62 = 15.38 < 16
    ASSERT_EQ(driver.prepareSnapshot(0, snapshot), SnapshotPrepareResult::Deferred);
    req = fake::replayState(ctx).dimensionRequest;
    ASSERT_TRUE(req);
    EXPECT_FLOAT_EQ(req->spawnPos.y, 16.0f);

    driver.sync().resetDimensionTracking();
    snapshot.dimensionId        = 2;
    snapshot.dimensionMinHeight = 0;
    snapshot.dimensionMaxHeight = 256;
    snapshot.y                  = 260.0f; // 260.0 - 1.62 = 258.38 > 255
    ASSERT_EQ(driver.prepareSnapshot(0, snapshot), SnapshotPrepareResult::Deferred);
    req = fake::replayState(ctx).dimensionRequest;
    ASSERT_TRUE(req);
    EXPECT_EQ(req->targetDimensionId, 2);
    EXPECT_FLOAT_EQ(req->spawnPos.y, 255.0f);
}

TEST_F(PersistentOutcomeTest, FlushRequeuesDeferredPreservingGuardAndOrderCountsFailedAndDropsAfterCap) {
    join(Mode::Upgrade);
    auto const guard = driver.sync().activeGuard();
    auto drops = [&] {
        format::ReplayCompatibilityReport report{};
        driver.mergeCompatibilityStats(report);
        return report.droppedBlocks;
    };

    driver.applyPersistentBlockUpdates({
        0,
        {{1, 2, 3, 0, "a"}, {4, 5, 6, 0, "b"}, {7, 8, 9, 0, "c"}}
    });
    driver.applyPersistentBlockUpdates({
        0,
        {{10, 11, 12, 0, "d"}}
    });

    std::size_t flushCall = 0;
    platform.handler = [&](game::WorldGuard, std::span<format::PersistentBlockUpdateEntry const> updates) {
        game::PersistentBlockApplyOutcome outcome;
        ++flushCall;
        if (flushCall == 1) {
            outcome.deferred = {updates[2], updates[0]};
            outcome.failed   = 1;
        } else if (flushCall == 2) {
            outcome.deferred = {updates[0]};
        } else if (flushCall == 4) {
            outcome.applied = updates.size();
        } else {
            outcome.deferred.assign(updates.begin(), updates.end());
        }
        return outcome;
    };

    // Flush 1: batch 1 fails 1 and defers {7, 1}; batch 2 defers {10}.
    static_cast<void>(driver.drainPendingInjection(std::nullopt, false));
    ASSERT_EQ(platform.calls.size(), 2u);
    EXPECT_EQ(platform.calls[0].guard, guard);
    EXPECT_EQ(platform.calls[1].guard, guard);
    EXPECT_EQ(drops(), 1u);
    EXPECT_FALSE(driver.isReplaySettled());

    // Flush 2: preserves guard, batch order, and deferred element order; batch 2 succeeds.
    static_cast<void>(driver.drainPendingInjection(std::nullopt, false));
    ASSERT_EQ(platform.calls.size(), 4u);
    EXPECT_EQ(platform.calls[2].guard, guard);
    ASSERT_EQ(platform.calls[2].updates.size(), 2u);
    EXPECT_EQ(platform.calls[2].updates[0].x, 7);
    EXPECT_EQ(platform.calls[2].updates[1].x, 1);
    EXPECT_EQ(platform.calls[3].guard, guard);
    ASSERT_EQ(platform.calls[3].updates.size(), 1u);
    EXPECT_EQ(platform.calls[3].updates[0].x, 10);
    EXPECT_EQ(drops(), 1u);
    EXPECT_FALSE(driver.isReplaySettled());

    // Flushes 3..120 keep deferring without inflating droppedBlocks or settling.
    for (int flush = 3; flush <= 120; ++flush) {
        static_cast<void>(driver.drainPendingInjection(std::nullopt, false));
        EXPECT_EQ(drops(), 1u);
        EXPECT_FALSE(driver.isReplaySettled());
    }

    // Flush 121 hits kMaxBlockRetries (120), drops the 2 remaining entries, and settles.
    static_cast<void>(driver.drainPendingInjection(std::nullopt, false));
    EXPECT_EQ(drops(), 3u);
    EXPECT_TRUE(driver.isReplaySettled());
    auto const finalCallCount = platform.calls.size();
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Idle);
    EXPECT_EQ(platform.calls.size(), finalCallCount);
}

TEST_F(WorldDriverTest, ObserveStartGameTypePrefersExplicitWorldDefaultGameType) {
    join();

    driver.applyConfigurationPacket(ids::StartGame, buildStartGamePayload(/*playerGameType=*/6, /*levelGameType=*/1));
    EXPECT_EQ(fake::replayState(ctx).replayDefaultGameType, 1);

    driver.applyConfigurationPacket(ids::StartGame, buildStartGamePayload(/*playerGameType=*/5, /*levelGameType=*/2));
    EXPECT_EQ(fake::replayState(ctx).replayDefaultGameType, 2);

    // Non-explicit worldDefaultGameType (5) falls back to explicit player identity gameType (6).
    driver.applyConfigurationPacket(ids::StartGame, buildStartGamePayload(/*playerGameType=*/6, /*levelGameType=*/5));
    EXPECT_EQ(fake::replayState(ctx).replayDefaultGameType, 6);
}

TEST_F(WorldDriverTest, RequestStopClearsSessionFailureAfterCleanup) {
    join();
    driver.onSessionFailure("simulated failure");
    EXPECT_TRUE(driver.telemetry().sessionFailed);
    EXPECT_TRUE(driver.worldState().failed);
    EXPECT_EQ(driver.sync().phase(), WorldSync::Phase::Leaving);

    driver.requestStop();
    EXPECT_FALSE(driver.telemetry().sessionFailed);
    EXPECT_EQ(driver.sync().phase(), WorldSync::Phase::Leaving);

    auto session      = game::client::sessionState(ctx);
    session.inWorld   = false;
    session.leaveDone = true;
    fake::setSessionState(ctx, session);

    driver.tickWorldLifecycle(0.25f);
    ASSERT_EQ(driver.sync().phase(), WorldSync::Phase::CleaningUp);
    for (int i = 0; i < 5 && driver.sync().phase() != WorldSync::Phase::Idle; ++i) {
        driver.tickWorldLifecycle(0.25f);
    }
    EXPECT_EQ(driver.sync().phase(), WorldSync::Phase::Idle);
    EXPECT_FALSE(driver.telemetry().sessionFailed);
    EXPECT_FALSE(driver.worldState().failed);

    // Stopping after a failure raised while already Idle also clears both failure latches.
    driver.onSessionFailure("idle failure");
    EXPECT_TRUE(driver.telemetry().sessionFailed);
    EXPECT_TRUE(driver.worldState().failed);
    driver.requestStop();
    EXPECT_EQ(driver.sync().phase(), WorldSync::Phase::Idle);
    EXPECT_FALSE(driver.telemetry().sessionFailed);
    EXPECT_FALSE(driver.worldState().failed);
}

TEST_F(WorldDriverTest, CleanupWaitsWhileDeleteIsBusyAndCompletesOnOk) {
    playback::testing::ScopedTempDir dir;
    game::StoragePaths               paths;
    paths.worldsRoot = dir.path().string();
    fake::setStoragePaths(ctx, paths);

    join();
    auto const levelId  = game::client::sessionState(ctx).levelId;
    auto const worldDir = dir.path() / levelId;
    std::filesystem::create_directories(worldDir / "db");
    ASSERT_TRUE(std::filesystem::exists(worldDir));

    driver.leaveReplayWorld();
    auto session      = game::client::sessionState(ctx);
    session.inWorld   = false;
    session.leaveDone = true;
    fake::setSessionState(ctx, session);

    fake::failNextCall(ctx, "deleteReplayWorld", game::ErrorCode::Busy, "cache eviction pending");
    driver.sync().tickWorldLifecycle(0.25f);
    ASSERT_EQ(driver.sync().phase(), WorldSync::Phase::CleaningUp);

    // Must not bypass LevelListCache with raw remove_all after 1.0s while Busy.
    for (int i = 0; i < 4; ++i) {
        fake::failNextCall(ctx, "deleteReplayWorld", game::ErrorCode::Busy, "cache eviction pending");
        auto const outcome = driver.sync().tickWorldLifecycle(0.25f);
        EXPECT_FALSE(outcome.justFinishedCleanup);
        EXPECT_EQ(driver.sync().phase(), WorldSync::Phase::CleaningUp);
        EXPECT_TRUE(std::filesystem::exists(worldDir));
        EXPECT_TRUE(fake::replayState(ctx).deletedLevels.empty());
    }

    // Must retain ownership and not run raw remove_all even past kDeleteTimeoutSec while Busy.
    for (int i = 0; i < 120; ++i) {
        fake::failNextCall(
            ctx,
            "deleteReplayWorld",
            game::ErrorCode::Busy,
            (i % 2 == 0) ? "Delete pending" : "Server active: hasLocalServer=true"
        );
        auto const outcome = driver.sync().tickWorldLifecycle(0.25f);
        EXPECT_FALSE(outcome.justFinishedCleanup);
        EXPECT_EQ(driver.sync().phase(), WorldSync::Phase::CleaningUp);
        EXPECT_TRUE(std::filesystem::exists(worldDir));
        EXPECT_TRUE(fake::replayState(ctx).deletedLevels.empty());
    }
    std::string relaunchError;
    EXPECT_FALSE(driver.enterReplayWorld({}, &relaunchError));

    // Must not finish cleanup early on disk removal alone while cache eviction is still Busy.
    std::filesystem::remove_all(worldDir);
    ASSERT_FALSE(std::filesystem::exists(worldDir));
    for (int i = 0; i < 4; ++i) {
        fake::failNextCall(ctx, "deleteReplayWorld", game::ErrorCode::Busy, "cache eviction pending");
        auto const outcome = driver.sync().tickWorldLifecycle(0.25f);
        EXPECT_FALSE(outcome.justFinishedCleanup);
        EXPECT_EQ(driver.sync().phase(), WorldSync::Phase::CleaningUp);
        EXPECT_TRUE(fake::replayState(ctx).deletedLevels.empty());
    }

    auto const outcome = driver.sync().tickWorldLifecycle(0.25f);
    EXPECT_TRUE(outcome.justFinishedCleanup);
    EXPECT_EQ(driver.sync().phase(), WorldSync::Phase::Idle);
    EXPECT_EQ(fake::replayState(ctx).deletedLevels, std::vector<std::string>{levelId});
}

TEST_F(WorldDriverTest, LocalServerBusyRetainsCleanupAndBlocksRelaunchUntilIdle) {
    playback::testing::ScopedTempDir dir;
    game::StoragePaths               paths;
    paths.worldsRoot = dir.path().string();
    fake::setStoragePaths(ctx, paths);

    join();
    auto const levelId  = game::client::sessionState(ctx).levelId;
    auto const worldDir = dir.path() / levelId;
    std::filesystem::create_directories(worldDir / "db");
    ASSERT_TRUE(std::filesystem::exists(worldDir));

    driver.leaveReplayWorld();
    auto session            = game::client::sessionState(ctx);
    session.inWorld         = false;
    session.inServer        = false;
    session.leaveDone       = true;
    session.localServerBusy = false;
    fake::setSessionState(ctx, session);

    // Enter CleaningUp first, then observe localServerBusy returning true during teardown.
    fake::failNextCall(ctx, "deleteReplayWorld", game::ErrorCode::Busy, "Delete pending");
    driver.sync().tickWorldLifecycle(0.25f);
    ASSERT_EQ(driver.sync().phase(), WorldSync::Phase::CleaningUp);

    session.localServerBusy = true;
    fake::setSessionState(ctx, session);
    fake::clearTrace(ctx);

    // Must stay in CleaningUp with no delete dispatch or raw remove_all past kDeleteTimeoutSec.
    for (int i = 0; i < 125; ++i) {
        auto const outcome = driver.sync().tickWorldLifecycle(0.25f);
        EXPECT_FALSE(outcome.justFinishedCleanup);
        EXPECT_EQ(driver.sync().phase(), WorldSync::Phase::CleaningUp);
        EXPECT_TRUE(std::filesystem::exists(worldDir));
        EXPECT_TRUE(fake::replayState(ctx).deletedLevels.empty());
    }
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "deleteReplayWorld"), 0);
    std::string error;
    EXPECT_FALSE(driver.enterReplayWorld({}, &error));

    session.localServerBusy = false;
    fake::setSessionState(ctx, session);
    // FakeGame::deleteReplayWorld does not remove worldDir, so cleanup waits for kDeleteGraceSec (1.0s).
    for (int i = 0; i < 3; ++i) {
        auto const outcome = driver.sync().tickWorldLifecycle(0.25f);
        EXPECT_FALSE(outcome.justFinishedCleanup);
        EXPECT_EQ(driver.sync().phase(), WorldSync::Phase::CleaningUp);
    }
    auto const outcome = driver.sync().tickWorldLifecycle(0.25f);
    EXPECT_TRUE(outcome.justFinishedCleanup);
    EXPECT_EQ(driver.sync().phase(), WorldSync::Phase::Idle);
    EXPECT_EQ(fake::replayState(ctx).deletedLevels, std::vector<std::string>{levelId});
}

TEST_F(WorldDriverTest, CleanupFallsBackToRemoveAllWhenDeleteIsUnavailable) {
    playback::testing::ScopedTempDir dir;
    game::StoragePaths               paths;
    paths.worldsRoot = dir.path().string();
    fake::setStoragePaths(ctx, paths);

    join();
    auto const levelId  = game::client::sessionState(ctx).levelId;
    auto const worldDir = dir.path() / levelId;
    std::filesystem::create_directories(worldDir / "db");
    ASSERT_TRUE(std::filesystem::exists(worldDir));

    driver.leaveReplayWorld();
    auto session      = game::client::sessionState(ctx);
    session.inWorld   = false;
    session.leaveDone = true;
    fake::setSessionState(ctx, session);

    fake::failNextCall(ctx, "deleteReplayWorld", game::ErrorCode::Unavailable, "no llc hooks");
    driver.sync().tickWorldLifecycle(0.25f);
    ASSERT_EQ(driver.sync().phase(), WorldSync::Phase::CleaningUp);

    fake::failNextCall(ctx, "deleteReplayWorld", game::ErrorCode::Unavailable, "no llc hooks");
    auto const outcome = driver.sync().tickWorldLifecycle(0.25f);
    EXPECT_TRUE(outcome.justFinishedCleanup);
    EXPECT_EQ(driver.sync().phase(), WorldSync::Phase::Idle);
    EXPECT_FALSE(std::filesystem::exists(worldDir));
    EXPECT_TRUE(fake::replayState(ctx).deletedLevels.empty());
}

} // namespace
} // namespace playback::core::replay
