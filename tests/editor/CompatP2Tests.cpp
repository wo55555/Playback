#include "playback/CompatApi.h"
#include "playback/audio/MemorySoundAttenuation.h"
#include "playback/packet/CustomPacketFilter.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <type_traits>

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
    static_assert(PLAYBACK_COMPAT_API_VERSION == 1u);
    static_assert(std::is_standard_layout_v<PlaybackCompatState>);
    static_assert(std::is_trivially_copyable_v<PlaybackCompatState>);
    static_assert(sizeof(PlaybackCompatState) == 80);
    static_assert(offsetof(PlaybackCompatState, structSize) == 0);
    static_assert(offsetof(PlaybackCompatState, apiVersion) == 4);
    static_assert(offsetof(PlaybackCompatState, isRecording) == 8);
    static_assert(offsetof(PlaybackCompatState, isHideHudActive) == 18);
    static_assert(offsetof(PlaybackCompatState, hasReplayPartial) == 19);
    static_assert(offsetof(PlaybackCompatState, currentTick) == 24);
    static_assert(offsetof(PlaybackCompatState, totalTicks) == 28);
    static_assert(offsetof(PlaybackCompatState, replaySpeed) == 32);
    static_assert(offsetof(PlaybackCompatState, replayPartial) == 36);
    static_assert(offsetof(PlaybackCompatState, replayTimeSeconds) == 40);
    static_assert(offsetof(PlaybackCompatState, followedActorRuntimeId) == 48);
    static_assert(offsetof(PlaybackCompatState, recordedPlayerRuntimeId) == 56);
    static_assert(offsetof(PlaybackCompatState, seekGeneration) == 64);
    static_assert(offsetof(PlaybackCompatState, replayClockTick) == 72);

    CHECK(PLAYBACK_COMPAT_API_VERSION == 1u);
#if defined(_WIN32)
    PlaybackCompatState state{};
    CHECK(!playback::compat::queryState(state));
    CHECK(state.structSize == sizeof(PlaybackCompatState));
    CHECK(state.apiVersion == 0u);
    CHECK(state.hasReplayPartial == 0u);
    CHECK(state.replayPartial == 0.0f);
    CHECK(state.seekGeneration == 0u);
    CHECK(state.replayClockTick == 0);
#endif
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

} // namespace

void runCompatP2Tests() {
    gFailureCount = 0;
    testCompatApiLayoutAndVersion();
    testMemorySoundAttenuation();
    testCustomPacketFilter();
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
