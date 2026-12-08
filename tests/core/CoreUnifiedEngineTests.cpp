#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/core/recording/RecordingEngine.h"
#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/core/replay/PacketReplaySession.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayClock.h"
#include "playback/core/replay/ReplayPacketStreamer.h"
#include "playback/core/replay/ReplayWorldLifecycle.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/core/ui/RecordingHudModel.h"
#include "playback/keyframe/CameraTimelineEvaluator.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/platform/common/LibzipArchive.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"

#include <glm/vec4.hpp>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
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
    playback::ports::RuntimeCapabilities caps{true, true, true, true};
    bool                                 inWorld{true};
    bool                                 inServer{false};
    bool                                 leaveDone{true};
    std::filesystem::path                worldsRoot;
    playback::ports::LivePose            livePose{12.5f, 70.0f, -8.25f, 45.0f, -10.0f, 70.0f, true};
    bool                                 packetCaptureEnabled{false};
    bool                                 cameraOverrideActive{false};
    float                                camX{0.0f}, camY{0.0f}, camZ{0.0f};
    bool                                 thirdPerson{false};
    bool                                 simPaused{false};
    float                                simTimeScale{1.0f};
    bool                                 isolationActive{false};
    bool                                 isolationJoined{false};
    bool                                 suppressSubTick{false};
    uint64_t                             subChunkReqCount{0};
    int                                  launchCount{0};
    int                                  leaveCount{0};
    int                                  deleteCount{0};
    std::vector<uint16_t>                injectedPacketIds;
    InboundPacketObserver                observer;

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
    [[nodiscard]] bool injectPacketOnGameThread(uint16_t packetId, std::string_view) override {
        injectedPacketIds.push_back(packetId);
        return true;
    }
    [[nodiscard]] uint64_t subChunkRequestCount() const noexcept override { return subChunkReqCount; }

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
    playback::platform::common::LibzipArchive mZip;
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

    // 1. Record a real .playback archive with RecordingEngine
    RecordingEngine recorder(runtime, tempRoot / "replays");
    recorder.attachPacketObserver();
    runtime.emitInboundPacket(protocol::PacketIds::StartGame, "sg_payload");
    runtime.emitInboundPacket(protocol::PacketIds::FullChunkData, "chunk_0");
    runtime.emitInboundPacket(protocol::PacketIds::SubChunkPacket, "subchunk_0");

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

    // Phase 1 injects FullChunkData + SetTime; simulate SubChunkRequest delta to trigger Phase 2 SubChunkPacket wave
    runtime.subChunkReqCount = 3;
    for (int i = 0; i < 6; ++i) {
        session.tickFrame(0.1f);
    }
    bool sawFullChunk = false;
    bool sawSubChunk  = false;
    for (uint16_t pid : runtime.injectedPacketIds) {
        if (pid == protocol::PacketIds::FullChunkData) sawFullChunk = true;
        if (pid == protocol::PacketIds::SubChunkPacket) sawSubChunk = true;
    }
    UNIFIED_CHECK(sawFullChunk);
    UNIFIED_CHECK(sawSubChunk);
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
    if (gUnifiedFailureCount != 0) {
        std::cerr << gUnifiedFailureCount << " CoreUnifiedEngineTests failure(s)\n";
        std::exit(1);
    }
}
