#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/core/recording/RecordingEngine.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/core/ui/RecordingHudModel.h"
#include "playback/platform/common/LibzipArchive.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"

#include <cstdlib>
#include <filesystem>
#include <iostream>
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
    InboundPacketObserver                observer;

    [[nodiscard]] playback::ports::RuntimeCapabilities capabilities() const noexcept override { return caps; }
    [[nodiscard]] bool                                 isInWorld() const noexcept override { return inWorld; }
    [[nodiscard]] bool                                 isInServer() const noexcept override { return inServer; }
    [[nodiscard]] bool                                 isLeaveWorldDone() const noexcept override { return leaveDone; }
    [[nodiscard]] std::filesystem::path                worldsRootPath() const override { return worldsRoot; }
    [[nodiscard]] playback::ports::LivePose            readLivePose() const override { return livePose; }
    [[nodiscard]] std::vector<playback::ports::WorldEntitySnapshot> queryWorldEntities() const override { return {}; }

    void applyCameraOverride(float, float, float, float, float, float) override {}
    void clearCameraOverride() override {}
    void setThirdPerson(bool) override {}
    void setSimulationPaused(bool) override {}
    void setSimulationTimeScale(float) override {}
    void setHudHidden(bool) override {}

    void launchWorldAsync(std::string, std::string, LaunchWorldCallback onResult) override {
        if (onResult) onResult(true, {});
    }
    void requestLeaveWorldAsync() override { leaveDone = true; }
    void deleteWorldAsync(std::string, std::filesystem::path) override {}

    void setInboundPacketObserver(InboundPacketObserver cb) override { observer = std::move(cb); }
    void setPacketCaptureEnabled(bool active) override { packetCaptureEnabled = active; }
    void setReplayIsolation(bool, bool, bool) override {}
    void enqueueGameThread(GameThreadTask task) override {
        if (task) task();
    }
    [[nodiscard]] bool injectPacketOnGameThread(uint16_t, std::string_view) override { return true; }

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

    [[nodiscard]] std::filesystem::path modDir() const override { return mRoot; }
    [[nodiscard]] std::filesystem::path dataDir() const override { return mRoot / "data"; }
    [[nodiscard]] std::filesystem::path configDir() const override { return mRoot / "config"; }
    [[nodiscard]] playback::configuration::Config& config() override { return mConfig; }
    void                                           log(playback::ports::LogLevel, std::string_view) const override {}
    [[nodiscard]] playback::ports::PlatformTraits  traits() const noexcept override { return {}; }
    bool patchVtableSlot(void**, void*, void**) override { return false; }
    void requestFilePick(playback::ports::FilePickRequest, playback::ports::FilePickCallback cb) override {
        if (cb) cb(std::nullopt);
    }
    bool                                         revealPath(std::filesystem::path const&) override { return false; }
    [[nodiscard]] playback::ports::UiFontPaths   uiFontPaths() const override { return {}; }
    bool                                         requestDeferredWindowClose(void*) override { return false; }
    [[nodiscard]] std::string                    currentGameVersion() const override { return "1.26.66.1"; }
    [[nodiscard]] int                            currentProtocolVersion() const override { return 944; }

private:
    std::filesystem::path                     mRoot;
    playback::ports::IPlatformHost*           mPrevHost{nullptr};
    bool                                      mHadZip{false};
    playback::ports::IZipArchive*             mPrevZip{nullptr};
    playback::configuration::Config          mConfig;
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

    auto const tempRoot = std::filesystem::temp_directory_path() / "pb_u5_world_spec_test";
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

    auto const tempRoot = std::filesystem::temp_directory_path() / "pb_u5_recording_engine_test";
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

    auto const thumbOpt = playback::ports::zipArchive().readEntry(savedPath, "thumbnail.png", 1024u * 1024u, &err);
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

} // namespace

void runCoreUnifiedEngineTests() {
    testRecordingHudModel();
    testReplayWorldSpec();
    testPassiveWorldCacheAndRecordingEngine();
    if (gUnifiedFailureCount != 0) {
        std::cerr << gUnifiedFailureCount << " CoreUnifiedEngineTests failure(s)\n";
        std::exit(1);
    }
}
