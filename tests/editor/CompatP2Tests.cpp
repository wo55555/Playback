#include "playback/CompatApi.h"
#include "playback/audio/MemorySoundAttenuation.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/ModDataCodec.h"
#include "playback/integration/CompatClock.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/keyframe/CameraTimelineEvaluator.h"
#include "playback/packet/CustomPacketFilter.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

namespace {

int gFailureCount = 0;

void check(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL line " << line << ": " << expr << '\n';
    ++gFailureCount;
}

bool approxEqual(float a, float b, float eps = 1e-4f) { return std::abs(a - b) <= eps; }

#define CHECK(cond) check((cond), #cond, __LINE__)

void testCompatApiLayoutAndVersion() {
    static_assert(PLAYBACK_API_VERSION == 1u);
    static_assert(PLAYBACK_MOD_DATA_MAX_NAME_LENGTH == 64u);
    static_assert(PLAYBACK_MOD_DATA_MAX_RECORD_SIZE == 16384u);

    static_assert(std::is_standard_layout_v<PlaybackState>);
    static_assert(std::is_trivially_copyable_v<PlaybackState>);
    static_assert(sizeof(PlaybackState) == 72);
    static_assert(offsetof(PlaybackState, structSize) == 0);
    static_assert(offsetof(PlaybackState, apiVersion) == 4);
    static_assert(offsetof(PlaybackState, flags) == 8);
    static_assert(offsetof(PlaybackState, cameraMode) == 12);
    static_assert(offsetof(PlaybackState, playheadTick) == 16);
    static_assert(offsetof(PlaybackState, totalTicks) == 20);
    static_assert(offsetof(PlaybackState, replaySpeed) == 24);
    static_assert(offsetof(PlaybackState, tickAlpha) == 28);
    static_assert(offsetof(PlaybackState, replayTimeSeconds) == 32);
    static_assert(offsetof(PlaybackState, currentTick) == 40);
    static_assert(offsetof(PlaybackState, followedActorRuntimeId) == 48);
    static_assert(offsetof(PlaybackState, recordedPlayerRuntimeId) == 56);
    static_assert(offsetof(PlaybackState, seekGeneration) == 64);

    static_assert(std::is_standard_layout_v<PlaybackRecord>);
    static_assert(std::is_trivially_copyable_v<PlaybackRecord>);
    static_assert(offsetof(PlaybackRecord, structSize) == 0);
    static_assert(offsetof(PlaybackRecord, flags) == 4);
    static_assert(offsetof(PlaybackRecord, tick) == 8);
    static_assert(offsetof(PlaybackRecord, actorRuntimeId) == 16);
    static_assert(offsetof(PlaybackRecord, channelVersion) == 24);
    static_assert(offsetof(PlaybackRecord, size) == 28);
    static_assert(offsetof(PlaybackRecord, data) == 32);
    static_assert(sizeof(PlaybackRecord) == (sizeof(void*) == 8 ? 40 : 36));

    static_assert(std::is_standard_layout_v<PlaybackChannelDesc>);
    static_assert(std::is_trivially_copyable_v<PlaybackChannelDesc>);
    static_assert(offsetof(PlaybackChannelDesc, structSize) == 0);
    static_assert(offsetof(PlaybackChannelDesc, kind) == 4);
    static_assert(offsetof(PlaybackChannelDesc, version) == 8);
    static_assert(offsetof(PlaybackChannelDesc, reserved0) == 12);
    static_assert(offsetof(PlaybackChannelDesc, name) == 16);
    static_assert(offsetof(PlaybackChannelDesc, userData) == 16 + sizeof(void*));
    static_assert(offsetof(PlaybackChannelDesc, onRecord) == 16 + 2 * sizeof(void*));
    static_assert(offsetof(PlaybackChannelDesc, onReset) == 16 + 3 * sizeof(void*));
    static_assert(sizeof(PlaybackChannelDesc) == 16 + 4 * sizeof(void*));

    static_assert(std::is_standard_layout_v<PlaybackApiV1>);
    static_assert(std::is_trivially_copyable_v<PlaybackApiV1>);
    static_assert(offsetof(PlaybackApiV1, structSize) == 0);
    static_assert(offsetof(PlaybackApiV1, apiVersion) == 4);
    static_assert(offsetof(PlaybackApiV1, getState) == 8);
    static_assert(offsetof(PlaybackApiV1, registerChannel) == 8 + sizeof(void*));
    static_assert(offsetof(PlaybackApiV1, unregisterChannel) == 8 + 2 * sizeof(void*));
    static_assert(offsetof(PlaybackApiV1, writeRecord) == 8 + 3 * sizeof(void*));
    static_assert(sizeof(PlaybackApiV1) == 8 + 4 * sizeof(void*));

    CHECK(PLAYBACK_API_VERSION == 1u);
}

void testModDataCodecRoundTrip() {
    using namespace playback::core::format;

    // ModChannelDict round-trip.
    {
        std::vector<ModChannelDictEntry> const expected{
            {1u, static_cast<uint8_t>(PLAYBACK_CHANNEL_STATE), 1u,  "example:pose"   },
            {2u, static_cast<uint8_t>(PLAYBACK_CHANNEL_EVENT), 42u, "example:trigger"},
        };
        ByteBuffer buf;
        writeModChannelDict(buf, expected);

        ByteBuffer reader(buf.view());
        auto const decoded = readModChannelDict(reader);
        CHECK(decoded.has_value());
        if (decoded) {
            CHECK(*decoded == expected);
            CHECK(reader.mReadPointer == reader.getWritePointer());
        }
    }

    // ModStateBaseline round-trip.
    {
        std::vector<ModDataEntry> const expected{
            {1u, true,  0,     {0x01, 0x02, 0x03}},
            {1u, false, 12345, {}                },
            {2u, false, -77,   {0xAA, 0xBB}      },
        };
        ByteBuffer buf;
        writeModStateBaseline(buf, expected);

        ByteBuffer reader(buf.view());
        auto const decoded = readModStateBaseline(reader);
        CHECK(decoded.has_value());
        if (decoded) {
            CHECK(*decoded == expected);
            CHECK(reader.mReadPointer == reader.getWritePointer());
        }
    }

    // ModData single entry round-trip.
    {
        ModDataEntry const expected{
            7u,
            false,
            987654321LL,
            {0x10, 0x20, 0x30, 0x40}
        };
        ByteBuffer buf;
        writeModData(buf, expected);

        ByteBuffer reader(buf.view());
        auto const decoded = readModData(reader);
        CHECK(decoded.has_value());
        if (decoded) {
            CHECK(*decoded == expected);
            CHECK(reader.mReadPointer == reader.getWritePointer());
        }
    }

    // Bounds validation: channel name > 64 bytes rejected.
    {
        std::vector<ModChannelDictEntry> const bad{
            {1u, 0u, 1u, std::string(MaxModChannelNameLength + 1, 'a')}
        };
        ByteBuffer buf;
        writeModChannelDict(buf, bad);
        ByteBuffer reader(buf.view());
        CHECK(!readModChannelDict(reader).has_value());
    }

    // Bounds validation: empty channel name rejected.
    {
        std::vector<ModChannelDictEntry> const bad{
            {1u, 0u, 1u, ""}
        };
        ByteBuffer buf;
        writeModChannelDict(buf, bad);
        ByteBuffer reader(buf.view());
        CHECK(!readModChannelDict(reader).has_value());
    }

    // Bounds validation: invalid channel kind (> 1) rejected.
    {
        std::vector<ModChannelDictEntry> const bad{
            {1u, 2u, 1u, "mod:bad_kind"}
        };
        ByteBuffer buf;
        writeModChannelDict(buf, bad);
        ByteBuffer reader(buf.view());
        CHECK(!readModChannelDict(reader).has_value());
    }

    // Bounds validation: channelId == 0 rejected.
    {
        std::vector<ModChannelDictEntry> const bad{
            {0u, 0u, 1u, "mod:zero_id"}
        };
        ByteBuffer buf;
        writeModChannelDict(buf, bad);
        ByteBuffer reader(buf.view());
        CHECK(!readModChannelDict(reader).has_value());
    }

    // Bounds validation: payload > 16384 bytes rejected.
    {
        ModDataEntry bad{
            1u,
            false,
            10,
            std::vector<uint8_t>(MaxModDataPayloadSize + 1, 0x5Au),
        };
        ByteBuffer buf;
        writeModData(buf, bad);
        ByteBuffer reader(buf.view());
        CHECK(!readModData(reader).has_value());
    }

    // Bounds validation: truncated payload rejected.
    {
        ByteBuffer buf;
        buf.writeUnsignedVarInt(1u);
        buf.writeBool(false);
        buf.writeVarInt64(5);
        buf.writeUnsignedVarInt(16u);
        uint8_t const partial[4] = {1, 2, 3, 4};
        buf.write(partial, sizeof(partial));

        ByteBuffer reader(buf.view());
        CHECK(!readModData(reader).has_value());
    }
}

struct CapturedModRecord {
    uint32_t             flags{};
    int64_t              tick{};
    int64_t              actorRuntimeId{};
    uint32_t             channelVersion{};
    bool                 dataWasNull{};
    std::vector<uint8_t> bytes;
};

struct ChannelSink {
    std::vector<CapturedModRecord>                records;
    int                                           resetCount{0};
    playback::integration::ModDataRegistry const* registry{nullptr};
    std::vector<bool>                             catchingUpDuringCallback;

    static void onRecord(void* userData, PlaybackRecord const* record) {
        auto* sink = static_cast<ChannelSink*>(userData);
        if (!sink || !record) return;
        CHECK(record->structSize == sizeof(PlaybackRecord));
        if (sink->registry != nullptr) {
            sink->catchingUpDuringCallback.push_back(sink->registry->isDeliveringLateJoinCatchUp());
        }
        CapturedModRecord captured;
        captured.flags          = record->flags;
        captured.tick           = record->tick;
        captured.actorRuntimeId = record->actorRuntimeId;
        captured.channelVersion = record->channelVersion;
        captured.dataWasNull    = (record->data == nullptr);
        if (record->size > 0 && record->data != nullptr) {
            captured.bytes.assign(record->data, record->data + record->size);
        }
        sink->records.push_back(std::move(captured));
    }

    static void onReset(void* userData) {
        auto* sink = static_cast<ChannelSink*>(userData);
        if (sink) ++sink->resetCount;
    }
};

void testModDataRegistryAndLateJoin() {
    playback::integration::ModDataRegistry registry;

    // Invalid descriptors must be rejected.
    {
        PlaybackChannelDesc bad{};
        CHECK(registry.registerChannel(bad) == 0u);

        bad.structSize = sizeof(PlaybackChannelDesc) - 1;
        bad.kind       = PLAYBACK_CHANNEL_STATE;
        bad.name       = "mod:small";
        CHECK(registry.registerChannel(bad) == 0u);

        bad.structSize = sizeof(PlaybackChannelDesc);
        bad.reserved0  = 1u;
        CHECK(registry.registerChannel(bad) == 0u);

        bad.reserved0 = 0u;
        bad.kind      = 99u;
        CHECK(registry.registerChannel(bad) == 0u);

        bad.kind = PLAYBACK_CHANNEL_STATE;
        bad.name = nullptr;
        CHECK(registry.registerChannel(bad) == 0u);

        bad.name = "";
        CHECK(registry.registerChannel(bad) == 0u);

        std::string const tooLong(PLAYBACK_MOD_DATA_MAX_NAME_LENGTH + 1, 'x');
        bad.name = tooLong.c_str();
        CHECK(registry.registerChannel(bad) == 0u);

        bad.name = "\xFF\xFE";
        CHECK(registry.registerChannel(bad) == 0u);
    }

    // Valid STATE and EVENT channel registration + duplicate rejection.
    ChannelSink stateSink;
    ChannelSink eventSink;

    PlaybackChannelDesc stateDesc{};
    stateDesc.structSize = sizeof(PlaybackChannelDesc);
    stateDesc.kind       = PLAYBACK_CHANNEL_STATE;
    stateDesc.version    = 3u;
    stateDesc.name       = "mod:state";
    stateDesc.userData   = &stateSink;
    stateDesc.onRecord   = &ChannelSink::onRecord;
    stateDesc.onReset    = &ChannelSink::onReset;

    PlaybackChannelDesc eventDesc{};
    eventDesc.structSize = sizeof(PlaybackChannelDesc);
    eventDesc.kind       = PLAYBACK_CHANNEL_EVENT;
    eventDesc.version    = 1u;
    eventDesc.name       = "mod:event";
    eventDesc.userData   = &eventSink;
    eventDesc.onRecord   = &ChannelSink::onRecord;
    eventDesc.onReset    = &ChannelSink::onReset;

    uint32_t const stateHandle = registry.registerChannel(stateDesc);
    uint32_t const eventHandle = registry.registerChannel(eventDesc);
    CHECK(stateHandle != 0u);
    CHECK(eventHandle != 0u);
    CHECK(stateHandle != eventHandle);
    CHECK(registry.registerChannel(stateDesc) == 0u);

    auto const stateInfo = registry.lookupChannel(stateHandle);
    CHECK(stateInfo.has_value());
    if (stateInfo) {
        CHECK(stateInfo->name == "mod:state");
        CHECK(stateInfo->kind == PLAYBACK_CHANNEL_STATE);
        CHECK(stateInfo->version == 3u);
    }

    // Replay lifecycle + STATE & EVENT delivery.
    registry.beginReplaySession();
    CHECK(stateSink.resetCount == 1);
    CHECK(eventSink.resetCount == 1);

    std::vector<uint8_t> const p1{1, 2, 3};
    std::vector<uint8_t> const p2{9, 8};
    std::vector<uint8_t> const p3{42};
    registry.deliverModRecord("mod:state", PLAYBACK_CHANNEL_STATE, 3u, 10, 100, PLAYBACK_RECORD_BASELINE, p1);
    registry.deliverModRecord("mod:event", PLAYBACK_CHANNEL_EVENT, 1u, 11, 200, PLAYBACK_RECORD_NONE, p2);

    CHECK(stateSink.records.size() == 1);
    if (stateSink.records.size() == 1) {
        CHECK(stateSink.records[0].flags == PLAYBACK_RECORD_BASELINE);
        CHECK(stateSink.records[0].tick == 10);
        CHECK(stateSink.records[0].actorRuntimeId == 100);
        CHECK(stateSink.records[0].channelVersion == 3u);
        CHECK(stateSink.records[0].bytes == p1);
    }
    CHECK(eventSink.records.size() == 1);
    if (eventSink.records.size() == 1) {
        CHECK(eventSink.records[0].flags == PLAYBACK_RECORD_NONE);
        CHECK(eventSink.records[0].tick == 11);
        CHECK(eventSink.records[0].actorRuntimeId == 200);
        CHECK(eventSink.records[0].bytes == p2);
    }

    // Deliver STATE and EVENT records for channels NOT YET registered.
    registry.deliverModRecord("mod:late", PLAYBACK_CHANNEL_STATE, 5u, 20, 300, PLAYBACK_RECORD_NONE, p1);
    registry.deliverModRecord("mod:late", PLAYBACK_CHANNEL_STATE, 5u, 21, 150, PLAYBACK_RECORD_NONE, p3);
    // Overwrite actor 300 with newer tick and empty payload.
    registry.deliverModRecord("mod:late", PLAYBACK_CHANNEL_STATE, 6u, 25, 300, PLAYBACK_RECORD_NONE, {});
    // EVENT channel should never be cached for late join.
    registry.deliverModRecord("mod:late_event", PLAYBACK_CHANNEL_EVENT, 2u, 22, 150, PLAYBACK_RECORD_NONE, p2);

    // Late-join registration of STATE channel immediately receives latest state per actor with BASELINE|CATCH_UP.
    ChannelSink         lateStateSink;
    lateStateSink.registry = &registry;
    PlaybackChannelDesc lateStateDesc{};
    lateStateDesc.structSize = sizeof(PlaybackChannelDesc);
    lateStateDesc.kind       = PLAYBACK_CHANNEL_STATE;
    lateStateDesc.version    = 6u;
    lateStateDesc.name       = "mod:late";
    lateStateDesc.userData   = &lateStateSink;
    lateStateDesc.onRecord   = &ChannelSink::onRecord;
    lateStateDesc.onReset    = &ChannelSink::onReset;

    CHECK(!registry.isDeliveringLateJoinCatchUp());
    uint32_t const lateStateHandle = registry.registerChannel(lateStateDesc);
    CHECK(!registry.isDeliveringLateJoinCatchUp());
    CHECK(lateStateHandle != 0u);
    CHECK(lateStateSink.catchingUpDuringCallback.size() == 2);
    for (bool const catchingUp : lateStateSink.catchingUpDuringCallback) {
        CHECK(catchingUp);
    }
    CHECK(lateStateSink.records.size() == 2);
    if (lateStateSink.records.size() == 2) {
        CHECK(lateStateSink.records[0].actorRuntimeId == 150);
        CHECK(lateStateSink.records[0].tick == 21);
        CHECK(lateStateSink.records[0].channelVersion == 5u);
        CHECK(lateStateSink.records[0].flags == (PLAYBACK_RECORD_BASELINE | PLAYBACK_RECORD_CATCH_UP));
        CHECK(lateStateSink.records[0].bytes == p3);

        CHECK(lateStateSink.records[1].actorRuntimeId == 300);
        CHECK(lateStateSink.records[1].tick == 25);
        CHECK(lateStateSink.records[1].channelVersion == 6u);
        CHECK(lateStateSink.records[1].flags == (PLAYBACK_RECORD_BASELINE | PLAYBACK_RECORD_CATCH_UP));
        CHECK(lateStateSink.records[1].bytes.empty());
        CHECK(lateStateSink.records[1].dataWasNull);
    }

    // Late-join registration of EVENT channel receives nothing.
    ChannelSink         lateEventSink;
    PlaybackChannelDesc lateEventDesc{};
    lateEventDesc.structSize = sizeof(PlaybackChannelDesc);
    lateEventDesc.kind       = PLAYBACK_CHANNEL_EVENT;
    lateEventDesc.version    = 2u;
    lateEventDesc.name       = "mod:late_event";
    lateEventDesc.userData   = &lateEventSink;
    lateEventDesc.onRecord   = &ChannelSink::onRecord;
    lateEventDesc.onReset    = &ChannelSink::onReset;
    uint32_t const lateEventHandle = registry.registerChannel(lateEventDesc);
    CHECK(lateEventHandle != 0u);
    CHECK(lateEventSink.records.empty());

    // resetReplayChannels clears active states and fires onReset on all channels.
    registry.resetReplayChannels();
    CHECK(stateSink.resetCount == 2);
    CHECK(eventSink.resetCount == 2);
    CHECK(lateStateSink.resetCount == 1);
    CHECK(lateEventSink.resetCount == 1);

    // Unregistering and re-registering after resetReplayChannels should receive no catch-up records.
    registry.unregisterChannel(lateStateHandle);
    CHECK(!registry.lookupChannel(lateStateHandle).has_value());
    lateStateSink.records.clear();
    uint32_t const reRegisteredHandle = registry.registerChannel(lateStateDesc);
    CHECK(reRegisteredHandle != 0u);
    CHECK(lateStateSink.records.empty());

    // Unregistering stops delivery.
    registry.unregisterChannel(stateHandle);
    CHECK(!registry.lookupChannel(stateHandle).has_value());
    size_t const prevCount = stateSink.records.size();
    registry.deliverModRecord("mod:state", PLAYBACK_CHANNEL_STATE, 3u, 30, 100, PLAYBACK_RECORD_NONE, p2);
    CHECK(stateSink.records.size() == prevCount);

    // endReplaySession notifies remaining channels and clears session state.
    registry.endReplaySession();
    CHECK(eventSink.resetCount == 3);
    CHECK(lateStateSink.resetCount == 2);
    CHECK(lateEventSink.resetCount == 2);
    CHECK(stateSink.resetCount == 2);

    registry.unregisterChannel(eventHandle);
    registry.unregisterChannel(reRegisteredHandle);
    registry.unregisterChannel(lateEventHandle);
}

void testMemorySoundAttenuation() {
    using playback::audio::computeMemorySoundVolume;

    // 1P recorder follow and native 3D sounds stay unattenuated regardless of distance.
    CHECK(approxEqual(computeMemorySoundVolume(0.8f, true, false, 0.0f, 16.0f, 100.0f), 0.8f));
    CHECK(approxEqual(computeMemorySoundVolume(0.8f, false, true, 0.0f, 16.0f, 100.0f), 0.8f));

    // Freecam attenuation with maxDistance = 16 -> nearDist = 2m, farDist = 32m.
    CHECK(approxEqual(computeMemorySoundVolume(1.0f, false, false, 0.0f, 16.0f, 0.0f), 1.0f));
    CHECK(approxEqual(computeMemorySoundVolume(1.0f, false, false, 0.0f, 16.0f, 2.0f), 1.0f));
    CHECK(approxEqual(computeMemorySoundVolume(1.0f, false, false, 0.0f, 16.0f, 17.0f), 0.25f));
    CHECK(approxEqual(computeMemorySoundVolume(1.0f, false, false, 0.0f, 16.0f, 32.0f), 0.0f));
    CHECK(approxEqual(computeMemorySoundVolume(1.0f, false, false, 0.0f, 16.0f, 100.0f), 0.0f));

    // Larger maxDistance = 30 -> farDist = 60m.
    float const expected31 = 1.0f * (1.0f - (31.0f - 2.0f) / 58.0f) * (1.0f - (31.0f - 2.0f) / 58.0f);
    CHECK(approxEqual(computeMemorySoundVolume(1.0f, false, false, 0.0f, 30.0f, 31.0f), expected31));
    CHECK(approxEqual(expected31, 0.25f));
    CHECK(approxEqual(computeMemorySoundVolume(1.0f, false, false, 0.0f, 30.0f, 60.0f), 0.0f));

    // NaN / negative guards.
    float const nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(approxEqual(computeMemorySoundVolume(0.0f, false, false, 0.0f, 16.0f, 5.0f), 0.0f));
    CHECK(approxEqual(computeMemorySoundVolume(-0.5f, false, false, 0.0f, 16.0f, 5.0f), 0.0f));
    CHECK(approxEqual(computeMemorySoundVolume(nan, false, false, 0.0f, 16.0f, 5.0f), 0.0f));
    CHECK(approxEqual(computeMemorySoundVolume(0.75f, false, false, 0.0f, 16.0f, -1.0f), 0.75f));
    CHECK(approxEqual(computeMemorySoundVolume(0.75f, false, false, 0.0f, 16.0f, nan), 0.75f));
    CHECK(approxEqual(computeMemorySoundVolume(0.75f, false, false, nan, nan, 17.0f), 0.75f * 0.25f));
}

void testCustomPacketFilter() {
    using namespace playback::packet;

    constexpr uint64_t registerId = hashCustomPacketId("levilamina:register", 0);
    CHECK(registerId == 0xbf7bd08f9f419cdaULL);

    CHECK(parseCustomPacketRuntimeId("levilamina:register") == registerId);
    CHECK(parseCustomPacketRuntimeId("  levilamina:register \t\n") == registerId);
    CHECK(parseCustomPacketRuntimeId("levilamina:register@0") == registerId);
    CHECK(parseCustomPacketRuntimeId("0xbf7bd08f9f419cda") == registerId);
    CHECK(parseCustomPacketRuntimeId("0XBF7BD08F9F419CDA") == registerId);

    CHECK(parseCustomPacketRuntimeId("mymod:custom@3") == hashCustomPacketId("mymod:custom", 3));
    CHECK(parseCustomPacketRuntimeId("mymod:custom@3") != hashCustomPacketId("mymod:custom", 0));

    CHECK(!parseCustomPacketRuntimeId("").has_value());
    CHECK(!parseCustomPacketRuntimeId("   \r\n").has_value());
    CHECK(!parseCustomPacketRuntimeId("0x").has_value());
    CHECK(!parseCustomPacketRuntimeId("0xnot_hex").has_value());
    CHECK(!parseCustomPacketRuntimeId("@1").has_value());

    CHECK(!extractRuntimePacketId("").has_value());
    CHECK(!extractRuntimePacketId("1234567").has_value());

    std::string    payload(12, '\0');
    uint64_t const sampleId = 0x1122334455667788ULL;
    std::memcpy(payload.data(), &sampleId, sizeof(sampleId));
    CHECK(extractRuntimePacketId(payload) == sampleId);
}

void testCompatCameraResolution() {
    using namespace playback::integration;

    // Export FirstPerson render shot (recorder "") even when interactiveFollow == false.
    {
        CompatCameraResolveInput input;
        input.exporting         = true;
        input.exportRenderShot  = CompatTrackCameraShot{CompatTrackCameraMode::FirstPerson, std::string{""}};
        input.interactiveFollow = false;

        auto const res = resolveCompatCamera(input);
        CHECK(res.firstPersonFollow);
        CHECK(!res.thirdPersonFollow);
        CHECK(res.followedSubject.has_value());
        CHECK(*res.followedSubject == "");
    }

    // Export FirstPerson render shot (specific player UUID) ignores interactiveFollow == false
    // as well as stale interactive/preview flags.
    for (bool const staleFlags : {false, true}) {
        CompatCameraResolveInput input;
        input.exporting = true;
        input.exportRenderShot =
            CompatTrackCameraShot{CompatTrackCameraMode::FirstPerson, std::string{"player-2"}};
        input.exportTimelineShot =
            CompatTrackCameraShot{CompatTrackCameraMode::ThirdPerson, std::string{"stale-timeline"}};
        input.interactiveFollow               = staleFlags;
        input.interactiveThirdPerson          = staleFlags;
        input.interactiveSubject              = staleFlags ? "stale-interactive" : "";
        input.previewPersonShot               = staleFlags;
        input.previewPersonThirdPerson        = staleFlags;
        input.previewPersonSubject            = staleFlags ? "stale-preview" : "";
        input.previewCustomThirdPerson        = staleFlags;
        input.previewCustomThirdPersonSubject = staleFlags ? "stale-custom" : "";

        auto const res = resolveCompatCamera(input);
        CHECK(res.firstPersonFollow);
        CHECK(!res.thirdPersonFollow);
        CHECK(res.followedSubject == std::optional<std::string>{"player-2"});
    }

    // Export FirstPerson render shot (recorder "") also ignores stale interactive/preview flags.
    {
        CompatCameraResolveInput input;
        input.exporting                       = true;
        input.exportRenderShot                = CompatTrackCameraShot{CompatTrackCameraMode::FirstPerson, std::string{""}};
        input.interactiveFollow               = true;
        input.interactiveThirdPerson          = true;
        input.interactiveSubject              = "stale-interactive";
        input.previewPersonShot               = true;
        input.previewPersonThirdPerson        = true;
        input.previewPersonSubject            = "stale-preview";
        input.previewCustomThirdPerson        = true;
        input.previewCustomThirdPersonSubject = "stale-custom";

        auto const res = resolveCompatCamera(input);
        CHECK(res.firstPersonFollow);
        CHECK(!res.thirdPersonFollow);
        CHECK(res.followedSubject == std::optional<std::string>{""});
    }

    // Export ThirdPerson render shot (entity subject).
    {
        CompatCameraResolveInput input;
        input.exporting          = true;
        input.exportRenderShot   = CompatTrackCameraShot{CompatTrackCameraMode::ThirdPerson, std::string{"entity:99"}};
        input.interactiveFollow  = true;
        input.interactiveSubject = "stale-interactive";

        auto const res = resolveCompatCamera(input);
        CHECK(!res.firstPersonFollow);
        CHECK(res.thirdPersonFollow);
        CHECK(res.followedSubject == std::optional<std::string>{"entity:99"});
    }

    // Export Interpolated / observer fallback render shot ignores stale interactive/preview flags.
    {
        CompatCameraResolveInput input;
        input.exporting                       = true;
        input.exportRenderShot                = CompatTrackCameraShot{CompatTrackCameraMode::Interpolated, std::nullopt};
        input.exportTimelineShot              = CompatTrackCameraShot{CompatTrackCameraMode::FirstPerson, std::string{""}};
        input.interactiveFollow               = true;
        input.interactiveThirdPerson          = false;
        input.interactiveSubject              = "stale-interactive";
        input.previewPersonShot               = true;
        input.previewPersonThirdPerson        = true;
        input.previewPersonSubject            = "stale-preview";
        input.previewCustomThirdPerson        = true;
        input.previewCustomThirdPersonSubject = "stale-custom";

        auto const res = resolveCompatCamera(input);
        CHECK(!res.firstPersonFollow);
        CHECK(!res.thirdPersonFollow);
        CHECK(!res.followedSubject.has_value());
    }

    // Export between frames (exportRenderShot == nullopt) keeps exportTimelineShot without flickering to Freecam.
    {
        CompatCameraResolveInput input;
        input.exporting          = true;
        input.exportRenderShot   = std::nullopt;
        input.exportTimelineShot = CompatTrackCameraShot{CompatTrackCameraMode::FirstPerson, std::string{""}};
        input.interactiveFollow  = false;

        auto const res = resolveCompatCamera(input);
        CHECK(res.firstPersonFollow);
        CHECK(!res.thirdPersonFollow);
        CHECK(res.followedSubject == std::optional<std::string>{""});
    }
    {
        CompatCameraResolveInput input;
        input.exporting          = true;
        input.exportRenderShot   = std::nullopt;
        input.exportTimelineShot = CompatTrackCameraShot{CompatTrackCameraMode::ThirdPerson, std::string{"player-4"}};
        input.interactiveFollow  = true;
        input.interactiveSubject = "stale-interactive";

        auto const res = resolveCompatCamera(input);
        CHECK(!res.firstPersonFollow);
        CHECK(res.thirdPersonFollow);
        CHECK(res.followedSubject == std::optional<std::string>{"player-4"});
    }

    // Editor preview shots (not exporting, interactiveFollow == false).
    {
        CompatCameraResolveInput input;
        input.previewPersonShot    = true;
        input.previewPersonSubject = "";

        auto const res = resolveCompatCamera(input);
        CHECK(res.firstPersonFollow);
        CHECK(!res.thirdPersonFollow);
        CHECK(res.followedSubject == std::optional<std::string>{""});
    }
    {
        CompatCameraResolveInput input;
        input.previewPersonShot        = true;
        input.previewPersonThirdPerson = true;
        input.previewPersonSubject     = "player-2";

        auto const res = resolveCompatCamera(input);
        CHECK(!res.firstPersonFollow);
        CHECK(res.thirdPersonFollow);
        CHECK(res.followedSubject == std::optional<std::string>{"player-2"});
    }
    {
        CompatCameraResolveInput input;
        input.previewCustomThirdPerson        = true;
        input.previewCustomThirdPersonSubject = "player-3";

        auto const res = resolveCompatCamera(input);
        CHECK(!res.firstPersonFollow);
        CHECK(res.thirdPersonFollow);
        CHECK(res.followedSubject == std::optional<std::string>{"player-3"});
    }
    {
        CompatCameraResolveInput input;
        auto const res = resolveCompatCamera(input);
        CHECK(!res.firstPersonFollow);
        CHECK(!res.thirdPersonFollow);
        CHECK(!res.followedSubject.has_value());
    }

    // Interactive follow, ThirdPerson follow, Freecam, and interactive precedence over preview shots.
    {
        CompatCameraResolveInput input;
        input.interactiveFollow  = true;
        input.interactiveSubject = "";

        auto const res = resolveCompatCamera(input);
        CHECK(res.firstPersonFollow);
        CHECK(!res.thirdPersonFollow);
        CHECK(res.followedSubject == std::optional<std::string>{""});
    }
    {
        CompatCameraResolveInput input;
        input.interactiveFollow      = true;
        input.interactiveThirdPerson = true;
        input.interactiveSubject     = "entity:7";

        auto const res = resolveCompatCamera(input);
        CHECK(!res.firstPersonFollow);
        CHECK(res.thirdPersonFollow);
        CHECK(res.followedSubject == std::optional<std::string>{"entity:7"});
    }
    {
        CompatCameraResolveInput input;
        input.interactiveFollow               = true;
        input.interactiveThirdPerson          = false;
        input.interactiveSubject              = "player-interactive";
        input.previewPersonShot               = true;
        input.previewPersonThirdPerson        = true;
        input.previewPersonSubject            = "player-preview";
        input.previewCustomThirdPerson        = true;
        input.previewCustomThirdPersonSubject = "player-custom";

        auto const res = resolveCompatCamera(input);
        CHECK(res.firstPersonFollow);
        CHECK(!res.thirdPersonFollow);
        CHECK(res.followedSubject == std::optional<std::string>{"player-interactive"});
    }
}

void testCameraTimelineEvaluationModeAndSubject() {
    using playback::keyframe::CameraRenderState;
    using playback::keyframe::CameraTimelineEvaluator;
    using playback::keyframe::EntityPoseSampler;
    using playback::keyframe::SubjectViewSampler;
    using playback::state::editing::model::CameraEntity;
    using playback::state::editing::model::CameraKeyframe;
    using playback::state::editing::model::CameraKeyframeMode;
    using playback::state::editing::model::Clip;
    using playback::state::editing::model::EditorStateExt;
    using playback::visuals::ReplaySampleTime;

    auto makeProject = [](int tick, CameraKeyframe key) {
        EditorStateExt project;
        project.totalTicks = 200;
        CameraEntity cam;
        cam.id   = "cam_1";
        cam.name = "Camera 1";
        Clip clip;
        clip.id        = "clip_1";
        clip.inTick    = 0;
        clip.outTick   = 200;
        clip.trackTick = 0;
        cam.clips.push_back(std::move(clip));
        cam.keysByTick.emplace(tick, std::move(key));
        project.cameras.push_back(std::move(cam));
        return project;
    };

    std::string lastSubjectArg;
    bool        lastThirdPersonArg = false;
    int         subjectCalls       = 0;
    SubjectViewSampler subjectSampler =
        [&](ReplaySampleTime const&, std::string const& subject, bool thirdPerson) -> std::optional<CameraRenderState> {
        ++subjectCalls;
        lastSubjectArg     = subject;
        lastThirdPersonArg = thirdPerson;
        return CameraRenderState{1.0f, 65.0f, 2.0f, 15.0f, 5.0f, 0.0f, 70.0f};
    };

    std::string lastEntityPoseSubject;
    int         entityPoseCalls = 0;
    EntityPoseSampler entityPoseSampler =
        [&](ReplaySampleTime const&, std::string const& subject) -> std::optional<CameraRenderState> {
        ++entityPoseCalls;
        lastEntityPoseSubject = subject;
        return CameraRenderState{10.0f, 70.0f, 20.0f, 0.0f, 0.0f, 0.0f, 70.0f};
    };

    ReplaySampleTime const t10{10, 1};

    // 1. FirstPerson keyframe with recorder subject ("").
    {
        CameraKeyframe key;
        key.mode    = CameraKeyframeMode::FirstPerson;
        key.subject = "";
        CameraTimelineEvaluator evaluator(makeProject(0, key), std::nullopt, false, {}, subjectSampler, entityPoseSampler);
        auto const eval = evaluator.sample(t10);
        CHECK(eval.has_value());
        if (eval) {
            CHECK(eval->mode == CameraKeyframeMode::FirstPerson);
            CHECK(eval->subject.has_value());
            CHECK(*eval->subject == "");
        }
        CHECK(subjectCalls == 1);
        CHECK(lastSubjectArg == "");
        CHECK(!lastThirdPersonArg);
    }

    // 2. FirstPerson keyframe with player UUID ("uuid-b").
    {
        CameraKeyframe key;
        key.mode    = CameraKeyframeMode::FirstPerson;
        key.subject = "uuid-b";
        CameraTimelineEvaluator evaluator(makeProject(0, key), std::nullopt, false, {}, subjectSampler, entityPoseSampler);
        auto const eval = evaluator.sample(t10);
        CHECK(eval.has_value());
        if (eval) {
            CHECK(eval->mode == CameraKeyframeMode::FirstPerson);
            CHECK(eval->subject == std::optional<std::string>{"uuid-b"});
        }
        CHECK(subjectCalls == 2);
        CHECK(lastSubjectArg == "uuid-b");
        CHECK(!lastThirdPersonArg);
    }

    // 3. Standard ThirdPerson keyframe (thirdPersonCustom = false, subject = "uuid-c").
    {
        CameraKeyframe key;
        key.mode              = CameraKeyframeMode::ThirdPerson;
        key.thirdPersonCustom = false;
        key.subject           = "uuid-c";
        CameraTimelineEvaluator evaluator(makeProject(0, key), std::nullopt, false, {}, subjectSampler, entityPoseSampler);
        auto const eval = evaluator.sample(t10);
        CHECK(eval.has_value());
        if (eval) {
            CHECK(eval->mode == CameraKeyframeMode::ThirdPerson);
            CHECK(eval->subject == std::optional<std::string>{"uuid-c"});
        }
        CHECK(subjectCalls == 3);
        CHECK(lastSubjectArg == "uuid-c");
        CHECK(lastThirdPersonArg);
    }

    // 4. Custom ThirdPerson keyframe (thirdPersonCustom = true, subject = "entity:42").
    {
        CameraKeyframe key;
        key.mode                = CameraKeyframeMode::ThirdPerson;
        key.thirdPersonCustom   = true;
        key.thirdPersonDistance = 5.0f;
        key.subject             = "entity:42";
        CameraTimelineEvaluator evaluator(makeProject(0, key), std::nullopt, false, {}, subjectSampler, entityPoseSampler);
        auto const eval = evaluator.sample(t10);
        CHECK(eval.has_value());
        if (eval) {
            CHECK(eval->mode == CameraKeyframeMode::ThirdPerson);
            CHECK(eval->subject == std::optional<std::string>{"entity:42"});
        }
        CHECK(entityPoseCalls == 1);
        CHECK(lastEntityPoseSubject == "entity:42");
    }

    // 5. Interpolated keyframe returns Interpolated mode and nullopt subject.
    {
        CameraKeyframe key;
        key.mode     = CameraKeyframeMode::Interpolated;
        key.position = {12.0f, 80.0f, -4.0f};
        key.subject  = "ignored-stale-subject";
        CameraTimelineEvaluator evaluator(makeProject(0, key), std::nullopt, false, {}, subjectSampler, entityPoseSampler);
        auto const eval = evaluator.sample(t10);
        CHECK(eval.has_value());
        if (eval) {
            CHECK(eval->mode == CameraKeyframeMode::Interpolated);
            CHECK(!eval->subject.has_value());
        }
    }

    // 6. Single multi-keyframe timeline transitioning through all five modes/subjects.
    {
        EditorStateExt project;
        project.totalTicks = 200;
        CameraEntity cam;
        cam.id   = "cam_1";
        cam.name = "Camera 1";
        Clip clip;
        clip.id        = "clip_1";
        clip.inTick    = 0;
        clip.outTick   = 200;
        clip.trackTick = 0;
        cam.clips.push_back(std::move(clip));

        CameraKeyframe k0;
        k0.mode    = CameraKeyframeMode::FirstPerson;
        k0.subject = "";
        cam.keysByTick.emplace(0, k0);

        CameraKeyframe k20;
        k20.mode    = CameraKeyframeMode::FirstPerson;
        k20.subject = "uuid-b";
        cam.keysByTick.emplace(20, k20);

        CameraKeyframe k40;
        k40.mode              = CameraKeyframeMode::ThirdPerson;
        k40.thirdPersonCustom = false;
        k40.subject           = "uuid-c";
        cam.keysByTick.emplace(40, k40);

        CameraKeyframe k60;
        k60.mode              = CameraKeyframeMode::ThirdPerson;
        k60.thirdPersonCustom = true;
        k60.subject           = "entity:42";
        cam.keysByTick.emplace(60, k60);

        CameraKeyframe k80;
        k80.mode     = CameraKeyframeMode::Interpolated;
        k80.position = {3.0f, 90.0f, 4.0f};
        cam.keysByTick.emplace(80, k80);

        project.cameras.push_back(std::move(cam));
        CameraTimelineEvaluator evaluator(std::move(project), std::nullopt, false, {}, subjectSampler, entityPoseSampler);

        auto const e10 = evaluator.sample(ReplaySampleTime{10, 1});
        CHECK(e10.has_value());
        CHECK(e10 && e10->mode == CameraKeyframeMode::FirstPerson && e10->subject == std::optional<std::string>{""});

        auto const e30 = evaluator.sample(ReplaySampleTime{30, 1});
        CHECK(e30.has_value());
        CHECK(e30 && e30->mode == CameraKeyframeMode::FirstPerson && e30->subject == std::optional<std::string>{"uuid-b"});

        auto const e50 = evaluator.sample(ReplaySampleTime{50, 1});
        CHECK(e50.has_value());
        CHECK(e50 && e50->mode == CameraKeyframeMode::ThirdPerson && e50->subject == std::optional<std::string>{"uuid-c"});

        auto const e70 = evaluator.sample(ReplaySampleTime{70, 1});
        CHECK(e70.has_value());
        CHECK(e70 && e70->mode == CameraKeyframeMode::ThirdPerson && e70->subject == std::optional<std::string>{"entity:42"});

        auto const e90 = evaluator.sample(ReplaySampleTime{90, 1});
        CHECK(e90.has_value());
        CHECK(e90 && e90->mode == CameraKeyframeMode::Interpolated && !e90->subject.has_value());
    }
}

} // namespace

void runCompatP2Tests() {
    gFailureCount = 0;
    testCompatApiLayoutAndVersion();
    testModDataCodecRoundTrip();
    testModDataRegistryAndLateJoin();
    testMemorySoundAttenuation();
    testCustomPacketFilter();
    testCompatCameraResolution();
    testCameraTimelineEvaluationModeAndSubject();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " CompatP2 test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}

#ifdef COMPAT_P2_TEST_MAIN
int main() {
    runCompatP2Tests();
    std::cout << "All CompatP2 unit tests passed.\n";
    return EXIT_SUCCESS;
}
#endif
