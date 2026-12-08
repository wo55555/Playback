#include "playback/core/action/ActionRegistry.h"
#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/core/format/PlaybackArchiveWriter.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/core/recording/RecordingEngine.h"
#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/core/replay/PacketReplaySession.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayClock.h"
#include "playback/core/replay/ReplayEntityRoster.h"
#include "playback/core/replay/ReplayPacketStreamer.h"
#include "playback/core/replay/ReplayWorldLifecycle.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/core/ui/RecordingHudModel.h"
#include "playback/keyframe/CameraTimelineEvaluator.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/platform/io/LibzipArchive.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/IRecordingSession.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"
#include "playback/state/recording/RecordingViewModel.h"

#include <glm/vec4.hpp>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {

int gUnifiedFailureCount = 0;

void unifiedCheck(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL CoreUnifiedEngineTests line " << line << ": " << expr << '\n';
    ++gUnifiedFailureCount;
}

#define UNIFIED_CHECK(expr) unifiedCheck((expr), #expr, __LINE__)

class MockGameRuntime final : public playback::ports::IGameRuntime {
public:
    playback::ports::RuntimeCapabilities          caps{true, true, true, true};
    bool                                          inWorld{true};
    bool                                          inServer{false};
    bool                                          leaveDone{true};
    std::filesystem::path                         worldsRoot;
    playback::ports::LivePose                     livePose{12.5f, 70.0f, -8.25f, 45.0f, -10.0f, 70.0f, true};
    bool                                          packetCaptureEnabled{false};
    bool                                          cameraOverrideActive{false};
    float                                         camX{0.0f}, camY{0.0f}, camZ{0.0f};
    bool                                          thirdPerson{false};
    bool                                          simPaused{false};
    float                                         simTimeScale{1.0f};
    bool                                          isolationActive{false};
    bool                                          isolationJoined{false};
    bool                                          suppressSubTick{false};
    uint64_t                                      subChunkReqCount{0};
    int                                           launchCount{0};
    int                                           leaveCount{0};
    int                                           deleteCount{0};
    std::vector<uint16_t>                         injectedPacketIds;
    std::vector<std::pair<uint16_t, std::string>> injectedPackets;
    std::vector<std::string>                      pendingSubChunkRequests;
    InboundPacketObserver                         observer;

    [[nodiscard]] playback::ports::RuntimeCapabilities capabilities() const noexcept override { return caps; }
    [[nodiscard]] bool                                 isInWorld() const noexcept override { return inWorld; }
    [[nodiscard]] bool                                 isInServer() const noexcept override { return inServer; }
    [[nodiscard]] bool                                 isLeaveWorldDone() const noexcept override { return leaveDone; }
    [[nodiscard]] std::filesystem::path                worldsRootPath() const override { return worldsRoot; }
    [[nodiscard]] playback::ports::LivePose            readLivePose() const override { return livePose; }
    [[nodiscard]] std::vector<playback::ports::WorldEntitySnapshot> queryWorldEntities() const override { return {}; }

    void applyCameraOverride(float x, float y, float z, float, float, float) override {
        cameraOverrideActive = true;
        camX                 = x;
        camY                 = y;
        camZ                 = z;
    }
    void clearCameraOverride() override { cameraOverrideActive = false; }
    void setThirdPerson(bool tp) override { thirdPerson = tp; }
    void setSimulationPaused(bool p) override { simPaused = p; }
    void setSimulationTimeScale(float s) override { simTimeScale = s; }
    void setHudHidden(bool) override {}

    void launchWorldAsync(std::string, std::string, LaunchWorldCallback onResult) override {
        ++launchCount;
        inWorld   = true;
        leaveDone = false;
        if (onResult) onResult(true, {});
    }
    void requestLeaveWorldAsync() override {
        ++leaveCount;
        inWorld   = false;
        leaveDone = true;
    }
    void deleteWorldAsync(std::string levelId, std::filesystem::path root) override {
        ++deleteCount;
        std::error_code ec;
        std::filesystem::remove_all(root / levelId, ec);
    }

    void setInboundPacketObserver(InboundPacketObserver cb) override { observer = std::move(cb); }
    void setPacketCaptureEnabled(bool active) override { packetCaptureEnabled = active; }
    void setReplayIsolation(bool active, bool worldJoined, bool suppressServerSubTick) override {
        isolationActive = active;
        isolationJoined = worldJoined;
        suppressSubTick = suppressServerSubTick;
    }
    void enqueueGameThread(GameThreadTask task) override {
        if (task) task();
    }
    [[nodiscard]] bool injectPacketOnGameThread(uint16_t packetId, std::string_view payload) override {
        injectedPacketIds.push_back(packetId);
        injectedPackets.emplace_back(packetId, std::string(payload));
        return true;
    }
    [[nodiscard]] uint64_t                 subChunkRequestCount() const noexcept override { return subChunkReqCount; }
    [[nodiscard]] std::vector<std::string> takePendingSubChunkRequests() override {
        std::vector<std::string> out;
        out.swap(pendingSubChunkRequests);
        return out;
    }

    void emitInboundPacket(uint16_t packetId, std::string payload) {
        if (observer) observer(packetId, std::move(payload));
    }
};

class ScopedUnifiedHost final : public playback::ports::IPlatformHost {
public:
    explicit ScopedUnifiedHost(std::filesystem::path root)
    : mRoot(std::move(root)),
      mPrevHost(playback::ports::tryPlatformHost()),
      mHadZip(playback::ports::hasZipArchive()),
      mPrevZip(mHadZip ? &playback::ports::zipArchive() : nullptr) {
        playback::ports::setPlatformHost(this);
        playback::ports::setZipArchive(&mZip);
    }

    ~ScopedUnifiedHost() override {
        playback::ports::setZipArchive(mHadZip ? mPrevZip : nullptr);
        playback::ports::setPlatformHost(mPrevHost);
    }

    [[nodiscard]] std::filesystem::path            modDir() const override { return mRoot; }
    [[nodiscard]] std::filesystem::path            dataDir() const override { return mRoot / "data"; }
    [[nodiscard]] std::filesystem::path            configDir() const override { return mRoot / "config"; }
    [[nodiscard]] playback::configuration::Config& config() override { return mConfig; }
    void                                           log(playback::ports::LogLevel, std::string_view) const override {}
    [[nodiscard]] playback::ports::PlatformTraits  traits() const noexcept override { return {}; }
    bool                                           patchVtableSlot(void**, void*, void**) override { return false; }
    void requestFilePick(playback::ports::FilePickRequest, playback::ports::FilePickCallback cb) override {
        if (cb) cb(std::nullopt);
    }
    bool                                       revealPath(std::filesystem::path const&) override { return false; }
    [[nodiscard]] playback::ports::UiFontPaths uiFontPaths() const override { return {}; }
    bool                                       requestDeferredWindowClose(void*) override { return false; }
    [[nodiscard]] std::string                  currentGameVersion() const override { return "1.26.66.1"; }
    [[nodiscard]] int                          currentProtocolVersion() const override { return 944; }

private:
    std::filesystem::path                     mRoot;
    playback::ports::IPlatformHost*           mPrevHost{nullptr};
    bool                                      mHadZip{false};
    playback::ports::IZipArchive*             mPrevZip{nullptr};
    playback::configuration::Config           mConfig;
    playback::platform::io::LibzipArchive mZip;
};

void testRecordingHudModel() {
    using namespace playback::core::ui;

    UNIFIED_CHECK(computeRecordUiState(true, false, false) == RecordUiState::Hidden);
    UNIFIED_CHECK(computeRecordUiState(true, true, false) == RecordUiState::Hidden);
    UNIFIED_CHECK(computeRecordUiState(false, false, false) == RecordUiState::Idle);
    UNIFIED_CHECK(computeRecordUiState(false, true, false) == RecordUiState::Recording);
    UNIFIED_CHECK(computeRecordUiState(false, true, true) == RecordUiState::Paused);

    UNIFIED_CHECK(!isRecordingIndicatorVisible(RecordUiState::Hidden, RecordingIndicatorPosition::TopRight));
    UNIFIED_CHECK(!isRecordingIndicatorVisible(RecordUiState::Idle, RecordingIndicatorPosition::TopRight));
    UNIFIED_CHECK(isRecordingIndicatorVisible(RecordUiState::Recording, RecordingIndicatorPosition::TopRight));
    UNIFIED_CHECK(isRecordingIndicatorVisible(RecordUiState::Paused, RecordingIndicatorPosition::TopLeft));
    UNIFIED_CHECK(!isRecordingIndicatorVisible(RecordUiState::Recording, RecordingIndicatorPosition::Hidden));
    UNIFIED_CHECK(!isRecordingIndicatorVisible(RecordUiState::Recording, RecordingIndicatorPosition::TopRight, true));

    UNIFIED_CHECK(isRecordingIndicatorVisibleAt(
        RecordUiState::Recording,
        RecordingIndicatorPosition::TopRight,
        RecordingIndicatorPosition::TopRight
    ));
    UNIFIED_CHECK(!isRecordingIndicatorVisibleAt(
        RecordUiState::Recording,
        RecordingIndicatorPosition::TopRight,
        RecordingIndicatorPosition::TopLeft
    ));

    UNIFIED_CHECK(formatRecordedDuration(-10) == "00:00");
    UNIFIED_CHECK(formatRecordedDuration(0) == "00:00");
    UNIFIED_CHECK(formatRecordedDuration(125) == "00:06");
    UNIFIED_CHECK(formatRecordedDuration(3661 * 20) == "1:01:01");

    UNIFIED_CHECK(computeRecordingHudSignature(RecordUiState::Idle, RecordingIndicatorPosition::TopRight, 100) == 0);
    int64_t const sigRec =
        computeRecordingHudSignature(RecordUiState::Recording, RecordingIndicatorPosition::TopRight, 40);
    int64_t const sigPause =
        computeRecordingHudSignature(RecordUiState::Paused, RecordingIndicatorPosition::TopRight, 40);
    UNIFIED_CHECK(sigRec > 0 && sigPause > 0 && sigRec != sigPause);
}

void testReplayWorldSpec() {
    using namespace playback::core::replay;

    std::string const id1 = createReplayWorldId();
    std::string const id2 = createReplayWorldId();
    UNIFIED_CHECK(isReplayWorldId(id1));
    UNIFIED_CHECK(isReplayWorldId(id2));
    UNIFIED_CHECK(id1 != id2);
    UNIFIED_CHECK(!isReplayWorldId("MyWorld"));

    ReplayWorldSpec spec{};
    spec.levelName        = "Unit Test Void";
    spec.useVoidGenerator = true;
    spec.platformId       = 7;
    auto const bytes      = buildReplayLevelDatBytes(spec);
    UNIFIED_CHECK(bytes.size() > 32);
    // Bedrock level.dat header: LE uint32 storageVersion = 10, followed by payloadSize
    uint32_t const storageVer = static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8)
                              | (static_cast<uint32_t>(bytes[2]) << 16) | (static_cast<uint32_t>(bytes[3]) << 24);
    uint32_t const payloadLen = static_cast<uint32_t>(bytes[4]) | (static_cast<uint32_t>(bytes[5]) << 8)
                              | (static_cast<uint32_t>(bytes[6]) << 16) | (static_cast<uint32_t>(bytes[7]) << 24);
    UNIFIED_CHECK(storageVer == 10u);
    UNIFIED_CHECK(payloadLen + 8u == bytes.size());

    auto const      tempRoot = std::filesystem::temp_directory_path() / "pb_u5_world_spec_test";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    std::string err;
    UNIFIED_CHECK(createReplayWorldDirectory(tempRoot, id1, spec, err));
    UNIFIED_CHECK(createReplayWorldDirectory(tempRoot, id2, spec, err));
    std::filesystem::create_directories(tempRoot / "normal_user_world", ec);

    auto const staleAll = findStaleReplayWorldIds(tempRoot);
    UNIFIED_CHECK(staleAll.size() == 2);
    auto const staleExcl = findStaleReplayWorldIds(tempRoot, id1);
    UNIFIED_CHECK(staleExcl.size() == 1 && staleExcl[0] == id2);

    std::filesystem::remove_all(tempRoot, ec);
}

void testPassiveWorldCacheAndRecordingEngine() {
    using namespace playback::core;
    using namespace playback::core::recording;

    PassiveWorldCache cache;
    cache.observePacket(protocol::PacketIds::ResourcePacksInfo, "rp_info_v1");
    cache.observePacket(protocol::PacketIds::StartGame, "start_game_v1");
    cache.observePacket(protocol::PacketIds::SetTime, "time_100");
    cache.observePacket(protocol::PacketIds::FullChunkData, "chunk_A");
    cache.observePacket(protocol::PacketIds::FullChunkData, "chunk_A"); // duplicate ignored
    cache.observePacket(protocol::PacketIds::SubChunkPacket, "subchunk_1");
    UNIFIED_CHECK(cache.configCount() == 2); // ResourcePacksInfo + StartGame in epoch 1
    UNIFIED_CHECK(cache.hasSetTime());
    UNIFIED_CHECK(cache.fullChunkCount() == 1);
    UNIFIED_CHECK(cache.subChunkCount() == 1);

    // New ResourcePacksInfo starts a fresh configuration epoch and supersedes prior config packets
    cache.observePacket(protocol::PacketIds::ResourcePacksInfo, "rp_info_v2");
    UNIFIED_CHECK(cache.configCount() == 1);

    auto const      tempRoot = std::filesystem::temp_directory_path() / "pb_u5_recording_engine_test";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    std::filesystem::create_directories(tempRoot / "replays", ec);

    ScopedUnifiedHost host(tempRoot);
    MockGameRuntime   runtime;
    RecordingEngine   engine(runtime, tempRoot / "replays");
    engine.attachPacketObserver();
    UNIFIED_CHECK(runtime.packetCaptureEnabled);

    // Passive packets captured before recording starts
    runtime.emitInboundPacket(protocol::PacketIds::StartGame, "start_game_payload");
    runtime.emitInboundPacket(protocol::PacketIds::FullChunkData, "chunk_payload_0");
    runtime.emitInboundPacket(protocol::PacketIds::SubChunkPacket, "subchunk_payload_0");

    // Provide a fake PNG header thumbnail
    std::vector<uint8_t> const fakePng{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0x01, 0x02};
    engine.setThumbnailCaptureCallback([fakePng]() { return fakePng; });

    std::string err;
    UNIFIED_CHECK(engine.startRecording(&err));
    UNIFIED_CHECK(engine.isRecording());
    UNIFIED_CHECK(!engine.isPaused());

    runtime.emitInboundPacket(protocol::PacketIds::SetTime, "set_time_active");
    engine.onGameTick(2, 1);
    UNIFIED_CHECK(engine.recordedTicks() == 2);

    // Pause blocks ticks and packets
    UNIFIED_CHECK(engine.togglePause());
    UNIFIED_CHECK(engine.isPaused());
    runtime.emitInboundPacket(protocol::PacketIds::SetTime, "ignored_while_paused");
    engine.onGameTick(5, 1);
    UNIFIED_CHECK(engine.recordedTicks() == 2);

    // Resume and tick again
    UNIFIED_CHECK(engine.togglePause());
    UNIFIED_CHECK(!engine.isPaused());
    engine.onGameTick(3, 0);
    UNIFIED_CHECK(engine.recordedTicks() == 5);

    std::filesystem::path savedPath;
    UNIFIED_CHECK(engine.stopAndSave(&savedPath, &err));
    UNIFIED_CHECK(!engine.isRecording());
    UNIFIED_CHECK(std::filesystem::is_regular_file(savedPath));

    // Verify saved .playback via shared PlaybackArchiveReader + ZIP thumbnail
    format::PlaybackArchiveReader reader;
    UNIFIED_CHECK(reader.open(playback::ports::zipArchive(), savedPath, &err));
    UNIFIED_CHECK(reader.meta().totalTicks == 5);
    UNIFIED_CHECK(reader.meta().gameVersion == "1.26.66.1");
    UNIFIED_CHECK(reader.meta().protocolVersion == 944u);

    auto const thumbOpt = playback::ports::zipArchive().readEntry(savedPath, "icon.png", 1024u * 1024u, &err);
    UNIFIED_CHECK(thumbOpt.has_value());
    if (thumbOpt) {
        std::vector<uint8_t> const thumbBytes(thumbOpt->begin(), thumbOpt->end());
        UNIFIED_CHECK(thumbBytes == fakePng);
    }

    // Verify discard path writes nothing and resets state
    UNIFIED_CHECK(engine.startRecording(&err));
    engine.onGameTick(4, 0);
    UNIFIED_CHECK(engine.recordedTicks() == 4);
    UNIFIED_CHECK(engine.discard());
    UNIFIED_CHECK(!engine.isRecording());
    UNIFIED_CHECK(engine.recordedTicks() == 0);

    engine.detachPacketObserver();
    std::filesystem::remove_all(tempRoot, ec);
}

void testRecordingPendingAndWorldExit() {
    using namespace playback::core;
    using namespace playback::core::recording;

    auto const      tempRoot   = std::filesystem::temp_directory_path() / "pb_u5_recording_pending_exit_test";
    auto const      replaysDir = tempRoot / "replays";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    std::filesystem::create_directories(replaysDir, ec);

    auto findStagingFiles = [&]() {
        std::vector<std::filesystem::path> files;
        for (auto const& entry : std::filesystem::directory_iterator(replaysDir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            auto const fname = entry.path().filename().string();
            if (fname.rfind(".pending_", 0) == 0 && entry.path().extension() == ".playback") {
                files.push_back(entry.path());
            }
        }
        return files;
    };

    ScopedUnifiedHost host(tempRoot);
    MockGameRuntime   runtime;
    runtime.inWorld = true;
    RecordingEngine engine(runtime, replaysDir);
    engine.attachPacketObserver();

    std::string err;

    // 1. finishToPending() creates hidden staging file and enters pending state
    UNIFIED_CHECK(engine.startRecording(&err));
    runtime.emitInboundPacket(protocol::PacketIds::SetTime, "set_time_pending_1");
    engine.onGameTick(3, 1);
    UNIFIED_CHECK(engine.finishToPending(&err));
    UNIFIED_CHECK(!engine.isRecording());
    UNIFIED_CHECK(engine.hasPendingRecording());
    std::string const defaultName1 = engine.pendingRecordingName();
    UNIFIED_CHECK(!defaultName1.empty());
    auto const stagingAfterFinish = findStagingFiles();
    UNIFIED_CHECK(stagingAfterFinish.size() == 1);
    std::filesystem::path const stagingPath1 = stagingAfterFinish.front();
    UNIFIED_CHECK(std::filesystem::is_regular_file(stagingPath1));

    // 2. savePendingRecording("My Custom Replay") updates metadata.json, moves file, removes staging, clears pending
    std::filesystem::path savedCustomPath;
    UNIFIED_CHECK(engine.savePendingRecording("  My Custom Replay  ", &savedCustomPath, &err));
    UNIFIED_CHECK(!engine.hasPendingRecording());
    UNIFIED_CHECK(engine.pendingRecordingName().empty());
    UNIFIED_CHECK(!std::filesystem::exists(stagingPath1, ec));
    UNIFIED_CHECK(savedCustomPath.filename() == "My Custom Replay.playback");
    UNIFIED_CHECK(std::filesystem::is_regular_file(savedCustomPath));
    {
        format::PlaybackArchiveReader reader;
        UNIFIED_CHECK(reader.open(playback::ports::zipArchive(), savedCustomPath, &err));
        UNIFIED_CHECK(reader.meta().name == "My Custom Replay");
        UNIFIED_CHECK(reader.meta().totalTicks == 3);
    }

    // 3. finishToPending() -> discardPendingRecording() deletes staging file and clears pending
    UNIFIED_CHECK(engine.startRecording(&err));
    engine.onGameTick(2, 0);
    UNIFIED_CHECK(engine.finishToPending(&err));
    UNIFIED_CHECK(engine.hasPendingRecording());
    auto const stagingBeforeDiscard = findStagingFiles();
    UNIFIED_CHECK(stagingBeforeDiscard.size() == 1);
    UNIFIED_CHECK(engine.discardPendingRecording());
    UNIFIED_CHECK(!engine.hasPendingRecording());
    UNIFIED_CHECK(!std::filesystem::exists(stagingBeforeDiscard.front(), ec));
    UNIFIED_CHECK(findStagingFiles().empty());

    // 4. onWorldExited() while recording auto-saves a .playback archive and clears isRecording()
    UNIFIED_CHECK(engine.startRecording(&err));
    engine.onGameTick(4, 0);
    runtime.inWorld = false;
    engine.onWorldExited();
    UNIFIED_CHECK(!engine.isRecording());
    UNIFIED_CHECK(!engine.hasPendingRecording());
    std::filesystem::path const autoSavedActive = engine.lastSavedPath();
    UNIFIED_CHECK(!autoSavedActive.empty());
    UNIFIED_CHECK(std::filesystem::is_regular_file(autoSavedActive));
    {
        format::PlaybackArchiveReader reader;
        UNIFIED_CHECK(reader.open(playback::ports::zipArchive(), autoSavedActive, &err));
        UNIFIED_CHECK(reader.meta().totalTicks == 4);
    }

    // 5. onWorldExited() while pending auto-saves under default timestamp name and clears hasPendingRecording()
    runtime.inWorld = true;
    UNIFIED_CHECK(engine.startRecording(&err));
    engine.onGameTick(6, 0);
    UNIFIED_CHECK(engine.finishToPending(&err));
    std::string const defaultName5 = engine.pendingRecordingName();
    UNIFIED_CHECK(engine.hasPendingRecording());
    runtime.inWorld = false;
    engine.onWorldExited();
    UNIFIED_CHECK(!engine.hasPendingRecording());
    UNIFIED_CHECK(findStagingFiles().empty());
    std::filesystem::path const autoSavedPending = engine.lastSavedPath();
    UNIFIED_CHECK(!autoSavedPending.empty());
    UNIFIED_CHECK(std::filesystem::is_regular_file(autoSavedPending));
    {
        format::PlaybackArchiveReader reader;
        UNIFIED_CHECK(reader.open(playback::ports::zipArchive(), autoSavedPending, &err));
        UNIFIED_CHECK(reader.meta().name == defaultName5);
        UNIFIED_CHECK(reader.meta().totalTicks == 6);
    }

    engine.detachPacketObserver();
    std::filesystem::remove_all(tempRoot, ec);
}

void testReplayClockAndCamera() {
    using namespace playback::core::replay;

    UNIFIED_CHECK(std::fabs(ReplayClock::snapPlaybackSpeed(1.05f) - 1.0f) < 0.001f);
    UNIFIED_CHECK(std::fabs(ReplayClock::stepPlaybackSpeed(1.0f, 1) - 2.0f) < 0.001f);
    UNIFIED_CHECK(std::fabs(ReplayClock::stepPlaybackSpeed(1.0f, -1) - 0.5f) < 0.001f);

    ReplayClock clock;
    clock.reset(10, false);
    auto const adv1 = clock.advanceFrame(0.15f); // 3 ticks at 20 TPS
    UNIFIED_CHECK(adv1.steps == 3 && !adv1.wrappedToStart);
    UNIFIED_CHECK(clock.currentTick() == 3);

    clock.setPaused(true);
    auto const advPaused = clock.advanceFrame(0.5f);
    UNIFIED_CHECK(advPaused.steps == 0 && clock.currentTick() == 3);

    clock.setPaused(false);
    // advanceFrame clamps dtSeconds to 0.25s (5 ticks at 1x) to guard against frame hitches.
    auto const advMid  = clock.advanceFrame(0.25f); // 3 -> 8
    auto const advWrap = clock.advanceFrame(0.25f); // 8 -> wraps past 10
    UNIFIED_CHECK(advMid.steps == 5 && !advMid.wrappedToStart);
    UNIFIED_CHECK(advWrap.wrappedToStart);
    UNIFIED_CHECK(clock.currentTick() >= 0 && clock.currentTick() < 10);

    ReplayCameraController cam;
    cam.seedFreeCamera(10.0f, 75.0f, -5.0f, 0.0f, 0.0f, 70.0f);
    cam.adjustFreeCamera(1.0f, 0.0f, 0.5f, 15.0f, -5.0f);
    auto const freePose = cam.freeCamera();
    UNIFIED_CHECK(freePose.y > 75.0f);
    UNIFIED_CHECK(std::fabs(freePose.yaw - 15.0f) < 0.01f);

    cam.adjustThirdPersonOrbit(30.0f, 10.0f, 2.0f);
    auto const orb = cam.thirdPersonOrbitSnapshot();
    UNIFIED_CHECK(std::fabs(orb.yaw - 30.0f) < 0.01f);
    UNIFIED_CHECK(orb.distance > 4.0f);
    cam.resetThirdPersonOrbit();
    UNIFIED_CHECK(std::fabs(cam.thirdPersonOrbitSnapshot().yaw) < 0.01f);

    // Editor overlay -> applies camera override; fullscreen native -> clears override
    playback::ports::LivePose live{1.0f, 70.0f, 2.0f, 20.0f, 5.0f, 70.0f, true};
    auto const                outEditor = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, live);
    UNIFIED_CHECK(outEditor.applyOverride && !outEditor.clearOverride);
    cam.setFullscreenNativeControl(true);
    auto const outNative = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, live);
    UNIFIED_CHECK(!outNative.applyOverride && outNative.clearOverride);

    // Fullscreen native with suppressTimelinePreview=true keeps native control free even when a camera timeline covers
    // the playhead (both in replay and live sessions), syncing livePose into freePose and lastPreviewPose.
    playback::state::editing::model::EditorStateExt project;
    project.totalTicks = 200;
    playback::state::editing::model::CameraEntity cameraTrack;
    cameraTrack.id   = "cam_1";
    cameraTrack.name = "Camera 1";
    playback::state::editing::model::Clip clip;
    clip.id      = "clip_1";
    clip.inTick  = 0;
    clip.outTick = 200;
    cameraTrack.clips.push_back(clip);
    playback::state::editing::model::CameraKeyframe kf;
    kf.position = {100.0f, 90.0f, -40.0f};
    kf.yaw      = 125.0f;
    kf.pitch    = -15.0f;
    kf.fov      = 55.0f;
    cameraTrack.keysByTick.emplace(0, kf);
    project.cameras.push_back(std::move(cameraTrack));

    auto const timeline = std::make_shared<playback::keyframe::CameraTimelineEvaluator>(project, std::string("cam_1"));
    playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

    ReplaySampleTime const sampleTick{20, 1};
    cam.setFullscreenNativeControl(false, false);
    auto const outTimelineDocked = cam.evaluateFrame(true, false, sampleTick, std::nullopt, {}, live);
    UNIFIED_CHECK(outTimelineDocked.applyOverride && !outTimelineDocked.clearOverride);
    UNIFIED_CHECK(std::fabs(outTimelineDocked.x - 100.0f) < 0.01f);
    UNIFIED_CHECK(playback::keyframe::wasPreviewCameraApplied());

    playback::ports::LivePose const flownLive{25.5f, 82.0f, -14.25f, 64.0f, -8.5f, 70.0f, true};
    cam.setFullscreenNativeControl(true, true);
    auto const outFlySuppressed = cam.evaluateFrame(true, false, sampleTick, std::nullopt, {}, flownLive);
    UNIFIED_CHECK(outFlySuppressed.clearOverride && !outFlySuppressed.applyOverride);
    UNIFIED_CHECK(!playback::keyframe::wasPreviewCameraApplied());
    auto const syncedFree = cam.freeCamera();
    UNIFIED_CHECK(std::fabs(syncedFree.x - 25.5f) < 0.01f && std::fabs(syncedFree.y - 82.0f) < 0.01f);
    UNIFIED_CHECK(std::fabs(syncedFree.z - (-14.25f)) < 0.01f && std::fabs(syncedFree.yaw - 64.0f) < 0.01f);
    auto const lastPreview = playback::keyframe::takeLastPreviewPose();
    UNIFIED_CHECK(lastPreview.has_value() && std::fabs(lastPreview->x - 25.5f) < 0.01f);

    // Live session with fullscreen native + suppressTimelinePreview=true also yields native free control.
    playback::ports::LivePose const liveFlown{31.0f, 84.0f, -9.0f, 72.0f, -4.0f, 70.0f, true};
    auto const                      outLiveFly = cam.evaluateFrame(true, true, sampleTick, std::nullopt, {}, liveFlown);
    UNIFIED_CHECK(!outLiveFly.applyOverride && !playback::keyframe::wasPreviewCameraApplied());
    UNIFIED_CHECK(std::fabs(cam.freeCamera().x - 31.0f) < 0.01f);

    // Turning preview back ON inside fullscreen re-engages the timeline camera override.
    cam.setFullscreenNativeControl(true, false);
    auto const outFlyPreviewOn = cam.evaluateFrame(true, false, sampleTick, std::nullopt, {}, liveFlown);
    UNIFIED_CHECK(outFlyPreviewOn.applyOverride && !outFlyPreviewOn.clearOverride);
    UNIFIED_CHECK(playback::keyframe::wasPreviewCameraApplied());
    UNIFIED_CHECK(std::fabs(outFlyPreviewOn.x - 100.0f) < 0.01f);

    playback::keyframe::clearCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);
    playback::keyframe::setPreviewCameraApplied(false);

    // Native free control: programmatic camera changes (parkObserver / teleportToAnchor) push a one-shot
    // override until livePose catches up (or at most 6 frames), then release override so native controls resume.
    cam.setFullscreenNativeControl(true, true);
    playback::ports::LivePose const staleLive{10.0f, 70.0f, 10.0f, 0.0f, 0.0f, 70.0f, true};
    cam.parkObserver({250.0f, 95.0f, -120.0f, -45.0f, 12.0f, 0.0f, 65.0f});
    auto const syncPush1 = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, staleLive);
    UNIFIED_CHECK(syncPush1.applyOverride && !syncPush1.clearOverride);
    UNIFIED_CHECK(std::fabs(syncPush1.x - 250.0f) < 0.01f && std::fabs(syncPush1.y - 95.0f) < 0.01f);
    UNIFIED_CHECK(std::fabs(syncPush1.yaw - (-45.0f)) < 0.01f);

    // Once livePose reflects the target pose, override clears and subsequent native movement is tracked.
    playback::ports::LivePose const caughtUpLive{250.01f, 95.0f, -119.99f, -44.8f, 12.1f, 65.0f, true};
    auto const                      syncClear = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, caughtUpLive);
    UNIFIED_CHECK(!syncClear.applyOverride && syncClear.clearOverride);

    playback::ports::LivePose const movedNativeLive{255.0f, 96.0f, -115.0f, -30.0f, 8.0f, 65.0f, true};
    auto const                      nativeTrack = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, movedNativeLive);
    UNIFIED_CHECK(!nativeTrack.applyOverride && !nativeTrack.clearOverride);
    UNIFIED_CHECK(std::fabs(cam.freeCamera().x - 255.0f) < 0.01f);
    UNIFIED_CHECK(std::fabs(cam.freeCamera().yaw - (-30.0f)) < 0.01f);

    // Budget cap: if livePose never catches up, teleportToAnchor stops pushing after 6 frames and clears override.
    cam.teleportToAnchor({400.0f, 80.0f, 200.0f, 90.0f, 0.0f, 0.0f, 70.0f});
    for (int i = 0; i < 6; ++i) {
        auto const pushFrame = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, movedNativeLive);
        UNIFIED_CHECK(pushFrame.applyOverride && !pushFrame.clearOverride);
    }
    auto const capClear = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, movedNativeLive);
    UNIFIED_CHECK(!capClear.applyOverride && capClear.clearOverride);
}

void testReplayWorldLifecycleAndPacketSession() {
    using namespace playback::core;
    using namespace playback::core::recording;
    using namespace playback::core::replay;

    UNIFIED_CHECK(ReplayPacketStreamer::shouldInjectReplayPacket(protocol::PacketIds::FullChunkData));
    UNIFIED_CHECK(ReplayPacketStreamer::shouldInjectReplayPacket(protocol::PacketIds::SubChunkPacket));
    UNIFIED_CHECK(
        !ReplayPacketStreamer::shouldInjectReplayPacket(protocol::PacketIds::MovePlayer, /*isSnapshot=*/true)
    );
    UNIFIED_CHECK(
        ReplayPacketStreamer::shouldInjectReplayPacket(protocol::PacketIds::MovePlayer, /*isSnapshot=*/false)
    );
    UNIFIED_CHECK(!ReplayPacketStreamer::shouldInjectReplayPacket(protocol::PacketIds::StartGame));
    UNIFIED_CHECK(!ReplayPacketStreamer::shouldInjectReplayPacket(protocol::PacketIds::Disconnect));

    auto const      tempRoot = std::filesystem::temp_directory_path() / "pb_u5_packet_session_test";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    std::filesystem::create_directories(tempRoot / "replays", ec);
    std::filesystem::create_directories(tempRoot / "worlds", ec);

    ScopedUnifiedHost host(tempRoot);
    MockGameRuntime   runtime;
    runtime.worldsRoot = tempRoot / "worlds";
    runtime.inWorld    = true;

    // 1. Record a real .playback archive with RecordingEngine including a valid Cereal SubChunkPacket
    RecordingEngine recorder(runtime, tempRoot / "replays");
    recorder.attachPacketObserver();
    runtime.emitInboundPacket(protocol::PacketIds::StartGame, "sg_payload");
    runtime.emitInboundPacket(protocol::PacketIds::FullChunkData, "chunk_0");

    format::ByteBuffer recordedSubChunk;
    recordedSubChunk.writeByte(0u);
    recordedSubChunk.writeVarInt(0);
    recordedSubChunk.writeUnsignedInt(static_cast<uint32_t>(int32_t{0}));
    recordedSubChunk.writeUnsignedInt(static_cast<uint32_t>(int32_t{4}));
    recordedSubChunk.writeUnsignedInt(static_cast<uint32_t>(int32_t{0}));
    recordedSubChunk.writeUnsignedVarInt(1u);
    recordedSubChunk.writeByte(static_cast<uint8_t>(int8_t{0}));
    recordedSubChunk.writeByte(static_cast<uint8_t>(int8_t{0}));
    recordedSubChunk.writeByte(static_cast<uint8_t>(int8_t{0}));
    recordedSubChunk.writeByte(1u); // Success
    recordedSubChunk.writeByte(1u); // hasSerialized
    recordedSubChunk.writeString(std::string_view("\x09\x00\x01\x02", 4));
    recordedSubChunk.writeByte(0u); // heightMapType
    recordedSubChunk.writeByte(0u); // hasHeightMap
    recordedSubChunk.writeByte(0u); // renderHeightMapType
    recordedSubChunk.writeByte(0u); // hasRenderHeightMap
    recordedSubChunk.writeByte(0u); // hasBlobId
    runtime.emitInboundPacket(protocol::PacketIds::SubChunkPacket, std::string(recordedSubChunk.view()));

    std::string err;
    UNIFIED_CHECK(recorder.startRecording(&err));
    runtime.emitInboundPacket(protocol::PacketIds::SetTime, "set_time_1");
    recorder.onGameTick(20, 1);
    recorder.onGameTick(20, 0);
    std::filesystem::path savedPath;
    UNIFIED_CHECK(recorder.stopAndSave(&savedPath, &err));
    recorder.detachPacketObserver();

    // 2. Replay that archive end-to-end through PacketReplaySession
    PacketReplaySession session(runtime);
    UNIFIED_CHECK(session.start(savedPath));
    UNIFIED_CHECK(session.isActive());
    UNIFIED_CHECK(session.isReplayWorldTransitioning());
    UNIFIED_CHECK(runtime.leaveCount == 1); // left existing world first

    // Advance through LeavingExistingWorld settle (0.4s) -> LaunchingWorld -> settle (0.5s) -> InReplayWorld
    for (int i = 0; i < 15 && !session.hasJoinedReplayWorld(); ++i) {
        session.tickFrame(0.1f);
    }
    UNIFIED_CHECK(session.hasJoinedReplayWorld());
    UNIFIED_CHECK(runtime.launchCount == 1);
    UNIFIED_CHECK(runtime.isolationActive && runtime.isolationJoined && runtime.suppressSubTick);

    // Phase 1 injects FullChunkData + SetTime; then send a real Cereal SubChunkRequestPacket
    format::ByteBuffer subReq;
    subReq.writeVarInt(0);
    subReq.writeUnsignedInt(static_cast<uint32_t>(int32_t{0}));
    subReq.writeUnsignedInt(static_cast<uint32_t>(int32_t{4}));
    subReq.writeUnsignedInt(static_cast<uint32_t>(int32_t{0}));
    subReq.writeUnsignedVarInt(2u);
    subReq.writeByte(static_cast<uint8_t>(int8_t{0}));
    subReq.writeByte(static_cast<uint8_t>(int8_t{0}));
    subReq.writeByte(static_cast<uint8_t>(int8_t{0}));
    subReq.writeByte(static_cast<uint8_t>(int8_t{1}));
    subReq.writeByte(static_cast<uint8_t>(int8_t{0}));
    subReq.writeByte(static_cast<uint8_t>(int8_t{0}));

    runtime.subChunkReqCount = 1;
    runtime.pendingSubChunkRequests.push_back(std::string(subReq.view()));
    for (int i = 0; i < 4; ++i) {
        session.tickFrame(0.1f);
    }
    // Re-sending the exact same SubChunkRequestPacket must be ignored (once-per-subchunk guarantee)
    runtime.subChunkReqCount = 2;
    runtime.pendingSubChunkRequests.push_back(std::string(subReq.view()));
    for (int i = 0; i < 4; ++i) {
        session.tickFrame(0.1f);
    }

    bool        sawFullChunk  = false;
    std::size_t subChunkCount = 0;
    std::string subChunkReply;
    for (auto const& [pid, payload] : runtime.injectedPackets) {
        if (pid == protocol::PacketIds::FullChunkData) sawFullChunk = true;
        if (pid == protocol::PacketIds::SubChunkPacket) {
            ++subChunkCount;
            subChunkReply = payload;
        }
    }
    UNIFIED_CHECK(sawFullChunk);
    UNIFIED_CHECK(subChunkCount == 1u);
    std::vector<protocol::IndexedSubChunkEntry> replyEntries;
    UNIFIED_CHECK(protocol::parseSubChunkPacketEntries(subChunkReply, replyEntries));
    UNIFIED_CHECK(replyEntries.size() == 2u);
    if (replyEntries.size() == 2u) {
        UNIFIED_CHECK((replyEntries[0].coord == protocol::SubChunkCoord{0, 0, 4, 0}));
        UNIFIED_CHECK(
            !replyEntries[0].rawTailAfterOffset.empty()
            && static_cast<uint8_t>(replyEntries[0].rawTailAfterOffset[0]) == 1u
        );
        UNIFIED_CHECK((replyEntries[1].coord == protocol::SubChunkCoord{0, 1, 4, 0}));
        UNIFIED_CHECK(replyEntries[1].rawTailAfterOffset == std::string("\x06\x00\x00\x00\x00\x00\x00", 7));
    }
    UNIFIED_CHECK(runtime.cameraOverrideActive);

    // Seek + Stop + World cleanup
    session.requestSeek(2);
    UNIFIED_CHECK(session.getCurrentTick() == 2);
    session.requestStop();
    UNIFIED_CHECK(!session.hasJoinedReplayWorld());
    for (int i = 0; i < 25; ++i) {
        session.tickFrame(0.1f);
    }
    UNIFIED_CHECK(!session.isActive());
    UNIFIED_CHECK(!session.isReplayWorldTransitioning());
    UNIFIED_CHECK(runtime.deleteCount == 1);
    UNIFIED_CHECK(findStaleReplayWorldIds(runtime.worldsRoot).empty());

    // 2b. Delayed valid pose at startRecording must refresh create_local_player, and legacy origin AddPlayer gets
    // teleported.
    {
        MockGameRuntime delayedRt;
        delayedRt.worldsRoot = tempRoot / "worlds";
        delayedRt.inWorld    = true;
        delayedRt.livePose   = playback::ports::LivePose{0.0f, 72.0f, 0.0f, 0.0f, 0.0f, 70.0f, false};
        RecordingEngine delayedRec(delayedRt, tempRoot / "replays");
        delayedRec.attachPacketObserver();
        UNIFIED_CHECK(delayedRec.startRecording(&err));
        delayedRt.livePose = playback::ports::LivePose{-526.24f, 64.62f, -125.23f, 90.0f, 0.0f, 70.0f, true};
        delayedRec.onGameTick(1, 0);
        std::filesystem::path delayedPath;
        UNIFIED_CHECK(delayedRec.stopAndSave(&delayedPath, &err));
        delayedRec.detachPacketObserver();

        ReplayPacketStreamer streamer;
        UNIFIED_CHECK(streamer.openArchive(delayedPath, &err));
        UNIFIED_CHECK(streamer.primeInitialSnapshot(0, &err));
        auto const batch                  = streamer.popNextInjectBatch();
        bool       sawPositionedAddPlayer = false;
        for (auto const& pkt : batch) {
            if (pkt.packetId == protocol::PacketIds::AddPlayer) {
                auto const hdr = protocol::parseAddPlayerHeader(pkt.payload);
                UNIFIED_CHECK(hdr.has_value());
                if (hdr) {
                    UNIFIED_CHECK(std::abs(hdr->x - (-526.24f)) < 1e-2f);
                    UNIFIED_CHECK(std::abs(hdr->z - (-125.23f)) < 1e-2f);
                    sawPositionedAddPlayer = true;
                }
            }
        }
        UNIFIED_CHECK(sawPositionedAddPlayer);
        streamer.close();

        // Legacy archive whose AddPlayer is at (0, 70.38, 0) while snapshot_context is at (-526.24, 64.62, -125.23)
        format::PlaybackArchiveWriter       legacyWriter;
        format::PlaybackArchiveWriteOptions legacyOpts;
        legacyOpts.displayName     = "LegacyOriginPose";
        legacyOpts.gameVersion     = "26.60";
        legacyOpts.protocolVersion = 944;
        format::PlaybackSnapshotContext legacyCtx{};
        legacyCtx.x = -526.24f;
        legacyCtx.y = 64.62f;
        legacyCtx.z = -125.23f;
        legacyWriter.begin(legacyOpts, legacyCtx);
        protocol::MinimalAddPlayerSpec originSpec{};
        originSpec.x = 0.0f;
        originSpec.y = 70.38f;
        originSpec.z = 0.0f;
        legacyWriter.recordCreateLocalPlayer(protocol::encodeMinimalAddPlayer(originSpec));
        legacyWriter.recordPacket(protocol::PacketIds::SubChunkPacket, "unparseable_legacy_subchunk");
        legacyWriter.recordTick();
        auto const legacyPath = tempRoot / "replays" / "legacy_origin.playback";
        UNIFIED_CHECK(legacyWriter.finishAndSave(playback::ports::zipArchive(), legacyPath, &err));

        ReplayPacketStreamer legacyStreamer;
        UNIFIED_CHECK(legacyStreamer.openArchive(legacyPath, &err));
        UNIFIED_CHECK(legacyStreamer.primeInitialSnapshot(0, &err));
        UNIFIED_CHECK(legacyStreamer.indexedSubChunkCount() == 0u);
        auto const legacyBatch        = legacyStreamer.popNextInjectBatch();
        bool       sawOriginAddPlayer = false;
        bool       sawTeleportMove    = false;
        for (auto const& pkt : legacyBatch) {
            if (pkt.packetId == protocol::PacketIds::AddPlayer) sawOriginAddPlayer = true;
            if (pkt.packetId == protocol::PacketIds::MovePlayer) sawTeleportMove = true;
        }
        UNIFIED_CHECK(sawOriginAddPlayer);
        UNIFIED_CHECK(sawTeleportMove);

        // Unparseable SubChunk fallback waits >= 1.5s and dispatches ONCE (never re-blasting)
        legacyStreamer.tickSubChunkWaves(0.5f, 1);
        UNIFIED_CHECK(legacyStreamer.pendingSubChunkCount() == 0u);
        legacyStreamer.tickSubChunkWaves(1.0f, 1);
        UNIFIED_CHECK(legacyStreamer.pendingSubChunkCount() == 0u);
        legacyStreamer.tickSubChunkWaves(0.6f, 1);
        UNIFIED_CHECK(legacyStreamer.pendingSubChunkCount() == 1u);
        (void)legacyStreamer.popNextInjectBatch();
        legacyStreamer.tickSubChunkWaves(2.0f, 5);
        UNIFIED_CHECK(legacyStreamer.pendingSubChunkCount() == 0u);
        legacyStreamer.close();
    }

    // 3. Live session fullscreen native control must unfreeze simulation while active and restore pause on exit.
    runtime.inWorld = true;
    session.enterLiveSession();
    UNIFIED_CHECK(session.isActive() && session.hasJoinedReplayWorld());
    session.tickFrame(0.05f);
    UNIFIED_CHECK(runtime.cameraOverrideActive);
    UNIFIED_CHECK(session.setPaused(false));
    UNIFIED_CHECK(!runtime.simPaused);
    UNIFIED_CHECK(session.setPaused(true));
    UNIFIED_CHECK(runtime.simPaused);

    session.setFullscreenNativeControl(true, true);
    UNIFIED_CHECK(!runtime.simPaused);
    UNIFIED_CHECK(session.setPaused(false));
    UNIFIED_CHECK(session.setPaused(true));
    UNIFIED_CHECK(!runtime.simPaused);
    session.tickFrame(0.05f);
    UNIFIED_CHECK(!runtime.cameraOverrideActive);

    session.setFullscreenNativeControl(false, false);
    UNIFIED_CHECK(runtime.simPaused);
    session.exitLiveSession();

    std::filesystem::remove_all(tempRoot, ec);
}

void testCameraBasisMath() {
    using namespace playback::core::camera;

    auto const approx = [](float a, float b, float eps = 1.0e-4f) { return std::fabs(a - b) <= eps; };
    auto const dot    = [](glm::vec3 const& a, glm::vec3 const& b) { return a.x * b.x + a.y * b.y + a.z * b.z; };

    playback::keyframe::CameraRenderState state{};
    state.x   = 10.0f;
    state.y   = 70.0f;
    state.z   = -20.0f;
    state.fov = 70.0f;
    UNIFIED_CHECK(isFiniteCameraState(state));

    // Yaw = 0 -> forward +Z, right -X, up +Y
    auto const b0 = basisFromState(state);
    UNIFIED_CHECK(approx(b0.forward.x, 0.0f) && approx(b0.forward.y, 0.0f) && approx(b0.forward.z, 1.0f));
    UNIFIED_CHECK(approx(b0.right.x, -1.0f) && approx(b0.right.y, 0.0f) && approx(b0.right.z, 0.0f));
    UNIFIED_CHECK(approx(b0.up.x, 0.0f) && approx(b0.up.y, 1.0f) && approx(b0.up.z, 0.0f));
    UNIFIED_CHECK(approx(dot(b0.right, b0.up), 0.0f));
    UNIFIED_CHECK(approx(dot(b0.right, b0.forward), 0.0f));
    UNIFIED_CHECK(approx(dot(b0.up, b0.forward), 0.0f));

    // Yaw = 90 -> forward -X; Yaw = -90 -> forward +X
    state.yaw      = 90.0f;
    auto const b90 = basisFromState(state);
    UNIFIED_CHECK(approx(b90.forward.x, -1.0f) && approx(b90.forward.y, 0.0f) && approx(b90.forward.z, 0.0f));

    state.yaw       = -90.0f;
    auto const bm90 = basisFromState(state);
    UNIFIED_CHECK(approx(bm90.forward.x, 1.0f) && approx(bm90.forward.y, 0.0f) && approx(bm90.forward.z, 0.0f));

    // Pitch +45 and Roll +30 maintain orthonormality
    state.yaw         = 35.0f;
    state.pitch       = 45.0f;
    state.roll        = 30.0f;
    auto const bCombo = basisFromState(state);
    UNIFIED_CHECK(approx(dot(bCombo.right, bCombo.right), 1.0f));
    UNIFIED_CHECK(approx(dot(bCombo.up, bCombo.up), 1.0f));
    UNIFIED_CHECK(approx(dot(bCombo.forward, bCombo.forward), 1.0f));
    UNIFIED_CHECK(approx(dot(bCombo.right, bCombo.up), 0.0f));
    UNIFIED_CHECK(approx(dot(bCombo.right, bCombo.forward), 0.0f));
    UNIFIED_CHECK(approx(dot(bCombo.up, bCombo.forward), 0.0f));

    // viewMatrix transforms camera world position to origin (0, 0, 0, 1)
    glm::vec3 const pos{state.x, state.y, state.z};
    auto const      vm   = viewMatrix(pos, bCombo);
    glm::vec4 const eyeV = vm * glm::vec4{pos.x, pos.y, pos.z, 1.0f};
    UNIFIED_CHECK(approx(eyeV.x, 0.0f) && approx(eyeV.y, 0.0f) && approx(eyeV.z, 0.0f) && approx(eyeV.w, 1.0f));

    // Invalid FOV or NaN fails isFiniteCameraState
    auto badFov = state;
    badFov.fov  = 180.0f;
    UNIFIED_CHECK(!isFiniteCameraState(badFov));
    auto nanState = state;
    nanState.x    = std::numeric_limits<float>::quiet_NaN();
    UNIFIED_CHECK(!isFiniteCameraState(nanState));
    UNIFIED_CHECK(!isFiniteVec3(glm::vec3{0.0f, std::numeric_limits<float>::infinity(), 0.0f}));
    auto const zeroNorm = normalizeVec3(glm::vec3{0.0f, 0.0f, 0.0f});
    UNIFIED_CHECK(zeroNorm.x == 0.0f && zeroNorm.y == 0.0f && zeroNorm.z == 0.0f);
}

void testReplayIdentityConstants() {
    using namespace playback::core::protocol;

    UNIFIED_CHECK(kRecordedPlayerRuntimeId == (uint64_t{1} << 62));
    UNIFIED_CHECK(kRecordedPlayerUniqueId == std::numeric_limits<int64_t>::max() - 1024);
    auto const uuidStr = formatUuidString(kSyntheticRecordedPlayerUuid);
    UNIFIED_CHECK(uuidStr.size() == 36);
    UNIFIED_CHECK(uuidStr == "50425245-4350-4c59-9245-5245434f5244");
    UNIFIED_CHECK(isGameVersionAtLeast("26.6x", 60));
    UNIFIED_CHECK(!isGameVersionAtLeast("26.5x", 60));
    UNIFIED_CHECK(isGameVersionAtLeast("26.4x", 40));
    UNIFIED_CHECK(!isGameVersionAtLeast("26.2x", 40));
}

void testEntityVisibilityDiff() {
    using namespace playback::core::replay;
    using playback::state::editing::model::SceneVisibility;

    EntityVisibilityDiff diff;
    SceneVisibility      vis;
    vis.hidePlayers    = true;
    vis.hiddenEntities = {"12345", "-42", "player-uuid-1"};

    auto resolver = [](std::string_view key) -> std::optional<int64_t> {
        if (key == "player-uuid-1") return int64_t{999};
        return std::nullopt;
    };

    auto u1 = diff.computeUpdate(vis, 1, resolver);
    UNIFIED_CHECK(u1.has_value());
    UNIFIED_CHECK(u1->hidePlayers);
    UNIFIED_CHECK(u1->hiddenUniqueIds.contains(12345));
    UNIFIED_CHECK(u1->hiddenUniqueIds.contains(-42));
    UNIFIED_CHECK(u1->hiddenUniqueIds.contains(999));

    // Unchanged visibility + same generation deduplicates
    auto u2 = diff.computeUpdate(vis, 1, resolver);
    UNIFIED_CHECK(!u2.has_value());

    // Generation bump with same resolved snapshot still deduplicates
    auto u3 = diff.computeUpdate(vis, 2, resolver);
    UNIFIED_CHECK(!u3.has_value());

    // Generation bump when a previously unresolved key now resolves triggers update
    vis.hiddenEntities.push_back("late-uuid");
    auto u4 = diff.computeUpdate(vis, 2, resolver);
    UNIFIED_CHECK(!u4.has_value()); // late-uuid unresolved, resolved set unchanged

    auto lateResolver = [](std::string_view key) -> std::optional<int64_t> {
        if (key == "player-uuid-1") return int64_t{999};
        if (key == "late-uuid") return int64_t{777};
        return std::nullopt;
    };
    auto u5 = diff.computeUpdate(vis, 3, lateResolver);
    UNIFIED_CHECK(u5.has_value());
    UNIFIED_CHECK(u5->hiddenUniqueIds.contains(777));

    // Invalidate forces recomputation even with identical inputs
    diff.invalidate();
    auto u6 = diff.computeUpdate(vis, 3, lateResolver);
    UNIFIED_CHECK(u6.has_value());
}

void testBedrockWireCodecAndRoster() {
    using namespace playback::core;
    using namespace playback::core::protocol;
    using namespace playback::core::replay;

    auto const approx = [](float a, float b, float eps = 1.0e-4f) { return std::fabs(a - b) <= eps; };

    // 1. parseStartGameIdentity (positive & negative ZigZag64 entityUniqueId)
    for (int64_t const expectedUid : {int64_t{12345}, int64_t{-42}}) {
        format::ByteBuffer sgBuf;
        sgBuf.writeVarInt64(expectedUid);
        sgBuf.writeUnsignedVarInt64(987654ULL);
        sgBuf.writeVarInt(1); // Creative
        sgBuf.writeFloat(12.5f);
        sgBuf.writeFloat(64.0f);
        sgBuf.writeFloat(-8.25f);
        sgBuf.writeFloat(-15.0f);
        sgBuf.writeFloat(135.0f);

        auto const parsed = parseStartGameIdentity(sgBuf.view());
        UNIFIED_CHECK(parsed.has_value());
        if (parsed) {
            UNIFIED_CHECK(parsed->entityUniqueId == expectedUid);
            UNIFIED_CHECK(parsed->runtimeId == 987654ULL);
            UNIFIED_CHECK(parsed->gameType == 1);
            UNIFIED_CHECK(approx(parsed->x, 12.5f) && approx(parsed->y, 64.0f) && approx(parsed->z, -8.25f));
            UNIFIED_CHECK(approx(parsed->pitch, -15.0f) && approx(parsed->yaw, 135.0f));
        }
    }
    UNIFIED_CHECK(!parseStartGameIdentity(std::string_view{"\x01\x02", 2}).has_value());

    // 2. encodeMinimalAddPlayer + parseAddPlayerHeader round-trip (both includePassengerOfBlockOptional modes)
    std::array<uint8_t, 16> const aliceUuid{
        0x10,
        0x11,
        0x12,
        0x13,
        0x14,
        0x15,
        0x46,
        0x17,
        0x88,
        0x19,
        0x1a,
        0x1b,
        0x1c,
        0x1d,
        0x1e,
        0x1f,
    };
    std::size_t addPlayerTrueSize  = 0;
    std::size_t addPlayerFalseSize = 0;
    for (bool const includeOpt : {true, false}) {
        MinimalAddPlayerSpec spec;
        spec.uuid                            = aliceUuid;
        spec.name                            = "Alice";
        spec.runtimeId                       = 7777ULL;
        spec.uniqueId                        = -7777;
        spec.x                               = 10.5f;
        spec.y                               = 72.0f;
        spec.z                               = -20.25f;
        spec.pitch                           = 12.0f;
        spec.yaw                             = -45.0f;
        spec.headYaw                         = -40.0f;
        spec.gameType                        = 2;
        spec.includePassengerOfBlockOptional = includeOpt;

        std::string const encoded = encodeMinimalAddPlayer(spec);
        if (includeOpt) {
            addPlayerTrueSize = encoded.size();
        } else {
            addPlayerFalseSize = encoded.size();
        }

        auto const parsed = parseAddPlayerHeader(encoded);
        UNIFIED_CHECK(parsed.has_value());
        if (parsed) {
            UNIFIED_CHECK(parsed->uuid == aliceUuid);
            UNIFIED_CHECK(parsed->name == "Alice");
            UNIFIED_CHECK(parsed->runtimeId == 7777ULL);
            UNIFIED_CHECK(approx(parsed->x, 10.5f) && approx(parsed->y, 72.0f) && approx(parsed->z, -20.25f));
            UNIFIED_CHECK(
                approx(parsed->pitch, 12.0f) && approx(parsed->yaw, -45.0f) && approx(parsed->headYaw, -40.0f)
            );
        }
    }
    UNIFIED_CHECK(addPlayerTrueSize == addPlayerFalseSize + 1u);

    // 3. parsePlayerListHeaderEntries & remapPlayerListFirstEntry (>= 1.26.40 Cereal & <= 1.26.30 legacy)
    std::string const skinTail{"\xde\xad\xbe\xef\x00\x01\x02\x03trailing_skin_blob", 26};
    auto              verifyPlayerListAddAndRemap = [&](bool cerealFormat, uint32_t count) {
        format::ByteBuffer plBuf;
        if (cerealFormat) {
            plBuf.writeUnsignedVarInt(count);
            plBuf.writeByte(1u); // variantIndex = 1 (AddEntry)
            plBuf.writeByte(0u); // mAction = 0 (Add)
        } else {
            plBuf.writeByte(0u); // mAction = 0 (Add)
            plBuf.writeUnsignedVarInt(count);
        }
        plBuf.write(aliceUuid.data(), aliceUuid.size());
        plBuf.writeVarInt64(-555);
        plBuf.writeString("SkinOwner");
        plBuf.write(skinTail.data(), skinTail.size());

        auto const entries = parsePlayerListHeaderEntries(plBuf.view());
        UNIFIED_CHECK(entries.size() == 1);
        if (!entries.empty()) {
            UNIFIED_CHECK(!entries[0].isRemove);
            UNIFIED_CHECK(entries[0].uuid == aliceUuid);
            UNIFIED_CHECK(entries[0].uniqueId == -555);
            UNIFIED_CHECK(entries[0].name == "SkinOwner");
        }

        auto const remapped = remapPlayerListFirstEntry(
            plBuf.view(),
            int64_t{-555},
            aliceUuid,
            kRecordedPlayerUniqueId,
            kSyntheticRecordedPlayerUuid
        );
        UNIFIED_CHECK(remapped.has_value());
        if (remapped) {
            auto const remappedEntries = parsePlayerListHeaderEntries(*remapped);
            UNIFIED_CHECK(remappedEntries.size() == 1);
            if (!remappedEntries.empty()) {
                UNIFIED_CHECK(remappedEntries[0].uuid == kSyntheticRecordedPlayerUuid);
                UNIFIED_CHECK(remappedEntries[0].uniqueId == kRecordedPlayerUniqueId);
                UNIFIED_CHECK(remappedEntries[0].name == "SkinOwner");
            }
            // Verify trailing skin bytes are preserved 100% verbatim after name
            format::ByteBuffer checkBuf(*remapped);
            if (cerealFormat) {
                auto const cRes = checkBuf.getUnsignedVarInt();
                auto const vRes = checkBuf.getByte();
                auto const aRes = checkBuf.getByte();
                UNIFIED_CHECK(
                    cRes && cRes.value() == count && vRes && vRes.value() == 1u && aRes && aRes.value() == 0u
                );
            } else {
                auto const aRes = checkBuf.getByte();
                auto const cRes = checkBuf.getUnsignedVarInt();
                UNIFIED_CHECK(aRes && aRes.value() == 0u && cRes && cRes.value() == count);
            }
            checkBuf.mReadPointer += 16; // uuid
            auto const uidRes      = checkBuf.getVarInt64();
            auto const nameRes     = checkBuf.getString(256);
            UNIFIED_CHECK(uidRes && uidRes.value() == kRecordedPlayerUniqueId);
            UNIFIED_CHECK(nameRes && nameRes.value() == "SkinOwner");
            std::string_view const actualTail =
                std::string_view(*remapped).substr(static_cast<std::size_t>(checkBuf.mReadPointer));
            UNIFIED_CHECK(actualTail == skinTail);
        }

        std::array<uint8_t, 16> otherUuid  = aliceUuid;
        otherUuid[0]                      ^= 0xffu;
        UNIFIED_CHECK(!remapPlayerListFirstEntry(
                           plBuf.view(),
                           int64_t{-555},
                           otherUuid,
                           kRecordedPlayerUniqueId,
                           kSyntheticRecordedPlayerUuid
        )
                           .has_value());
        UNIFIED_CHECK(!remapPlayerListFirstEntry(
                           plBuf.view(),
                           int64_t{-999},
                           aliceUuid,
                           kRecordedPlayerUniqueId,
                           kSyntheticRecordedPlayerUuid
        )
                           .has_value());
    };
    verifyPlayerListAddAndRemap(true, 1u);
    verifyPlayerListAddAndRemap(true, 2u);
    verifyPlayerListAddAndRemap(false, 1u);

    // PlayerList Remove formats (>= 1.26.40 count=1 & <= 1.26.30)
    {
        format::ByteBuffer remCereal;
        remCereal.writeUnsignedVarInt(1u);
        remCereal.writeByte(0u);
        remCereal.writeByte(1u);
        remCereal.write(aliceUuid.data(), aliceUuid.size());
        auto const parsedRemCereal = parsePlayerListHeaderEntries(remCereal.view());
        UNIFIED_CHECK(
            parsedRemCereal.size() == 1 && parsedRemCereal[0].isRemove && parsedRemCereal[0].uuid == aliceUuid
        );

        format::ByteBuffer remLegacy;
        remLegacy.writeByte(1u);
        remLegacy.writeUnsignedVarInt(1u);
        remLegacy.write(aliceUuid.data(), aliceUuid.size());
        auto const parsedRemLegacy = parsePlayerListHeaderEntries(remLegacy.view());
        UNIFIED_CHECK(
            parsedRemLegacy.size() == 1 && parsedRemLegacy[0].isRemove && parsedRemLegacy[0].uuid == aliceUuid
        );
    }

    // 4. encodeMovePlayer, encodeMoveAbsoluteActor, parseAddActorHeader, parseRemoveActorUniqueId
    {
        std::string const movePlayerBytes =
            encodeMovePlayer(kRecordedPlayerRuntimeId, 1.0f, 65.5f, -3.0f, 10.0f, 90.0f, 95.0f, true, 42ULL, true);
        format::ByteBuffer mpBuf(movePlayerBytes);
        auto const         ridRes    = mpBuf.getUnsignedVarInt64();
        auto const         pxRes     = mpBuf.getFloat();
        auto const         pyRes     = mpBuf.getFloat();
        auto const         pzRes     = mpBuf.getFloat();
        auto const         ptRes     = mpBuf.getFloat();
        auto const         ywRes     = mpBuf.getFloat();
        auto const         hyRes     = mpBuf.getFloat();
        auto const         modeRes   = mpBuf.getByte();
        auto const         ogRes     = mpBuf.getBool();
        auto const         rideRes   = mpBuf.getUnsignedVarInt64();
        auto const         hasTpData = mpBuf.getBool();
        auto const         cause     = mpBuf.getUnsignedInt();
        auto const         srcType   = mpBuf.getUnsignedInt();
        auto const         tickRes   = mpBuf.getUnsignedVarInt64();
        UNIFIED_CHECK(ridRes && ridRes.value() == kRecordedPlayerRuntimeId);
        UNIFIED_CHECK(
            pxRes && approx(pxRes.value(), 1.0f) && pyRes && approx(pyRes.value(), 65.5f) && pzRes
            && approx(pzRes.value(), -3.0f)
        );
        UNIFIED_CHECK(
            ptRes && approx(ptRes.value(), 10.0f) && ywRes && approx(ywRes.value(), 90.0f) && hyRes
            && approx(hyRes.value(), 95.0f)
        );
        UNIFIED_CHECK(modeRes && modeRes.value() == 2u && ogRes && ogRes.value());
        UNIFIED_CHECK(
            rideRes && rideRes.value() == 0ULL && hasTpData && hasTpData.value() && cause && cause.value() == 0u
            && srcType && srcType.value() == 0u
        );
        UNIFIED_CHECK(tickRes && tickRes.value() == 42ULL);
        UNIFIED_CHECK(mpBuf.mReadPointer == movePlayerBytes.size());

        // includeTeleportDataOptional=true with teleport=false emits 0x00 presence byte before tick
        std::string const moveNoTpOpt = encodeMovePlayer(
            kRecordedPlayerRuntimeId,
            1.0f,
            65.5f,
            -3.0f,
            10.0f,
            90.0f,
            95.0f,
            true,
            42ULL,
            false,
            true
        );
        {
            format::ByteBuffer buf(moveNoTpOpt);
            (void)buf.getUnsignedVarInt64();
            for (int i = 0; i < 6; ++i) (void)buf.getFloat();
            auto const mode  = buf.getByte();
            auto const og    = buf.getBool();
            auto const ride  = buf.getUnsignedVarInt64();
            auto const tpOpt = buf.getBool();
            auto const tick  = buf.getUnsignedVarInt64();
            UNIFIED_CHECK(mode && mode.value() == 0u && og && og.value() && ride && ride.value() == 0ULL);
            UNIFIED_CHECK(tpOpt && !tpOpt.value());
            UNIFIED_CHECK(tick && tick.value() == 42ULL);
            UNIFIED_CHECK(buf.mReadPointer == moveNoTpOpt.size());
        }

        // includeTeleportDataOptional=false (<= 1.26.30) omits presence byte
        std::string const moveNoTpLegacy = encodeMovePlayer(
            kRecordedPlayerRuntimeId,
            1.0f,
            65.5f,
            -3.0f,
            10.0f,
            90.0f,
            95.0f,
            true,
            42ULL,
            false,
            false
        );
        UNIFIED_CHECK(moveNoTpLegacy.size() + 1u == moveNoTpOpt.size());
        {
            format::ByteBuffer buf(moveNoTpLegacy);
            (void)buf.getUnsignedVarInt64();
            for (int i = 0; i < 6; ++i) (void)buf.getFloat();
            auto const mode = buf.getByte();
            auto const og   = buf.getBool();
            auto const ride = buf.getUnsignedVarInt64();
            auto const tick = buf.getUnsignedVarInt64();
            UNIFIED_CHECK(mode && mode.value() == 0u && og && og.value() && ride && ride.value() == 0ULL);
            UNIFIED_CHECK(tick && tick.value() == 42ULL);
            UNIFIED_CHECK(buf.mReadPointer == moveNoTpLegacy.size());
        }

        std::string const moveTpLegacy = encodeMovePlayer(
            kRecordedPlayerRuntimeId,
            1.0f,
            65.5f,
            -3.0f,
            10.0f,
            90.0f,
            95.0f,
            true,
            42ULL,
            true,
            false
        );
        UNIFIED_CHECK(moveTpLegacy.size() + 1u == movePlayerBytes.size());

        std::string const moveActorBytes =
            encodeMoveAbsoluteActor(6001ULL, 4.0f, 68.0f, 9.0f, 0.0f, 90.0f, 180.0f, true, false);
        format::ByteBuffer maBuf(moveActorBytes);
        auto const         maRid   = maBuf.getUnsignedVarInt64();
        auto const         maFlags = maBuf.getByte();
        auto const         maX     = maBuf.getFloat();
        auto const         maY     = maBuf.getFloat();
        auto const         maZ     = maBuf.getFloat();
        auto const         maPitch = maBuf.getByte();
        auto const         maYaw   = maBuf.getByte();
        auto const         maHead  = maBuf.getByte();
        UNIFIED_CHECK(maRid && maRid.value() == 6001ULL && maFlags && maFlags.value() == 1u);
        UNIFIED_CHECK(
            maX && approx(maX.value(), 4.0f) && maY && approx(maY.value(), 68.0f) && maZ && approx(maZ.value(), 9.0f)
        );
        UNIFIED_CHECK(
            maPitch && maPitch.value() == 0u && maYaw && maYaw.value() == 64u && maHead && maHead.value() == 128u
        );
        UNIFIED_CHECK(maBuf.mReadPointer == moveActorBytes.size());

        format::ByteBuffer aaBuf;
        aaBuf.writeVarInt64(-3001);
        aaBuf.writeUnsignedVarInt64(6001ULL);
        aaBuf.writeString("minecraft:pig");
        aaBuf.writeFloat(5.0f);
        aaBuf.writeFloat(64.0f);
        aaBuf.writeFloat(6.0f);
        aaBuf.writeFloat(0.0f);
        aaBuf.writeFloat(0.0f);
        aaBuf.writeFloat(0.0f);
        aaBuf.writeFloat(5.0f);
        aaBuf.writeFloat(45.0f);
        aaBuf.writeFloat(50.0f);
        aaBuf.writeFloat(40.0f);
        auto const parsedActor = parseAddActorHeader(aaBuf.view());
        UNIFIED_CHECK(parsedActor.has_value());
        if (parsedActor) {
            UNIFIED_CHECK(parsedActor->uniqueId == -3001 && parsedActor->runtimeId == 6001ULL);
            UNIFIED_CHECK(parsedActor->actorType == "minecraft:pig");
            UNIFIED_CHECK(
                approx(parsedActor->x, 5.0f) && approx(parsedActor->y, 64.0f) && approx(parsedActor->z, 6.0f)
            );
            UNIFIED_CHECK(approx(parsedActor->pitch, 5.0f) && approx(parsedActor->yaw, 45.0f));
            UNIFIED_CHECK(approx(parsedActor->headYaw, 50.0f) && approx(parsedActor->bodyYaw, 40.0f));
        }

        format::ByteBuffer raBuf;
        raBuf.writeVarInt64(-3001);
        auto const parsedRemove = parseRemoveActorUniqueId(raBuf.view());
        UNIFIED_CHECK(parsedRemove.has_value() && *parsedRemove == -3001);
    }

    // 5. ReplayEntityRoster tracking
    {
        ReplayEntityRoster roster;

        format::ByteBuffer plBuf;
        plBuf.writeUnsignedVarInt(1u);
        plBuf.writeByte(1u);
        plBuf.writeByte(0u);
        plBuf.write(aliceUuid.data(), aliceUuid.size());
        plBuf.writeVarInt64(2001);
        plBuf.writeString("Alice");
        plBuf.write(skinTail.data(), skinTail.size());
        roster.observePacket(PacketIds::PlayerList, plBuf.view());

        MinimalAddPlayerSpec aliceSpec;
        aliceSpec.uuid      = aliceUuid;
        aliceSpec.name      = "Alice";
        aliceSpec.runtimeId = 5001ULL;
        aliceSpec.uniqueId  = 2001;
        aliceSpec.x         = 10.0f;
        aliceSpec.y         = 65.0f;
        aliceSpec.z         = 20.0f;
        roster.observePacket(PacketIds::AddPlayer, encodeMinimalAddPlayer(aliceSpec), false);

        MinimalAddPlayerSpec recSpec;
        recSpec.uuid      = kSyntheticRecordedPlayerUuid;
        recSpec.name      = "Recorder";
        recSpec.runtimeId = kRecordedPlayerRuntimeId;
        recSpec.uniqueId  = kRecordedPlayerUniqueId;
        recSpec.x         = 1.0f;
        recSpec.y         = 70.0f;
        recSpec.z         = 2.0f;
        roster.observePacket(PacketIds::AddPlayer, encodeMinimalAddPlayer(recSpec), true);

        format::ByteBuffer pigBuf;
        pigBuf.writeVarInt64(-3001);
        pigBuf.writeUnsignedVarInt64(6001ULL);
        pigBuf.writeString("minecraft:pig");
        pigBuf.writeFloat(5.0f);
        pigBuf.writeFloat(64.0f);
        pigBuf.writeFloat(6.0f);
        pigBuf.writeFloat(0.0f);
        pigBuf.writeFloat(0.0f);
        pigBuf.writeFloat(0.0f);
        pigBuf.writeFloat(0.0f);
        pigBuf.writeFloat(0.0f);
        pigBuf.writeFloat(0.0f);
        roster.observePacket(PacketIds::AddActor, pigBuf.view());

        UNIFIED_CHECK(roster.size() == 3);
        UNIFIED_CHECK(roster.resolveRuntimeId(kRecordedPlayerUniqueId) == kRecordedPlayerRuntimeId);
        UNIFIED_CHECK(roster.resolveRuntimeId(2001) == 5001ULL);
        UNIFIED_CHECK(roster.resolveRuntimeId(-3001) == 6001ULL);
        UNIFIED_CHECK(roster.isKnownPlayer(kRecordedPlayerUniqueId));
        UNIFIED_CHECK(roster.isKnownPlayer(2001));
        UNIFIED_CHECK(!roster.isKnownPlayer(-3001));

        std::vector<format::EntityMoveSample> const moves{
            format::EntityMoveSample{
                                     .actorUniqueId = 2001,
                                     .x             = 12.0f,
                                     .y             = 66.0f,
                                     .z             = 22.0f,
                                     .pitch         = 0.0f,
                                     .yaw           = 45.0f,
                                     .headYaw       = 45.0f,
                                     .bodyYaw       = 45.0f,
                                     .onGround      = true,
                                     .isPlayer      = true,
                                     },
            format::EntityMoveSample{
                                     .actorUniqueId = -3001,
                                     .x             = 8.0f,
                                     .y             = 64.0f,
                                     .z             = 9.0f,
                                     .pitch         = 0.0f,
                                     .yaw           = 0.0f,
                                     .headYaw       = 0.0f,
                                     .bodyYaw       = 0.0f,
                                     .onGround      = true,
                                     .isPlayer      = false,
                                     },
        };
        roster.observeEntityMoves(moves);

        auto const snaps = roster.toWorldEntities();
        UNIFIED_CHECK(snaps.size() == 3);
        if (snaps.size() == 3) {
            UNIFIED_CHECK(snaps[0].recorder && snaps[0].player && snaps[0].label == "Recorder");
            UNIFIED_CHECK(!snaps[1].recorder && snaps[1].player && snaps[1].label == "Alice");
            UNIFIED_CHECK(snaps[1].choice == formatUuidString(aliceUuid));
            UNIFIED_CHECK(
                approx(snaps[1].x, 12.0f) && approx(snaps[1].y, 66.0f - camera::kPlayerEyeHeight)
                && approx(snaps[1].z, 22.0f)
            );
            UNIFIED_CHECK(!snaps[2].player && snaps[2].mob && snaps[2].label == "minecraft:pig");
            UNIFIED_CHECK(snaps[2].choice == "entity:-3001");
            UNIFIED_CHECK(approx(snaps[2].x, 8.0f) && approx(snaps[2].y, 64.0f) && approx(snaps[2].z, 9.0f));
        }

        format::ByteBuffer raBuf;
        raBuf.writeVarInt64(-3001);
        roster.observePacket(PacketIds::RemoveActor, raBuf.view());
        UNIFIED_CHECK(roster.size() == 2);
        UNIFIED_CHECK(!roster.resolveRuntimeId(-3001).has_value());
    }
}

void testRecordingAndReplayPlayerPipeline() {
    using namespace playback::core;
    using namespace playback::core::protocol;
    using namespace playback::core::recording;
    using namespace playback::core::replay;

    auto const approx = [](float a, float b, float eps = 1.0e-3f) { return std::fabs(a - b) <= eps; };

    auto const      tempRoot   = std::filesystem::temp_directory_path() / "pb_stage2b_player_pipeline_test";
    auto const      replaysDir = tempRoot / "replays";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    std::filesystem::create_directories(replaysDir, ec);

    ScopedUnifiedHost host(tempRoot);
    MockGameRuntime   runtime;
    runtime.inWorld  = true;
    runtime.livePose = playback::ports::LivePose{12.5f, 70.0f, -8.25f, 45.0f, -10.0f, 75.0f, true};

    RecordingEngine engine(runtime, replaysDir);
    engine.attachPacketObserver();

    std::array<uint8_t, 16> const localUuid{
        0x21,
        0x22,
        0x23,
        0x24,
        0x25,
        0x26,
        0x47,
        0x28,
        0x89,
        0x2a,
        0x2b,
        0x2c,
        0x2d,
        0x2e,
        0x2f,
        0x30,
    };

    // Emit StartGame (11) + PlayerList (63) + FullChunkData (58) before startRecording()
    {
        format::ByteBuffer sgBuf;
        sgBuf.writeVarInt64(-101);
        sgBuf.writeUnsignedVarInt64(101ULL);
        sgBuf.writeVarInt(1);
        sgBuf.writeFloat(12.5f);
        sgBuf.writeFloat(70.0f);
        sgBuf.writeFloat(-8.25f);
        sgBuf.writeFloat(-10.0f);
        sgBuf.writeFloat(45.0f);
        runtime.emitInboundPacket(PacketIds::StartGame, std::move(sgBuf.mBuffer));

        format::ByteBuffer plBuf;
        plBuf.writeUnsignedVarInt(1u);
        plBuf.writeByte(1u);
        plBuf.writeByte(0u);
        plBuf.write(localUuid.data(), localUuid.size());
        plBuf.writeVarInt64(-101);
        plBuf.writeString("HeroSteve");
        plBuf.write("\xaa\xbb\xcc\xdd", 4);
        runtime.emitInboundPacket(PacketIds::PlayerList, std::move(plBuf.mBuffer));

        runtime.emitInboundPacket(PacketIds::FullChunkData, "chunk_0_payload");
    }

    std::string err;
    UNIFIED_CHECK(engine.startRecording(&err));
    engine.onGameTick(1, 0);

    // Move local player on tick 2 so tick stepping emits a new MovePlayer sample
    runtime.livePose = playback::ports::LivePose{15.0f, 71.5f, -4.0f, 90.0f, 5.0f, 75.0f, true};
    engine.onGameTick(1, 0);

    std::filesystem::path savedPath;
    UNIFIED_CHECK(engine.stopAndSave(&savedPath, &err));
    engine.detachPacketObserver();

    // Open saved .playback in ReplayPacketStreamer and prime initial snapshot
    ReplayPacketStreamer streamer;
    UNIFIED_CHECK(streamer.openArchive(savedPath, &err));
    UNIFIED_CHECK(streamer.primeInitialSnapshot(0, &err));

    // 1. Eye-height check: latest pose Y must be 70.0f (must NOT double-add +1.62f)
    auto const seed = ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(streamer.initialCameraPose());
    UNIFIED_CHECK(approx(seed.camY, 70.0f));
    auto const anchorBeforeStep = streamer.sampleEntityAnchor("");
    UNIFIED_CHECK(anchorBeforeStep.has_value());
    if (anchorBeforeStep) {
        UNIFIED_CHECK(approx(anchorBeforeStep->y, 70.0f));
    }

    // 2. PlayerList (63) must be queued BEFORE AddPlayer (12) (CreateLocalPlayer)
    std::vector<ReplayPacketStreamer::QueuedPacket> snapshotBatch;
    for (int i = 0; i < 8 && streamer.pendingNormalCount() > 0; ++i) {
        auto part = streamer.popNextInjectBatch();
        snapshotBatch
            .insert(snapshotBatch.end(), std::make_move_iterator(part.begin()), std::make_move_iterator(part.end()));
    }
    int playerListIdx = -1;
    int addPlayerIdx  = -1;
    for (int i = 0; i < static_cast<int>(snapshotBatch.size()); ++i) {
        if (snapshotBatch[static_cast<std::size_t>(i)].packetId == PacketIds::PlayerList && playerListIdx < 0) {
            playerListIdx        = i;
            auto const plEntries = parsePlayerListHeaderEntries(snapshotBatch[static_cast<std::size_t>(i)].payload);
            UNIFIED_CHECK(plEntries.size() == 1);
            if (!plEntries.empty()) {
                UNIFIED_CHECK(plEntries[0].uuid == kSyntheticRecordedPlayerUuid);
                UNIFIED_CHECK(plEntries[0].uniqueId == kRecordedPlayerUniqueId);
                UNIFIED_CHECK(plEntries[0].name == "HeroSteve");
            }
        }
        if (snapshotBatch[static_cast<std::size_t>(i)].packetId == PacketIds::AddPlayer && addPlayerIdx < 0) {
            addPlayerIdx        = i;
            auto const apHeader = parseAddPlayerHeader(snapshotBatch[static_cast<std::size_t>(i)].payload);
            UNIFIED_CHECK(apHeader.has_value());
            if (apHeader) {
                UNIFIED_CHECK(apHeader->runtimeId == kRecordedPlayerRuntimeId);
                UNIFIED_CHECK(apHeader->name == "HeroSteve");
                UNIFIED_CHECK(approx(apHeader->y, 70.0f - camera::kPlayerEyeHeight));
            }
        }
    }
    UNIFIED_CHECK(playerListIdx >= 0);
    UNIFIED_CHECK(addPlayerIdx >= 0);
    UNIFIED_CHECK(playerListIdx < addPlayerIdx);

    // 3. Stepping ticks synthesizes & injects MovePlayer (19) for kRecordedPlayerRuntimeId
    UNIFIED_CHECK(streamer.stepTicks(1, false, 0) == 1);
    UNIFIED_CHECK(streamer.stepTicks(1, false, 0) == 2);
    auto const moveBatch      = streamer.popNextInjectBatch();
    bool       sawMovedPlayer = false;
    for (auto const& pkt : moveBatch) {
        if (pkt.packetId != PacketIds::MovePlayer) {
            continue;
        }
        format::ByteBuffer mpBuf(pkt.payload);
        auto const         ridRes = mpBuf.getUnsignedVarInt64();
        auto const         xRes   = mpBuf.getFloat();
        auto const         yRes   = mpBuf.getFloat();
        auto const         zRes   = mpBuf.getFloat();
        if (ridRes && ridRes.value() == kRecordedPlayerRuntimeId && xRes && approx(xRes.value(), 15.0f) && yRes
            && approx(yRes.value(), 71.5f) && zRes && approx(zRes.value(), -4.0f)) {
            sawMovedPlayer = true;
        }
    }
    UNIFIED_CHECK(sawMovedPlayer);

    auto const anchorAfterStep = streamer.sampleEntityAnchor("");
    UNIFIED_CHECK(anchorAfterStep.has_value() && approx(anchorAfterStep->y, 71.5f));

    // 4. snapshotWorldEntities() contains the recorded player at feet-Y
    auto const worldEntities = streamer.snapshotWorldEntities();
    bool       hasRecorder   = false;
    for (auto const& ent : worldEntities) {
        if (ent.recorder && ent.player) {
            hasRecorder = true;
            UNIFIED_CHECK(ent.label == "HeroSteve");
            UNIFIED_CHECK(
                approx(ent.x, 15.0f) && approx(ent.y, 71.5f - camera::kPlayerEyeHeight) && approx(ent.z, -4.0f)
            );
            UNIFIED_CHECK(approx(ent.height, 1.8f));
        }
    }
    UNIFIED_CHECK(hasRecorder);

    // 5. Version-aware MovePlayer optional teleport byte across 1.26.x and CalVer 26.x targets
    auto verifyMovePlayerWireFormat = [&](std::string_view version, bool expectOptionalTeleportByte) {
        streamer.setTargetGameVersion(version);
        UNIFIED_CHECK(streamer.seekToTick(1, 0, &err));
        UNIFIED_CHECK(streamer.stepTicks(1, false, 0) == 2);
        auto const batch    = streamer.popNextInjectBatch();
        bool       sawMoved = false;
        for (auto const& pkt : batch) {
            if (pkt.packetId != PacketIds::MovePlayer) {
                continue;
            }
            format::ByteBuffer mpBuf(pkt.payload);
            auto const         rid = mpBuf.getUnsignedVarInt64();
            for (int i = 0; i < 6; ++i) (void)mpBuf.getFloat();
            auto const mode = mpBuf.getByte();
            auto const og   = mpBuf.getBool();
            auto const ride = mpBuf.getUnsignedVarInt64();
            if (mode && mode.value() == 0u) {
                bool optOk = !expectOptionalTeleportByte;
                if (expectOptionalTeleportByte) {
                    auto const tpRes = mpBuf.getBool();
                    optOk            = tpRes && !tpRes.value();
                }
                auto const tick = mpBuf.getUnsignedVarInt64();
                if (rid && rid.value() == kRecordedPlayerRuntimeId && og && ride && optOk && tick
                    && mpBuf.mReadPointer == pkt.payload.size()) {
                    sawMoved = true;
                }
            }
        }
        UNIFIED_CHECK(sawMoved);
    };
    verifyMovePlayerWireFormat("1.26.20", false);
    verifyMovePlayerWireFormat("26.20", false);
    verifyMovePlayerWireFormat("1.26.40.05", true);
    verifyMovePlayerWireFormat("26.66", true);
    verifyMovePlayerWireFormat("", true);

    streamer.close();
    std::filesystem::remove_all(tempRoot, ec);
}

void testPassiveCacheRemotePlayerAndChunkRollover() {
    using namespace playback::core;
    using namespace playback::core::format;
    using namespace playback::core::protocol;
    using namespace playback::core::recording;

    auto const      tempRoot = std::filesystem::temp_directory_path() / "pb_stage4_2_cache_rollover_test";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    std::filesystem::create_directories(tempRoot, ec);
    ScopedUnifiedHost host(tempRoot);

    std::array<uint8_t, 16> const remoteUuid{
        0x31,
        0x32,
        0x33,
        0x34,
        0x35,
        0x36,
        0x47,
        0x38,
        0x89,
        0x3a,
        0x3b,
        0x3c,
        0x3d,
        0x3e,
        0x3f,
        0x40,
    };

    auto makePlayerListAdd = [&](int64_t uid, std::array<uint8_t, 16> const& uuid, std::string_view name) {
        ByteBuffer plBuf;
        plBuf.writeUnsignedVarInt(1u);
        plBuf.writeByte(1u);
        plBuf.writeByte(0u);
        plBuf.write(uuid.data(), uuid.size());
        plBuf.writeVarInt64(uid);
        plBuf.writeString(name);
        plBuf.write("\xaa\xbb\xcc\xdd", 4);
        return std::move(plBuf.mBuffer);
    };

    // 1. PassiveWorldCache ignores remote PlayerList entry 0 when StartGameIdentity is already known
    {
        PassiveWorldCache cache;
        ByteBuffer        sgBuf;
        sgBuf.writeVarInt64(-101);
        sgBuf.writeUnsignedVarInt64(101ULL);
        sgBuf.writeVarInt(0);
        sgBuf.writeFloat(0.0f);
        sgBuf.writeFloat(70.0f);
        sgBuf.writeFloat(0.0f);
        sgBuf.writeFloat(0.0f);
        sgBuf.writeFloat(0.0f);
        cache.observePacket(PacketIds::StartGame, std::move(sgBuf.mBuffer));
        cache.observePacket(PacketIds::PlayerList, makePlayerListAdd(-202, remoteUuid, "RemoteBob"));

        UNIFIED_CHECK(!cache.localPlayerIdentity().has_value());

        PlaybackArchiveWriteOptions opts;
        opts.displayName = "RemotePlayerPreserve";
        PlaybackSnapshotContext ctx{};
        PlaybackArchiveWriter   writer;
        writer.begin(opts, ctx);
        cache.seedWriter(writer);
        writer.recordTick();
        std::string                 err;
        std::filesystem::path const outPath = tempRoot / "remote_preserve.playback";
        UNIFIED_CHECK(writer.finishAndSave(playback::ports::zipArchive(), outPath, &err));

        PlaybackArchiveReader          reader;
        std::vector<ReplayPacketEvent> snapPkts;
        UNIFIED_CHECK(reader.open(playback::ports::zipArchive(), outPath, &err));
        UNIFIED_CHECK(reader.loadChunkSnapshot(0, snapPkts, nullptr, &err));
        bool sawUnremappedRemote = false;
        for (auto const& pkt : snapPkts) {
            if (pkt.packetId != PacketIds::PlayerList) {
                continue;
            }
            auto const entries = parsePlayerListHeaderEntries(pkt.payload);
            if (entries.size() == 1 && entries[0].uniqueId == -202 && entries[0].uuid == remoteUuid
                && entries[0].name == "RemoteBob") {
                sawUnremappedRemote = true;
            }
        }
        UNIFIED_CHECK(sawUnremappedRemote);
    }

    // 2. PlaybackArchiveWriter chunk rollover emits PlayerList before CreateLocalPlayer (AddPlayer)
    {
        PlaybackArchiveWriteOptions opts;
        opts.displayName   = "RolloverOrder";
        opts.ticksPerChunk = 2;
        PlaybackSnapshotContext ctx{};
        PlaybackArchiveWriter   writer;
        writer.begin(opts, ctx);

        std::array<uint8_t, 16> const localUuid{
            0x41,
            0x42,
            0x43,
            0x44,
            0x45,
            0x46,
            0x47,
            0x48,
            0x89,
            0x4a,
            0x4b,
            0x4c,
            0x4d,
            0x4e,
            0x4f,
            0x50,
        };
        writer.recordPacket(
            PacketIds::PlayerList,
            makePlayerListAdd(kRecordedPlayerUniqueId, kSyntheticRecordedPlayerUuid, "LocalHero")
        );
        MinimalAddPlayerSpec spec;
        spec.uuid = localUuid;
        spec.name = "LocalHero";
        writer.recordCreateLocalPlayer(encodeMinimalAddPlayer(spec));

        writer.recordTick();
        writer.recordTick(); // finalizes chunk 0
        writer.recordTick(); // opens chunk 1 with snapshot

        std::string                 err;
        std::filesystem::path const rolloverPath = tempRoot / "rollover.playback";
        UNIFIED_CHECK(writer.finishAndSave(playback::ports::zipArchive(), rolloverPath, &err));

        PlaybackArchiveReader          reader;
        std::vector<ReplayPacketEvent> chunk1Pkts;
        UNIFIED_CHECK(reader.open(playback::ports::zipArchive(), rolloverPath, &err));
        UNIFIED_CHECK(reader.loadChunkSnapshot(1, chunk1Pkts, nullptr, &err));

        int plIdx = -1;
        int apIdx = -1;
        for (int i = 0; i < static_cast<int>(chunk1Pkts.size()); ++i) {
            auto const pid = chunk1Pkts[static_cast<std::size_t>(i)].packetId;
            if (pid == PacketIds::PlayerList && plIdx < 0) plIdx = i;
            if (pid == PacketIds::AddPlayer && apIdx < 0) apIdx = i;
        }
        UNIFIED_CHECK(plIdx >= 0);
        UNIFIED_CHECK(apIdx >= 0);
        UNIFIED_CHECK(plIdx < apIdx);
    }

    std::filesystem::remove_all(tempRoot, ec);
}

void testDynamicActionRegistryAndSelfDescribingChunks() {
    using namespace playback::core::action;
    using namespace playback::core::format;

    // 1. ActionHandlerRegistry: handler registration, duplicate/empty rejection, find, bindTable, dispatch, resetAll
    {
        struct TestActionContext final : public IActionContext {
            int         score{0};
            std::string lastError;
            bool        hasFailed{false};

            void fail(std::string error) override {
                hasFailed = true;
                lastError = std::move(error);
            }

            [[nodiscard]] bool failed() const noexcept override { return hasFailed; }
        };

        struct CustomAlphaHandler final : public IActionHandler {
            std::string actionName;
            int&        hits;

            CustomAlphaHandler(std::string nameValue, int& hitCount)
            : actionName(std::move(nameValue)),
              hits(hitCount) {}

            [[nodiscard]] std::string_view name() const noexcept override { return actionName; }

            void handle(IActionContext& ctx, ByteBuffer& data) override {
                static_cast<TestActionContext&>(ctx).score += 100;
                auto const remaining  = data.view().substr(static_cast<std::size_t>(data.mReadPointer));
                hits                 += static_cast<int>(remaining.size());
                data.mReadPointer     = data.getWritePointer();
            }
        };

        struct CustomResetHandler final : public IActionHandler {
            int& resetCount;
            int& callCount;

            CustomResetHandler(int& resets, int& calls) : resetCount(resets), callCount(calls) {}

            [[nodiscard]] std::string_view name() const noexcept override { return "custom:reset_probe"; }

            void handle(IActionContext& ctx, ByteBuffer& data) override {
                auto const remaining = data.view().substr(static_cast<std::size_t>(data.mReadPointer));
                static_cast<TestActionContext&>(ctx).score += static_cast<int>(remaining.size());
                data.mReadPointer                           = data.getWritePointer();
                ++callCount;
            }

            void onReset() override { ++resetCount; }
        };

        ActionHandlerRegistry registry;
        int                   alphaHits  = 0;
        int                   dupHits    = 0;
        int                   resetCount = 0;
        int                   probeCalls = 0;

        UNIFIED_CHECK(!registry.registerHandler(nullptr));
        UNIFIED_CHECK(!registry.registerHandler(std::make_unique<CustomAlphaHandler>("", dupHits)));
        UNIFIED_CHECK(registry.registerHandler(std::make_unique<CustomAlphaHandler>("custom:alpha", alphaHits)));
        UNIFIED_CHECK(!registry.registerHandler(std::make_unique<CustomAlphaHandler>("custom:alpha", dupHits)));
        UNIFIED_CHECK(registry.registerHandler(std::make_unique<CustomResetHandler>(resetCount, probeCalls)));
        UNIFIED_CHECK(registry.find("custom:alpha") != nullptr);
        UNIFIED_CHECK(registry.find("custom:reset_probe") != nullptr);
        UNIFIED_CHECK(registry.find("custom:missing") == nullptr);

        ChunkActionTable table;
        uint32_t const   idAlpha = table.intern("custom:alpha");
        uint32_t const   idProbe = table.intern("custom:reset_probe");
        uint32_t const   idMiss  = table.intern("custom:missing");
        UNIFIED_CHECK(idAlpha == 0 && idProbe == 1 && idMiss == 2);
        UNIFIED_CHECK(table.intern("custom:alpha") == 0);
        UNIFIED_CHECK(table.size() == 3);

        auto const bound = registry.bindTable(table.names());
        UNIFIED_CHECK(bound.size() == 3);
        UNIFIED_CHECK(table.nameAt(idAlpha) == "custom:alpha");
        UNIFIED_CHECK(table.nameAt(idMiss) == "custom:missing");
        UNIFIED_CHECK(bound.hasHandler(idAlpha));
        UNIFIED_CHECK(bound.hasHandler(idProbe));
        UNIFIED_CHECK(!bound.hasHandler(idMiss));

        TestActionContext ctx;
        ByteBuffer        alphaBuf(std::string_view("abcd"));
        ByteBuffer        probeBuf(std::string_view("abcd"));
        ByteBuffer        directAlphaBuf(std::string_view("xy"));
        ByteBuffer        missBuf(std::string_view("abcd"));
        UNIFIED_CHECK(bound.tryDispatch(idAlpha, ctx, alphaBuf));
        bound.dispatch(idProbe, ctx, probeBuf);
        UNIFIED_CHECK(!bound.tryDispatch(idMiss, ctx, missBuf));
        registry.dispatch("custom:alpha", ctx, directAlphaBuf);

        // Default IActionContext throws on unhandled actions; non-throwing contexts record failure via fail().
        IActionContext throwingCtx;
        bool           threwOnRegistryUnknown = false;
        try {
            registry.dispatch("custom:missing", throwingCtx, missBuf);
        } catch (std::runtime_error const&) {
            threwOnRegistryUnknown = true;
        }
        UNIFIED_CHECK(threwOnRegistryUnknown);

        bool threwOnBoundUnknown = false;
        try {
            bound.dispatch(idMiss, throwingCtx, missBuf);
        } catch (std::runtime_error const&) {
            threwOnBoundUnknown = true;
        }
        UNIFIED_CHECK(threwOnBoundUnknown);

        UNIFIED_CHECK(ctx.score == 204);
        UNIFIED_CHECK(alphaHits == 6 && dupHits == 0 && probeCalls == 1);
        UNIFIED_CHECK(!ctx.failed());

        registry.dispatch("custom:missing", ctx, missBuf);
        UNIFIED_CHECK(ctx.failed() && !ctx.lastError.empty());

        TestActionContext boundFailCtx;
        bound.dispatch(idMiss, boundFailCtx, missBuf);
        UNIFIED_CHECK(boundFailCtx.failed() && !boundFailCtx.lastError.empty());

        // Verify ByteBuffer move/copy rebinds mView for SSO-sized owned buffers.
        {
            ByteBuffer owned;
            owned.write("hello", 5);
            ByteBuffer copied(owned);
            UNIFIED_CHECK(copied.view() == "hello");
            UNIFIED_CHECK(copied.mView.data() == copied.mBuffer.data());

            ByteBuffer moved(std::move(owned));
            UNIFIED_CHECK(moved.view() == "hello");
            UNIFIED_CHECK(moved.mView.data() == moved.mBuffer.data());
        }

        registry.resetAll();
        UNIFIED_CHECK(resetCount == 1);

        ChunkActionTable badTable;
        std::string      tableErr;
        UNIFIED_CHECK(!badTable.reset({"dup", "dup"}, &tableErr));
        UNIFIED_CHECK(!badTable.reset({""}, &tableErr));
        UNIFIED_CHECK(badTable.reset({"one", "two"}, &tableErr));
        UNIFIED_CHECK(badTable.contains(0) && badTable.contains(1) && !badTable.contains(2));
        UNIFIED_CHECK(badTable.nameAt(1) == "two");
    }

    // 2. PlaybackChunkWriter + PlaybackChunkReader self-describing chunk with custom + unknown actions
    {
        struct CustomMarkerPulseHandler final : public IActionHandler {
            std::string& observedPulse;
            int&         pulseCalls;

            CustomMarkerPulseHandler(std::string& pulse, int& calls) : observedPulse(pulse), pulseCalls(calls) {}

            [[nodiscard]] std::string_view name() const noexcept override { return "custom:marker_pulse"; }

            void handle(IActionContext& ctx, ByteBuffer& data) override {
                (void)ctx;
                auto const remaining = data.view().substr(static_cast<std::size_t>(data.mReadPointer));
                observedPulse.assign(remaining);
                data.mReadPointer = data.getWritePointer();
                ++pulseCalls;
            }
        };

        struct CustomChunkSink final : public IPlaybackActionSink {
            int                                              snapshotBegins = 0;
            int                                              snapshotEnds   = 0;
            std::vector<PlaybackSnapshotContext>             contexts;
            int                                              nextTicks = 0;
            std::vector<std::pair<std::string, std::string>> unknownActions;

            void onSnapshotBegin() override { ++snapshotBegins; }
            void onSnapshotEnd() override { ++snapshotEnds; }
            void onSnapshotContext(PlaybackSnapshotContext const& ctx) override { contexts.push_back(ctx); }
            void onNextTick() override { ++nextTicks; }
            void onUnknownAction(std::string_view actionName, std::string_view payload) override {
                unknownActions.emplace_back(std::string(actionName), std::string(payload));
            }
        };

        PlaybackSnapshotContext expectedCtx{};
        expectedCtx.dimensionId   = 0;
        expectedCtx.x             = 12.0f;
        expectedCtx.y             = 64.0f;
        expectedCtx.z             = -4.0f;
        expectedCtx.dimensionName = "minecraft:overworld";

        PlaybackChunkWriter writer;
        writer.writeHeader();
        writer.startSnapshot();
        writer.writeSnapshotContext(expectedCtx);
        writer.endSnapshot();

        writer.startAction("custom:marker_pulse");
        writer.stream().write("pulse_payload_123", 17);
        writer.finishAction("custom:marker_pulse");

        writer.startAction("custom:unhandled_future");
        writer.stream().write("future_bytes", 12);
        writer.finishAction("custom:unhandled_future");

        writer.writeNextTick();
        std::string const chunkBytes = writer.popBuffer();

        PlaybackChunkReader reader;
        std::string         observedPulse;
        int                 pulseCalls = 0;
        UNIFIED_CHECK(reader.actionRegistry().registerHandler(
            std::make_unique<CustomMarkerPulseHandler>(observedPulse, pulseCalls)
        ));

        std::string err;
        UNIFIED_CHECK(reader.open(chunkBytes, &err));
        UNIFIED_CHECK(reader.actionTable().size() == 4);

        CustomChunkSink sink;
        UNIFIED_CHECK(reader.readSnapshot(sink, &err));
        UNIFIED_CHECK(sink.snapshotBegins == 1 && sink.snapshotEnds == 1);
        UNIFIED_CHECK(sink.contexts.size() == 1 && sink.contexts[0] == expectedCtx);

        bool reachedEnd = false;
        UNIFIED_CHECK(reader.readUntilNextTick(sink, reachedEnd, &err));
        UNIFIED_CHECK(!reachedEnd);
        UNIFIED_CHECK(pulseCalls == 1);
        UNIFIED_CHECK(observedPulse == "pulse_payload_123");
        UNIFIED_CHECK(sink.unknownActions.size() == 1);
        UNIFIED_CHECK(sink.unknownActions[0].first == "custom:unhandled_future");
        UNIFIED_CHECK(sink.unknownActions[0].second == "future_bytes");
        UNIFIED_CHECK(sink.nextTicks == 1);
    }
}

void testRecordingViewModel() {
    using namespace playback::state::recording;

    class FakeRecordingSession final : public playback::ports::IRecordingSession {
    public:
        bool        replayMode{false};
        bool        active{false};
        bool        pending{false};
        std::string pendingName{"2026-12-08_00-00-00"};
        bool        saveResult{true};
        int         saveCalls{0};
        int         discardCalls{0};
        int         discardPendingCalls{0};
        std::string lastSavedName;

        [[nodiscard]] bool        isReplayMode() const override { return replayMode; }
        [[nodiscard]] bool        isActive() const override { return active; }
        [[nodiscard]] bool        hasPendingRecording() const override { return pending; }
        [[nodiscard]] std::string pendingRecordingName() const override { return pendingName; }

        bool savePendingRecording(std::string_view name) override {
            ++saveCalls;
            lastSavedName.assign(name);
            if (saveResult) {
                pending = false;
            }
            return saveResult;
        }

        void discard() override {
            ++discardCalls;
            active = false;
        }

        void discardPendingRecording() override {
            ++discardPendingCalls;
            pending = false;
        }
    };

    // 1. ConfirmCancel -> ConfirmCancelOrDelete calls discard() and closes dialog
    {
        FakeRecordingSession session;
        session.active = true;
        RecordingViewModel vm(&session);

        UNIFIED_CHECK(!vm.isDialogVisible());
        UNIFIED_CHECK(vm.snapshotState().activeDialog == RecordDialogKind::None);

        vm.openDialog(RecordDialogKind::ConfirmCancel);
        UNIFIED_CHECK(vm.isDialogVisible());
        auto ui = vm.snapshotState();
        UNIFIED_CHECK(ui.isVisible());
        UNIFIED_CHECK(ui.activeDialog == RecordDialogKind::ConfirmCancel);
        UNIFIED_CHECK(ui.openPopupPending);

        vm.dispatch(actions::MarkPopupOpened{});
        UNIFIED_CHECK(!vm.snapshotState().openPopupPending);

        vm.dispatch(actions::ConfirmCancelOrDelete{});
        UNIFIED_CHECK(session.discardCalls == 0);
        vm.tick();
        UNIFIED_CHECK(session.discardCalls == 1);
        UNIFIED_CHECK(!vm.isDialogVisible());
        UNIFIED_CHECK(vm.snapshotState().activeDialog == RecordDialogKind::None);
    }

    // 2. ConfirmCancel -> Dismiss closes without calling discard()
    {
        FakeRecordingSession session;
        session.active = true;
        RecordingViewModel vm(&session);
        vm.openDialog(RecordDialogKind::ConfirmCancel);
        vm.dispatch(actions::Dismiss{});
        vm.tick();
        UNIFIED_CHECK(session.discardCalls == 0);
        UNIFIED_CHECK(!vm.isDialogVisible());
    }

    // 3. SaveName loads pendingRecordingName(), UpdateSaveName + ConfirmSave reopens on failure and closes on success
    {
        FakeRecordingSession session;
        session.pending     = true;
        session.pendingName = "AutoClip_01";
        session.saveResult  = false;
        RecordingViewModel vm(&session);

        vm.openDialog(RecordDialogKind::SaveName);
        auto ui = vm.snapshotState();
        UNIFIED_CHECK(ui.activeDialog == RecordDialogKind::SaveName);
        UNIFIED_CHECK(ui.openPopupPending);
        UNIFIED_CHECK(ui.saveName == "AutoClip_01");

        vm.dispatch(actions::MarkPopupOpened{});
        UNIFIED_CHECK(!vm.snapshotState().openPopupPending);

        vm.dispatch(actions::UpdateSaveName{"RenamedClip"});
        UNIFIED_CHECK(vm.snapshotState().saveName == "RenamedClip");
        vm.dispatch(actions::ConfirmSave{});
        vm.tick();

        // Save failed -> stays on SaveName with openPopupPending == true
        UNIFIED_CHECK(session.saveCalls == 1);
        UNIFIED_CHECK(session.lastSavedName == "RenamedClip");
        UNIFIED_CHECK(vm.isDialogVisible());
        ui = vm.snapshotState();
        UNIFIED_CHECK(ui.activeDialog == RecordDialogKind::SaveName);
        UNIFIED_CHECK(ui.openPopupPending);
        UNIFIED_CHECK(ui.saveName == "RenamedClip");

        // Retry with success -> closes dialog
        vm.dispatch(actions::MarkPopupOpened{});
        session.saveResult = true;
        vm.dispatch(actions::UpdateSaveName{"FinalClip"});
        vm.dispatch(actions::ConfirmSave{});
        vm.tick();

        UNIFIED_CHECK(session.saveCalls == 2);
        UNIFIED_CHECK(session.lastSavedName == "FinalClip");
        UNIFIED_CHECK(!vm.isDialogVisible());
        UNIFIED_CHECK(vm.snapshotState().activeDialog == RecordDialogKind::None);
    }

    // 4. SaveName -> RequestDeletePending -> ConfirmDelete -> KeepPending -> SaveName -> ConfirmDelete -> Discard
    {
        FakeRecordingSession session;
        session.pending     = true;
        session.pendingName = "DefaultName";
        RecordingViewModel vm(&session);

        vm.dispatch(actions::OpenDialog{RecordDialogKind::SaveName});
        vm.tick();
        UNIFIED_CHECK(vm.snapshotState().activeDialog == RecordDialogKind::SaveName);
        UNIFIED_CHECK(vm.snapshotState().saveName == "DefaultName");

        vm.dispatch(actions::UpdateSaveName{"EditedBeforeDelete"});
        vm.dispatch(actions::MarkPopupOpened{});
        vm.dispatch(actions::RequestDeletePending{});
        vm.tick();

        auto ui = vm.snapshotState();
        UNIFIED_CHECK(ui.activeDialog == RecordDialogKind::ConfirmDelete);
        UNIFIED_CHECK(ui.openPopupPending);

        vm.dispatch(actions::MarkPopupOpened{});
        vm.dispatch(actions::KeepPending{});
        vm.tick();

        ui = vm.snapshotState();
        UNIFIED_CHECK(ui.activeDialog == RecordDialogKind::SaveName);
        UNIFIED_CHECK(ui.openPopupPending);
        UNIFIED_CHECK(ui.saveName == "EditedBeforeDelete");

        vm.dispatch(actions::RequestDeletePending{});
        vm.tick();
        UNIFIED_CHECK(vm.snapshotState().activeDialog == RecordDialogKind::ConfirmDelete);

        vm.dispatch(actions::ConfirmCancelOrDelete{});
        vm.tick();
        UNIFIED_CHECK(session.discardPendingCalls == 1);
        UNIFIED_CHECK(!vm.isDialogVisible());
        UNIFIED_CHECK(vm.snapshotState().activeDialog == RecordDialogKind::None);
    }

    // 5. Stale recording, replay mode, and setSession(nullptr) close open dialogs cleanly
    {
        FakeRecordingSession session;
        session.active = true;
        RecordingViewModel vm(&session);

        // ConfirmCancel closed when !isActive() without executing queued discard
        vm.openDialog(RecordDialogKind::ConfirmCancel);
        session.active = false;
        vm.dispatch(actions::ConfirmCancelOrDelete{});
        vm.tick();
        UNIFIED_CHECK(session.discardCalls == 0);
        UNIFIED_CHECK(!vm.isDialogVisible());

        // SaveName closed when !hasPendingRecording() without executing queued save
        session.pending = true;
        vm.openDialog(RecordDialogKind::SaveName);
        session.pending = false;
        vm.dispatch(actions::ConfirmSave{});
        vm.tick();
        UNIFIED_CHECK(session.saveCalls == 0);
        UNIFIED_CHECK(!vm.isDialogVisible());

        // ConfirmDelete closed when !hasPendingRecording()
        session.pending = true;
        vm.openDialog(RecordDialogKind::SaveName);
        vm.dispatch(actions::RequestDeletePending{});
        vm.tick();
        UNIFIED_CHECK(vm.snapshotState().activeDialog == RecordDialogKind::ConfirmDelete);
        session.pending = false;
        vm.tick();
        UNIFIED_CHECK(!vm.isDialogVisible());

        // Replay mode closes active dialog
        session.pending    = true;
        session.replayMode = false;
        vm.openDialog(RecordDialogKind::SaveName);
        UNIFIED_CHECK(vm.isDialogVisible());
        session.replayMode = true;
        vm.tick();
        UNIFIED_CHECK(!vm.isDialogVisible());

        // setSession(nullptr) clears open dialog and pending actions
        session.replayMode = false;
        session.active     = true;
        vm.openDialog(RecordDialogKind::ConfirmCancel);
        vm.dispatch(actions::ConfirmCancelOrDelete{});
        vm.setSession(nullptr);
        UNIFIED_CHECK(!vm.isDialogVisible());
        UNIFIED_CHECK(vm.snapshotState().activeDialog == RecordDialogKind::None);
        vm.setSession(&session);
        vm.tick();
        UNIFIED_CHECK(session.discardCalls == 0);
    }
}

} // namespace

void runCoreUnifiedEngineTests() {
    testRecordingHudModel();
    testReplayWorldSpec();
    testPassiveWorldCacheAndRecordingEngine();
    testRecordingPendingAndWorldExit();
    testReplayClockAndCamera();
    testReplayWorldLifecycleAndPacketSession();
    testCameraBasisMath();
    testReplayIdentityConstants();
    testEntityVisibilityDiff();
    testBedrockWireCodecAndRoster();
    testRecordingAndReplayPlayerPipeline();
    testPassiveCacheRemotePlayerAndChunkRollover();
    testDynamicActionRegistryAndSelfDescribingChunks();
    testRecordingViewModel();
    if (gUnifiedFailureCount != 0) {
        std::cerr << gUnifiedFailureCount << " CoreUnifiedEngineTests failure(s)\n";
        std::exit(1);
    }
}
