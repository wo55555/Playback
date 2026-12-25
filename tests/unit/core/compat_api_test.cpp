#include "playback/CompatApi.h"
#include "playback/integration/CompatClock.h"
#include "playback/profiles/SymbolContracts.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "testing/test_framework.h"

namespace playback::integration {
namespace {

class CompatStateGuard {
public:
    CompatStateGuard() = default;
    ~CompatStateGuard() {
        clearCompatReplayClock();
        clearCompatSessionSnapshot();
        setCompatRecorderSource(nullptr);
    }

    CompatStateGuard(CompatStateGuard const&)            = delete;
    CompatStateGuard& operator=(CompatStateGuard const&) = delete;
};

class ChannelGuard {
public:
    ChannelGuard(PlaybackApiV1 const* api, uint32_t handle) noexcept : mApi(api), mHandle(handle) {}
    ~ChannelGuard() { reset(); }

    void reset() noexcept {
        if (mApi != nullptr && mHandle != 0u) {
            mApi->unregisterChannel(mHandle);
            mHandle = 0u;
        }
    }

    ChannelGuard(ChannelGuard const&)            = delete;
    ChannelGuard& operator=(ChannelGuard const&) = delete;

private:
    PlaybackApiV1 const* mApi{nullptr};
    uint32_t             mHandle{0u};
};

class FakeCompatRecorderSource final : public ICompatRecorderSource {
public:
    bool    active{true};
    bool    paused{true};
    int64_t tick{777};
    bool    acceptWrites{true};

    std::string          lastChannel;
    uint32_t             lastKind{0u};
    uint32_t             lastVersion{0u};
    int64_t              lastActorRuntimeId{0};
    std::vector<uint8_t> lastPayload;

    [[nodiscard]] bool    isRecordingActive() const noexcept override { return active; }
    [[nodiscard]] bool    isRecordingPaused() const noexcept override { return paused; }
    [[nodiscard]] int64_t recordingCurrentTick() const noexcept override { return tick; }

    bool recordModData(
        std::string_view         channelName,
        uint32_t                 kind,
        uint32_t                 version,
        int64_t                  actorRuntimeId,
        std::span<uint8_t const> payload
    ) override {
        lastChannel        = std::string(channelName);
        lastKind           = kind;
        lastVersion        = version;
        lastActorRuntimeId = actorRuntimeId;
        lastPayload.assign(payload.begin(), payload.end());
        return acceptWrites;
    }
};

TEST(CompatApiTest, AcquiresV1TableAndRejectsUnsupportedVersion) {
    EXPECT_EQ(playback_acquire_api(0u), nullptr);
    EXPECT_EQ(playback_acquire_api(999u), nullptr);

    PlaybackApiV1 const* api = playback_acquire_api(PLAYBACK_API_VERSION);
    ASSERT_NE(api, nullptr);
    EXPECT_GE(api->structSize, static_cast<uint32_t>(sizeof(PlaybackApiV1)));
    EXPECT_EQ(api->apiVersion, PLAYBACK_API_VERSION);
    EXPECT_NE(api->getState, nullptr);
    EXPECT_NE(api->registerChannel, nullptr);
    EXPECT_NE(api->unregisterChannel, nullptr);
    EXPECT_NE(api->writeRecord, nullptr);

    EXPECT_FALSE(api->getState(nullptr));

    PlaybackState undersized{};
    undersized.structSize = static_cast<uint32_t>(sizeof(uint32_t));
    EXPECT_FALSE(api->getState(&undersized));

    PlaybackState valid{};
    EXPECT_TRUE(api->getState(&valid));
    EXPECT_EQ(valid.structSize, static_cast<uint32_t>(sizeof(PlaybackState)));
    EXPECT_EQ(valid.apiVersion, PLAYBACK_API_VERSION);
}

TEST(CompatApiTest, PublishesReplayClockSnapshotsAndSeekGeneration) {
    CompatStateGuard guard;

    PlaybackApiV1 const* api = playback_acquire_api(PLAYBACK_API_VERSION);
    ASSERT_NE(api, nullptr);

    PlaybackState baseline{};
    ASSERT_TRUE(api->getState(&baseline));

    CompatSessionSnapshot snapshot{};
    snapshot.replayActive            = true;
    snapshot.previewing              = true;
    snapshot.paused                  = true;
    snapshot.firstPersonFollow       = true;
    snapshot.currentTick             = 45;
    snapshot.totalTicks              = 600;
    snapshot.playbackSpeed           = 1.5;
    snapshot.replayTimeSeconds       = 2.25;
    snapshot.recordedPlayerRuntimeId = 1001u;
    snapshot.followedActorRuntimeId  = 2002u;
    publishCompatSessionSnapshot(snapshot);

    setCompatReplayClock(120, false);
    setCompatReplayPartial(0.5f);

    PlaybackState state{};
    ASSERT_TRUE(api->getState(&state));
    EXPECT_NE(state.flags & PLAYBACK_STATE_REPLAY_ACTIVE, 0u);
    EXPECT_NE(state.flags & PLAYBACK_STATE_REPLAY_PAUSED, 0u);
    EXPECT_NE(state.flags & PLAYBACK_STATE_PREVIEWING, 0u);
    EXPECT_NE(state.flags & PLAYBACK_STATE_HAS_TICK_ALPHA, 0u);
    EXPECT_EQ(state.cameraMode, static_cast<uint32_t>(PLAYBACK_CAMERA_FIRST_PERSON));
    EXPECT_EQ(state.playheadTick, 45);
    EXPECT_EQ(state.totalTicks, 600);
    EXPECT_EQ(state.currentTick, 120);
    EXPECT_NEAR(state.tickAlpha, 0.5f, 1e-6f);
    EXPECT_NEAR(state.replaySpeed, 1.5f, 1e-6f);
    EXPECT_NEAR(state.replayTimeSeconds, 2.25, 1e-9);
    EXPECT_EQ(state.recordedPlayerRuntimeId, 1001);
    EXPECT_EQ(state.followedActorRuntimeId, 2002);
    EXPECT_GT(state.seekGeneration, baseline.seekGeneration);

    setCompatReplayClock(200, true);
    PlaybackState jumped{};
    ASSERT_TRUE(api->getState(&jumped));
    EXPECT_EQ(jumped.currentTick, 200);
    EXPECT_GT(jumped.seekGeneration, state.seekGeneration);

    clearCompatReplayClock();
    clearCompatSessionSnapshot();

    PlaybackState cleared{};
    ASSERT_TRUE(api->getState(&cleared));
    constexpr uint32_t kReplayFlags = PLAYBACK_STATE_REPLAY_ACTIVE | PLAYBACK_STATE_REPLAY_PAUSED
                                    | PLAYBACK_STATE_PREVIEWING | PLAYBACK_STATE_HAS_TICK_ALPHA;
    EXPECT_EQ(cleared.flags & kReplayFlags, 0u);
    EXPECT_EQ(cleared.cameraMode, static_cast<uint32_t>(PLAYBACK_CAMERA_NONE));
    EXPECT_EQ(cleared.currentTick, 0);
    EXPECT_NEAR(cleared.tickAlpha, 0.0f, 1e-6f);
    EXPECT_GT(cleared.seekGeneration, jumped.seekGeneration);
}

TEST(CompatApiTest, ForwardsRecordingStateAndModDataViaRecorderSource) {
    CompatStateGuard         guard;
    FakeCompatRecorderSource fake;
    setCompatRecorderSource(&fake);

    PlaybackApiV1 const* api = playback_acquire_api(PLAYBACK_API_VERSION);
    ASSERT_NE(api, nullptr);

    PlaybackState state{};
    ASSERT_TRUE(api->getState(&state));
    EXPECT_NE(state.flags & PLAYBACK_STATE_RECORDING, 0u);
    EXPECT_NE(state.flags & PLAYBACK_STATE_RECORDING_PAUSED, 0u);
    EXPECT_EQ(state.currentTick, fake.tick);

    PlaybackChannelDesc desc{};
    desc.structSize = sizeof(PlaybackChannelDesc);
    desc.kind       = PLAYBACK_CHANNEL_EVENT;
    desc.version    = 3u;
    desc.name       = "compat_api_test_channel";

    uint32_t const handle = api->registerChannel(&desc);
    ASSERT_NE(handle, 0u);
    ChannelGuard channelGuard(api, handle);

    std::array<uint8_t, 4> const payload{0x10u, 0x20u, 0x30u, 0x40u};
    EXPECT_TRUE(api->writeRecord(handle, 42, payload.data(), static_cast<uint32_t>(payload.size())));
    EXPECT_EQ(fake.lastChannel, "compat_api_test_channel");
    EXPECT_EQ(fake.lastKind, static_cast<uint32_t>(PLAYBACK_CHANNEL_EVENT));
    EXPECT_EQ(fake.lastVersion, 3u);
    EXPECT_EQ(fake.lastActorRuntimeId, 42);
    EXPECT_EQ(fake.lastPayload, (std::vector<uint8_t>{0x10u, 0x20u, 0x30u, 0x40u}));

    std::vector<uint8_t> const oversized(PLAYBACK_MOD_DATA_MAX_RECORD_SIZE + 1u, 0xAAu);
    EXPECT_FALSE(api->writeRecord(handle, 42, oversized.data(), static_cast<uint32_t>(oversized.size())));

    channelGuard.reset();
    EXPECT_FALSE(api->writeRecord(handle, 42, payload.data(), static_cast<uint32_t>(payload.size())));
}

TEST(CompatApiTest, ResolvesCompatCameraPriorityOrder) {
    CompatCameraResolveInput input{};
    input.exporting                       = true;
    input.exportRenderShot                = CompatTrackCameraShot{CompatTrackCameraMode::FirstPerson, "render_actor"};
    input.exportTimelineShot              = CompatTrackCameraShot{CompatTrackCameraMode::ThirdPerson, "timeline_actor"};
    input.interactiveFollow               = true;
    input.interactiveThirdPerson          = false;
    input.interactiveSubject              = "interactive_actor";
    input.previewPersonShot               = true;
    input.previewPersonThirdPerson        = true;
    input.previewPersonSubject            = "preview_actor";
    input.previewCustomThirdPerson        = true;
    input.previewCustomThirdPersonSubject = "custom_tp_actor";

    auto result = resolveCompatCamera(input);
    EXPECT_TRUE(result.firstPersonFollow);
    EXPECT_FALSE(result.thirdPersonFollow);
    EXPECT_EQ(result.followedSubject, std::optional<std::string>{"render_actor"});

    input.exportRenderShot.reset();
    result = resolveCompatCamera(input);
    EXPECT_FALSE(result.firstPersonFollow);
    EXPECT_TRUE(result.thirdPersonFollow);
    EXPECT_EQ(result.followedSubject, std::optional<std::string>{"timeline_actor"});

    input.exporting = false;
    result          = resolveCompatCamera(input);
    EXPECT_TRUE(result.firstPersonFollow);
    EXPECT_FALSE(result.thirdPersonFollow);
    EXPECT_EQ(result.followedSubject, std::optional<std::string>{"interactive_actor"});

    input.interactiveFollow = false;
    result                  = resolveCompatCamera(input);
    EXPECT_FALSE(result.firstPersonFollow);
    EXPECT_TRUE(result.thirdPersonFollow);
    EXPECT_EQ(result.followedSubject, std::optional<std::string>{"preview_actor"});

    input.previewPersonShot = false;
    result                  = resolveCompatCamera(input);
    EXPECT_FALSE(result.firstPersonFollow);
    EXPECT_TRUE(result.thirdPersonFollow);
    EXPECT_EQ(result.followedSubject, std::optional<std::string>{"custom_tp_actor"});

    input.previewCustomThirdPerson = false;
    result                         = resolveCompatCamera(input);
    EXPECT_FALSE(result.firstPersonFollow);
    EXPECT_FALSE(result.thirdPersonFollow);
    EXPECT_FALSE(result.followedSubject.has_value());
}

} // namespace
} // namespace playback::integration

namespace playback::profiles {
namespace {

TEST(SymbolContractsTest, ResolvesOnlyApplicableKeys) {
    constexpr auto win = TargetAbi::WinX64;
    constexpr auto arm = TargetAbi::AndroidArm64;
    EXPECT_TRUE(resolve("client.update", win) == "ClientInstance::$update");
    EXPECT_TRUE(resolve("client.update", arm) == "android.slot.ci_update");
    EXPECT_TRUE(resolve("sub_chunk.reset", win) == game::sig::keys::SubChunkReset);
    EXPECT_FALSE(resolve("sub_chunk.reset", arm).has_value());
    EXPECT_FALSE(resolve("level.tick", win).has_value());
    EXPECT_TRUE(resolve("level.tick", arm) == "android.slot.level_tick");
    for (auto abi : {win, arm}) {
        EXPECT_FALSE(resolve("unknown", abi).has_value());
        EXPECT_FALSE(findLogicalForKey("", abi).has_value());
        EXPECT_FALSE(findLogicalForKey("unknown", abi).has_value());
    }
}

TEST(SymbolContractsTest, RoundTripsEveryPlatformKey) {
    for (auto const& c : kLogicalContracts) {
        for (auto abi : {TargetAbi::WinX64, TargetAbi::AndroidArm64}) {
            auto const key = abi == TargetAbi::WinX64 ? c.winKey : c.androidKey;
            EXPECT_EQ(contractAppliesTo(c, abi), !key.empty());
            if (key.empty()) {
                EXPECT_FALSE(resolve(c.logical, abi).has_value());
                continue;
            }
            EXPECT_TRUE(resolve(c.logical, abi) == key);
            EXPECT_TRUE(findLogicalForKey(key, abi) == c.logical);
        }
    }
}

TEST(SymbolContractsTest, ReportsMissingRequiredSymbolsAndSignatures) {
    for (auto abi : {TargetAbi::WinX64, TargetAbi::AndroidArm64}) {
        std::vector<SymbolBinding>    symbols;
        std::vector<SignatureBinding> signatures;
        for (auto const& c : kLogicalContracts) {
            if (!c.required || !contractAppliesTo(c, abi)) continue;
            auto const key = abi == TargetAbi::WinX64 ? c.winKey : c.androidKey;
            if (symbols.size() == signatures.size()) symbols.push_back({key});
            else signatures.push_back({key, "01"});
        }
        ASSERT_FALSE(symbols.empty());
        ASSERT_FALSE(signatures.empty());
        TargetProfile profile{};
        profile.symbols    = symbols;
        profile.signatures = signatures;
        EXPECT_TRUE(missingRequiredContracts(profile, abi).empty());

        profile.symbols = profile.symbols.subspan(1);
        auto missing    = missingRequiredContracts(profile, abi);
        ASSERT_EQ(missing.size(), 1u);
        EXPECT_TRUE(findLogicalForKey(symbols.front().key, abi) == missing.front());

        profile.symbols    = symbols;
        profile.signatures = profile.signatures.subspan(1);
        missing            = missingRequiredContracts(profile, abi);
        ASSERT_EQ(missing.size(), 1u);
        EXPECT_TRUE(findLogicalForKey(signatures.front().key, abi) == missing.front());
    }
}

} // namespace
} // namespace playback::profiles
