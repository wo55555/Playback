#include "playback/platform/android/runtime/AndroidNativePacketRemap.h"

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/LocalPlayerRemap.h"
#include "playback/platform/android/runtime/AndroidPacketAnchors.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PacketModels.h"
#include "testing/fake_packet_codec.h"
#include "testing/test_framework.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string_view>
#include <vector>

namespace playback::platform::android {
namespace {

namespace PacketIds = core::protocol::PacketIds;
using UuidBytes     = std::array<uint8_t, 16>;

constexpr int64_t  kSourceUniqueId  = 4201;
constexpr uint64_t kSourceRuntimeId = 7701;
constexpr int64_t  kTargetUniqueId  = -90001;
constexpr uint64_t kTargetRuntimeId = 90001;
constexpr int64_t  kOtherUniqueId   = 8802;
constexpr uint64_t kOtherRuntimeId  = 9902;

constexpr std::array<uint8_t, 16>
    kSourceUuid{0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x46, 0x17, 0x88, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f};
constexpr std::array<uint8_t, 16>
    kTargetUuid{0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x40, 0x01, 0x80, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
constexpr std::array<uint8_t, 16>
    kOtherUuid{0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x46, 0x27, 0x88, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f};

constexpr ports::LocalPlayerRemapSpec
    kDefaultSpec{kSourceUniqueId, kSourceRuntimeId, kSourceUuid, kTargetUniqueId, kTargetRuntimeId, kTargetUuid};

struct FreeTracker {
    std::vector<void*> freedPointers;
    std::vector<void*> allocatedPointers;

    static FreeTracker& instance() noexcept {
        static FreeTracker tracker;
        return tracker;
    }

    static void freeFn(void* ptr) noexcept {
        if (ptr != nullptr) {
            instance().freedPointers.push_back(ptr);
            std::free(ptr);
        }
    }

    char* allocHeap(std::string_view text) {
        size_t const cap = (text.size() + 16) & ~size_t{15};
        char* const  ptr = static_cast<char*>(std::malloc(cap));
        std::memcpy(ptr, text.data(), text.size());
        ptr[text.size()] = '\0';
        allocatedPointers.push_back(ptr);
        return ptr;
    }

    void reset() {
        for (void* ptr : allocatedPointers) {
            if (std::find(freedPointers.begin(), freedPointers.end(), ptr) == freedPointers.end()) {
                std::free(ptr);
            }
        }
        freedPointers.clear();
        allocatedPointers.clear();
    }
};

struct ScopedFreeTracker {
    FreeTracker& tracker{FreeTracker::instance()};

    ScopedFreeTracker() { tracker.reset(); }
    ~ScopedFreeTracker() { tracker.reset(); }

    ScopedFreeTracker(ScopedFreeTracker const&)            = delete;
    ScopedFreeTracker& operator=(ScopedFreeTracker const&) = delete;
};

template <typename T>
void writeAt(uint8_t* base, int32_t off, T const& value) {
    std::memcpy(base + off, &value, sizeof(T));
}

template <typename T>
T readAt(uint8_t const* base, int32_t off) {
    T value{};
    std::memcpy(&value, base + off, sizeof(T));
    return value;
}

void setVectorBounds(uint8_t* base, int32_t vecOff, uint8_t* entriesBegin, size_t count, int32_t stride) {
    uintptr_t const                begin = count == 0 ? 0 : reinterpret_cast<uintptr_t>(entriesBegin);
    uintptr_t const                end   = begin + count * static_cast<size_t>(stride);
    std::array<uintptr_t, 3> const vec{begin, end, end};
    writeAt(base, vecOff, vec);
}

void writeMcSsoString(uint8_t* base, int32_t off, std::string_view text) {
    std::memset(base + off, 0, 24);
    base[off] = static_cast<uint8_t>(text.size() << 1);
    if (!text.empty()) {
        std::memcpy(base + off + 1, text.data(), text.size());
    }
}

char* writeMcHeapString(uint8_t* base, int32_t off, std::string_view text, FreeTracker& tracker) {
    size_t const    len     = text.size();
    size_t const    cap     = (len + 16) & ~size_t{15};
    char* const     ptr     = tracker.allocHeap(text);
    uint64_t const  capTag  = static_cast<uint64_t>(cap) | 1ULL;
    uint64_t const  sizeVal = static_cast<uint64_t>(len);
    uintptr_t const ptrVal  = reinterpret_cast<uintptr_t>(ptr);
    writeAt(base, off + 0, capTag);
    writeAt(base, off + 8, sizeVal);
    writeAt(base, off + 16, ptrVal);
    return ptr;
}

bool isMcStringEmpty(uint8_t const* base, int32_t off) {
    uint8_t const tag = base[off];
    return (tag & 1u) == 0u && (tag >> 1) == 0u;
}

std::string_view readMcStringView(uint8_t const* base, int32_t off) {
    uint8_t const tag = base[off];
    if ((tag & 1u) == 0u) {
        return {reinterpret_cast<char const*>(base + off + 1), static_cast<size_t>(tag >> 1)};
    }
    auto const len = readAt<size_t>(base, off + 8);
    auto const ptr = readAt<uintptr_t>(base, off + 16);
    return {reinterpret_cast<char const*>(ptr), len};
}

// Shared extended remap offsets across 1.26.21.1 and 1.26.66.1 in m43_matrix.txt.
void fillSharedExtendedAnchors(AndroidPacketAnchors& a) {
    a.startGameEntityIdOff              = 0x30;
    a.startGameRuntimeIdOff             = 0x38;
    a.updateTradeEntityIdOff            = 0x38;
    a.updateTradeLastPlayerOff          = 0x40;
    a.takeItemActorItemIdOff            = 0x30;
    a.takeItemActorActorIdOff           = 0x38;
    a.actorEventRuntimeIdOff            = 0x30;
    a.mobEffectRuntimeIdOff             = 0x30;
    a.updateAttributesRuntimeIdOff      = 0x30;
    a.mobEquipmentRuntimeIdOff          = 0x30;
    a.setActorDataRuntimeIdOff          = 0x30;
    a.setActorMotionRuntimeIdOff        = 0x30;
    a.animateRuntimeIdOff               = 0x30;
    a.respawnRuntimeIdOff               = 0x40;
    a.spawnParticleEffectActorIdOff     = 0x38;
    a.levelSoundEventActorIdOff         = 0x48;
    a.emoteRuntimeIdOff                 = 0x30;
    a.emoteXuidOff                      = 0x58;
    a.emotePlatformIdOff                = 0x70;
    a.updatePlayerGameTypeTargetOff     = 0x38;
    a.emoteListRuntimeIdOff             = 0x30;
    a.motionPredictionHintsRuntimeIdOff = 0x30;
    a.animateEntityRuntimeIdsVecOff     = 0x30;
    a.updateAbilitiesTargetPlayerOff    = 0x30;
    a.movementEffectRuntimeIdOff        = 0x30;
    a.playerLocationIdOff               = 0x30;
}

// Anchors matching 1.26.21.1 legacy row in m42_matrix_13.txt and m43_matrix.txt.
AndroidPacketAnchors makeLegacyAnchors() {
    AndroidPacketAnchors a;
    // AddPlayer (12)
    a.addPlayerLinksVecOff         = 0x30;
    a.addPlayerUuidOff             = 0x48;
    a.addPlayerNameOff             = 0x58;
    a.addPlayerRuntimeIdOff        = 0x70;
    a.addPlayerTargetUniqueIdOff   = 0x78;
    a.addPlayerPlatformOnlineIdOff = 0x80;
    a.addPlayerPosOff              = 0x98;
    a.addPlayerRotOff              = 0xa4;
    a.addPlayerHeadYawOff          = 0xac;
    a.addPlayerGameTypeOff         = 0xb0;
    a.addPlayerDeviceIdOff         = 0x690;

    // AddActor (13)
    a.addActorLinksVecOff  = 0x30;
    a.addActorEntityIdOff  = 0x48;
    a.addActorRuntimeIdOff = 0x50;
    a.addActorTypeStrOff   = 0x58;
    a.addActorPosOff       = 0x70;
    a.addActorRotOff       = 0x7c;
    a.addActorHeadYawOff   = 0x84;
    a.addActorBodyYawOff   = 0x88;

    // RemoveActor (14), PlayerAction (36)
    a.removeActorEntityIdOff   = 0x30;
    a.playerActionRuntimeIdOff = 0x30;
    a.playerActionActionOff    = 0x48;

    // ActorLink + SetActorLink (41)
    a.actorLinkStride = 0x20;
    a.actorLinkAOff   = 0x08;
    a.actorLinkBOff   = 0x10;
    a.setActorLinkOff = 0x30;

    // PlayerList (63) legacy
    a.playerListIsVariantLayout        = false;
    a.playerListEntriesVecOff          = 0x30;
    a.playerListActionOff              = 0x48;
    a.playerListEntryStride            = 0x68;
    a.playerListAddUuidOff             = 0x00;
    a.playerListRemoveUuidOff          = 0x00;
    a.playerListAddUniqueIdOff         = 0x10;
    a.playerListAddNameOff             = 0x18;
    a.playerListAddXuidOff             = 0x30;
    a.playerListAddPlatformOnlineIdOff = 0x48;
    a.playerListAddSkinRefOff          = 0x60;

    // PlayerSkin (93)
    a.playerSkinUuidOff            = 0x30;
    a.playerSkinRefOff             = 0x40;
    a.serializedSkinTrustedOff     = 0x1b8;
    a.serializedSkinPrimaryUserOff = 0x1bc;

    // SetScore (108) legacy
    a.setScoreIsVariantLayout = false;
    a.setScoreTypeOff         = 0x2c;
    a.setScoreEntriesVecOff   = 0x30;
    a.setScoreEntryStride     = 0x58;
    a.setScoreIdentityTypeOff = 0x2c;
    a.setScorePlayerIdOff     = 0x30;
    a.setScoreEntityIdOff     = 0x38;

    // SetScoreboardIdentity (112) legacy
    a.setScoreboardIdentityTypeOff             = 0x2c;
    a.setScoreboardIdentityEntriesVecOff       = 0x30;
    a.setScoreboardIdentityEntryStride         = 0x18;
    a.setScoreboardIdentityPlayerIdOff         = 0x10;
    a.setScoreboardIdentityHasOptionalPlayerId = false;

    // Extended remap (M4.3) 1.26.21.1 legacy
    fillSharedExtendedAnchors(a);
    a.mobArmorEquipmentRuntimeIdOff    = 0x1c0;
    a.bossEventBossIdOff               = 0x38;
    a.playerUpdateEntityOverridesIdOff = 0x38;
    return a;
}

// Anchors matching 1.26.66.1 Cereal/variant row in m42_matrix_13.txt and m43_matrix.txt.
AndroidPacketAnchors makeVariantAnchors() {
    AndroidPacketAnchors a;
    // AddPlayer (12)
    a.addPlayerUuidOff             = 0x30;
    a.addPlayerNameOff             = 0x40;
    a.addPlayerRuntimeIdOff        = 0x58;
    a.addPlayerPlatformOnlineIdOff = 0x60;
    a.addPlayerTargetUniqueIdOff   = 0x78;
    a.addPlayerPosOff              = 0x80;
    a.addPlayerRotOff              = 0x8c;
    a.addPlayerHeadYawOff          = 0x94;
    a.addPlayerGameTypeOff         = 0x98;
    a.addPlayerLinksVecOff         = 0x168;
    a.addPlayerDeviceIdOff         = 0x1a8;

    // AddActor (13)
    a.addActorEntityIdOff  = 0x30;
    a.addActorRuntimeIdOff = 0x38;
    a.addActorTypeStrOff   = 0x40;
    a.addActorPosOff       = 0x58;
    a.addActorRotOff       = 0x64;
    a.addActorHeadYawOff   = 0x6c;
    a.addActorBodyYawOff   = 0x70;
    a.addActorLinksVecOff  = 0xe0;

    // RemoveActor (14), PlayerAction (36)
    a.removeActorEntityIdOff   = 0x30;
    a.playerActionRuntimeIdOff = 0x30;
    a.playerActionActionOff    = 0x48;

    // ActorLink + SetActorLink (41)
    a.actorLinkStride = 0x20;
    a.actorLinkAOff   = 0x08;
    a.actorLinkBOff   = 0x10;
    a.setActorLinkOff = 0x30;

    // PlayerList (63) variant
    a.playerListIsVariantLayout        = true;
    a.playerListEntriesVecOff          = 0x30;
    a.playerListEntryStride            = 0x88;
    a.playerListAddUuidOff             = 0x00;
    a.playerListRemoveUuidOff          = 0x00;
    a.playerListAddUniqueIdOff         = 0x10;
    a.playerListAddNameOff             = 0x18;
    a.playerListAddXuidOff             = 0x38;
    a.playerListAddPlatformOnlineIdOff = 0x68;
    a.playerListAddSkinRefOff          = 0x58;
    a.playerListVariantTagOff          = 0x80;
    a.playerListVariantRemoveTag       = 0;
    a.playerListVariantAddTag          = 1;

    // PlayerSkin (93)
    a.playerSkinUuidOff            = 0x30;
    a.playerSkinRefOff             = 0x40;
    a.serializedSkinTrustedOff     = 0x1a0;
    a.serializedSkinPrimaryUserOff = 0x1a4;

    // SetScore (108) variant
    a.setScoreIsVariantLayout  = true;
    a.setScoreEntriesVecOff    = 0x30;
    a.setScoreEntryStride      = 0x50;
    a.setScorePlayerIdOff      = 0x30;
    a.setScoreEntityIdOff      = 0x30;
    a.setScoreVariantTagOff    = 0x48;
    a.setScoreVariantPlayerTag = 1;
    a.setScoreVariantEntityTag = 2;

    // SetScoreboardIdentity (112) Cereal optional
    a.setScoreboardIdentityTypeOff             = 0x30;
    a.setScoreboardIdentityEntriesVecOff       = 0x38;
    a.setScoreboardIdentityEntryStride         = 0x20;
    a.setScoreboardIdentityPlayerIdOff         = 0x10;
    a.setScoreboardIdentityHasOptionalPlayerId = true;
    a.setScoreboardIdentityPlayerIdHasValOff   = 0x18;

    // Extended remap (M4.3) 1.26.66.1 Cereal
    fillSharedExtendedAnchors(a);
    a.mobArmorEquipmentRuntimeIdOff    = 0x30;
    a.bossEventBossIdOff               = 0x30;
    a.playerUpdateEntityOverridesIdOff = 0x30;
    return a;
}

TEST(AndroidNativePacketRemapTest, ClearMcLibcxxStringHandlesNullAndNegativeOffset) {
    alignas(16) std::array<uint8_t, 64> buf{};
    EXPECT_FALSE(clearMcLibcxxString(nullptr, 0, &FreeTracker::freeFn));
    EXPECT_FALSE(clearMcLibcxxString(buf.data(), -1, &FreeTracker::freeFn));
}

TEST(AndroidNativePacketRemapTest, ClearMcLibcxxStringClearsSsoWithoutFreeFn) {
    ScopedFreeTracker                   scoped;
    alignas(16) std::array<uint8_t, 64> buf{};
    constexpr std::string_view          kMaxSso = "0123456789012345678901"; // 22 bytes
    writeMcSsoString(buf.data(), 16, kMaxSso);
    EXPECT_EQ(readMcStringView(buf.data(), 16), kMaxSso);

    EXPECT_TRUE(clearMcLibcxxString(buf.data(), 16, &FreeTracker::freeFn));
    EXPECT_TRUE(isMcStringEmpty(buf.data(), 16));
    EXPECT_TRUE(scoped.tracker.freedPointers.empty());

    writeMcSsoString(buf.data(), 16, "short_sso");
    EXPECT_TRUE(clearMcLibcxxString(buf.data(), 16, nullptr));
    EXPECT_TRUE(isMcStringEmpty(buf.data(), 16));
}

TEST(AndroidNativePacketRemapTest, ClearMcLibcxxStringFreesHeapStringAndRejectsMissingFreeFn) {
    ScopedFreeTracker                   scoped;
    alignas(16) std::array<uint8_t, 64> buf{};
    constexpr std::string_view          kLongText = "xuid_heap_long_string_0123456789ab"; // 34 bytes
    char* const                         heapPtr   = writeMcHeapString(buf.data(), 16, kLongText, scoped.tracker);
    EXPECT_EQ(readMcStringView(buf.data(), 16), kLongText);

    EXPECT_FALSE(clearMcLibcxxString(buf.data(), 16, nullptr));
    EXPECT_TRUE(scoped.tracker.freedPointers.empty());

    EXPECT_TRUE(clearMcLibcxxString(buf.data(), 16, &FreeTracker::freeFn));
    EXPECT_TRUE(isMcStringEmpty(buf.data(), 16));
    ASSERT_EQ(scoped.tracker.freedPointers.size(), 1u);
    EXPECT_EQ(scoped.tracker.freedPointers[0], static_cast<void*>(heapPtr));
}

TEST(AndroidNativePacketRemapTest, LegacyAndVariantFixturesSatisfyRemapCorePredicates) {
    auto const legacy  = makeLegacyAnchors();
    auto const variant = makeVariantAnchors();
    EXPECT_TRUE(legacy.hasRemapCorePacketLayouts());
    EXPECT_TRUE(legacy.hasPlayerListSkinLayout());
    EXPECT_TRUE(legacy.missingRemapCoreGroups().empty());
    EXPECT_TRUE(legacy.hasRemapExtPacketLayouts());
    EXPECT_TRUE(legacy.hasRemapAllPacketLayouts());
    EXPECT_TRUE(legacy.missingRemapAllGroups().empty());
    EXPECT_TRUE(variant.hasRemapCorePacketLayouts());
    EXPECT_TRUE(variant.hasPlayerListSkinLayout());
    EXPECT_TRUE(variant.missingRemapCoreGroups().empty());
    EXPECT_TRUE(variant.hasRemapExtPacketLayouts());
    EXPECT_TRUE(variant.hasRemapAllPacketLayouts());
    EXPECT_TRUE(variant.missingRemapAllGroups().empty());

    auto missingSkinLegacy                    = legacy;
    missingSkinLegacy.playerListAddSkinRefOff = -1;
    EXPECT_FALSE(missingSkinLegacy.hasPlayerListSkinLayout());
    EXPECT_FALSE(missingSkinLegacy.hasRemapCorePacketLayouts());
}

TEST(AndroidNativePacketRemapTest, PlayerListLegacyAddRemapsTargetOnlyAndScrubsSsoAndHeap) {
    ScopedFreeTracker scoped;
    auto const        a = makeLegacyAnchors();

    alignas(16) std::array<uint8_t, 0x80> pkt{};
    writeAt<uint8_t>(pkt.data(), a.playerListActionOff, 0); // Add

    alignas(16) std::array<uint8_t, 0x68 * 3> entries{};
    uint8_t* const                            e0 = entries.data() + 0 * a.playerListEntryStride;
    uint8_t* const                            e1 = entries.data() + 1 * a.playerListEntryStride;
    uint8_t* const                            e2 = entries.data() + 2 * a.playerListEntryStride;

    // Entry 0: third-party player must stay untouched.
    writeAt(e0, a.playerListAddUuidOff, kOtherUuid);
    writeAt(e0, a.playerListAddUniqueIdOff, kOtherUniqueId);
    writeMcSsoString(e0, a.playerListAddNameOff, "OtherPlayer");
    writeMcSsoString(e0, a.playerListAddXuidOff, "other_xuid_sso");
    char* const otherOnlinePtr =
        writeMcHeapString(e0, a.playerListAddPlatformOnlineIdOff, "other_platform_online_heap_123456", scoped.tracker);

    // Entry 1: target player with SSO XUID + heap PlatformOnlineId.
    writeAt(e1, a.playerListAddUuidOff, kSourceUuid);
    writeAt(e1, a.playerListAddUniqueIdOff, kSourceUniqueId);
    writeMcSsoString(e1, a.playerListAddNameOff, "LocalPlayer");
    writeMcSsoString(e1, a.playerListAddXuidOff, "local_xuid_sso");
    char* const targetOnlinePtr =
        writeMcHeapString(e1, a.playerListAddPlatformOnlineIdOff, "local_platform_online_heap_123456", scoped.tracker);

    // Entry 2: target player matched by uniqueId with heap XUID + SSO PlatformOnlineId.
    writeAt(e2, a.playerListAddUuidOff, kOtherUuid);
    writeAt(e2, a.playerListAddUniqueIdOff, kSourceUniqueId);
    writeMcSsoString(e2, a.playerListAddNameOff, "LocalById");
    char* const targetXuidPtr =
        writeMcHeapString(e2, a.playerListAddXuidOff, "local_xuid_heap_long_string_987654", scoped.tracker);
    writeMcSsoString(e2, a.playerListAddPlatformOnlineIdOff, "local_online_sso");

    setVectorBounds(pkt.data(), a.playerListEntriesVecOff, entries.data(), 3, a.playerListEntryStride);

    EXPECT_TRUE(remapNativePacketInPlace(PacketIds::PlayerList, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn));

    // Target entries updated and privacy strings scrubbed.
    EXPECT_EQ(readAt<int64_t>(e1, a.playerListAddUniqueIdOff), kTargetUniqueId);
    EXPECT_EQ(readAt<UuidBytes>(e1, a.playerListAddUuidOff), kTargetUuid);
    EXPECT_EQ(readMcStringView(e1, a.playerListAddNameOff), "LocalPlayer");
    EXPECT_TRUE(isMcStringEmpty(e1, a.playerListAddXuidOff));
    EXPECT_TRUE(isMcStringEmpty(e1, a.playerListAddPlatformOnlineIdOff));

    EXPECT_EQ(readAt<int64_t>(e2, a.playerListAddUniqueIdOff), kTargetUniqueId);
    EXPECT_EQ(readAt<UuidBytes>(e2, a.playerListAddUuidOff), kTargetUuid);
    EXPECT_TRUE(isMcStringEmpty(e2, a.playerListAddXuidOff));
    EXPECT_TRUE(isMcStringEmpty(e2, a.playerListAddPlatformOnlineIdOff));

    // Third-party entry preserved intact and its heap string not freed.
    EXPECT_EQ(readAt<int64_t>(e0, a.playerListAddUniqueIdOff), kOtherUniqueId);
    EXPECT_EQ(readAt<UuidBytes>(e0, a.playerListAddUuidOff), kOtherUuid);
    EXPECT_EQ(readMcStringView(e0, a.playerListAddXuidOff), "other_xuid_sso");
    EXPECT_EQ(readMcStringView(e0, a.playerListAddPlatformOnlineIdOff), "other_platform_online_heap_123456");

    ASSERT_EQ(scoped.tracker.freedPointers.size(), 2u);
    EXPECT_EQ(scoped.tracker.freedPointers[0], static_cast<void*>(targetOnlinePtr));
    EXPECT_EQ(scoped.tracker.freedPointers[1], static_cast<void*>(targetXuidPtr));
    EXPECT_EQ(
        std::find(scoped.tracker.freedPointers.begin(), scoped.tracker.freedPointers.end(), otherOnlinePtr),
        scoped.tracker.freedPointers.end()
    );

    // Re-running without match returns false and frees nothing further.
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::PlayerList, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn));
    EXPECT_EQ(scoped.tracker.freedPointers.size(), 2u);
}

TEST(AndroidNativePacketRemapTest, PlayerListLegacyRemoveRemapsMatchingUuidOnly) {
    auto const                            a = makeLegacyAnchors();
    alignas(16) std::array<uint8_t, 0x80> pkt{};
    writeAt<uint8_t>(pkt.data(), a.playerListActionOff, 1); // Remove

    alignas(16) std::array<uint8_t, 0x68 * 2> entries{};
    uint8_t* const                            e0 = entries.data() + 0 * a.playerListEntryStride;
    uint8_t* const                            e1 = entries.data() + 1 * a.playerListEntryStride;
    writeAt(e0, a.playerListRemoveUuidOff, kOtherUuid);
    writeAt(e1, a.playerListRemoveUuidOff, kSourceUuid);
    setVectorBounds(pkt.data(), a.playerListEntriesVecOff, entries.data(), 2, a.playerListEntryStride);

    EXPECT_TRUE(remapNativePacketInPlace(PacketIds::PlayerList, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn));
    EXPECT_EQ(readAt<UuidBytes>(e0, a.playerListRemoveUuidOff), kOtherUuid);
    EXPECT_EQ(readAt<UuidBytes>(e1, a.playerListRemoveUuidOff), kTargetUuid);

    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::PlayerList, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn));
}

TEST(AndroidNativePacketRemapTest, PlayerListVariantMixedAddRemoveAndThirdParty) {
    ScopedFreeTracker scoped;
    auto const        a = makeVariantAnchors();

    alignas(16) std::array<uint8_t, 0x80>     pkt{};
    alignas(16) std::array<uint8_t, 0x88 * 4> entries{};
    uint8_t* const                            e0 = entries.data() + 0 * a.playerListEntryStride;
    uint8_t* const                            e1 = entries.data() + 1 * a.playerListEntryStride;
    uint8_t* const                            e2 = entries.data() + 2 * a.playerListEntryStride;
    uint8_t* const                            e3 = entries.data() + 3 * a.playerListEntryStride;

    // Entry 0: Add (tag=1), third-party with heap strings.
    writeAt<int32_t>(e0, a.playerListVariantTagOff, a.playerListVariantAddTag);
    writeAt(e0, a.playerListAddUuidOff, kOtherUuid);
    writeAt(e0, a.playerListAddUniqueIdOff, kOtherUniqueId);
    writeMcSsoString(e0, a.playerListAddNameOff, "ThirdParty");
    writeMcHeapString(e0, a.playerListAddXuidOff, "third_party_xuid_heap_0123456789", scoped.tracker);
    writeMcHeapString(e0, a.playerListAddPlatformOnlineIdOff, "third_party_online_heap_01234567", scoped.tracker);

    // Entry 1: Add (tag=1), target with SSO XUID + heap PlatformOnlineId.
    writeAt<int32_t>(e1, a.playerListVariantTagOff, a.playerListVariantAddTag);
    writeAt(e1, a.playerListAddUuidOff, kSourceUuid);
    writeAt(e1, a.playerListAddUniqueIdOff, kSourceUniqueId);
    writeMcSsoString(e1, a.playerListAddNameOff, "TargetAdd");
    writeMcSsoString(e1, a.playerListAddXuidOff, "target_xuid_sso");
    char* const targetOnlinePtr =
        writeMcHeapString(e1, a.playerListAddPlatformOnlineIdOff, "target_online_heap_0123456789abc", scoped.tracker);

    // Entry 2: Remove (tag=0), target UUID.
    writeAt<int32_t>(e2, a.playerListVariantTagOff, a.playerListVariantRemoveTag);
    writeAt(e2, a.playerListRemoveUuidOff, kSourceUuid);

    // Entry 3: Remove (tag=0), third-party UUID.
    writeAt<int32_t>(e3, a.playerListVariantTagOff, a.playerListVariantRemoveTag);
    writeAt(e3, a.playerListRemoveUuidOff, kOtherUuid);

    setVectorBounds(pkt.data(), a.playerListEntriesVecOff, entries.data(), 4, a.playerListEntryStride);

    EXPECT_TRUE(remapNativePacketInPlace(PacketIds::PlayerList, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn));

    EXPECT_EQ(readAt<int64_t>(e0, a.playerListAddUniqueIdOff), kOtherUniqueId);
    EXPECT_EQ(readAt<UuidBytes>(e0, a.playerListAddUuidOff), kOtherUuid);
    EXPECT_EQ(readMcStringView(e0, a.playerListAddXuidOff), "third_party_xuid_heap_0123456789");
    EXPECT_EQ(readMcStringView(e0, a.playerListAddPlatformOnlineIdOff), "third_party_online_heap_01234567");

    EXPECT_EQ(readAt<int64_t>(e1, a.playerListAddUniqueIdOff), kTargetUniqueId);
    EXPECT_EQ(readAt<UuidBytes>(e1, a.playerListAddUuidOff), kTargetUuid);
    EXPECT_TRUE(isMcStringEmpty(e1, a.playerListAddXuidOff));
    EXPECT_TRUE(isMcStringEmpty(e1, a.playerListAddPlatformOnlineIdOff));

    EXPECT_EQ(readAt<UuidBytes>(e2, a.playerListRemoveUuidOff), kTargetUuid);
    EXPECT_EQ(readAt<UuidBytes>(e3, a.playerListRemoveUuidOff), kOtherUuid);

    ASSERT_EQ(scoped.tracker.freedPointers.size(), 1u);
    EXPECT_EQ(scoped.tracker.freedPointers[0], static_cast<void*>(targetOnlinePtr));

    // Re-running on same packet must miss and return false.
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::PlayerList, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn));
}

TEST(AndroidNativePacketRemapTest, PlayerSkinUuidHitAndMiss) {
    for (auto const& a : {makeLegacyAnchors(), makeVariantAnchors()}) {
        alignas(16) std::array<uint8_t, 0x80> pkt{};
        writeAt(pkt.data(), a.playerSkinUuidOff, kSourceUuid);

        EXPECT_TRUE(remapNativePacketInPlace(PacketIds::PlayerSkin, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn));
        EXPECT_EQ(readAt<UuidBytes>(pkt.data(), a.playerSkinUuidOff), kTargetUuid);

        // Second pass no longer matches sourceUuid.
        EXPECT_FALSE(
            remapNativePacketInPlace(PacketIds::PlayerSkin, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn)
        );

        writeAt(pkt.data(), a.playerSkinUuidOff, kOtherUuid);
        EXPECT_FALSE(
            remapNativePacketInPlace(PacketIds::PlayerSkin, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn)
        );
        EXPECT_EQ(readAt<UuidBytes>(pkt.data(), a.playerSkinUuidOff), kOtherUuid);
    }
}

TEST(AndroidNativePacketRemapTest, SetPlayerSkinTrustedTransitionsIdempotencyAndSafety) {
    for (auto const& a : {makeLegacyAnchors(), makeVariantAnchors()}) {
        alignas(16) std::array<uint8_t, 0x80>  pkt{};
        alignas(16) std::array<uint8_t, 0x200> skinImpl{};
        writeAt<uintptr_t>(pkt.data(), a.playerSkinRefOff, reinterpret_cast<uintptr_t>(skinImpl.data()));

        // Unset(0) -> True(2) clears mIsPrimaryUser=0.
        writeAt<uint8_t>(skinImpl.data(), a.serializedSkinTrustedOff, 0);
        writeAt<uint8_t>(skinImpl.data(), a.serializedSkinPrimaryUserOff, 1);
        EXPECT_TRUE(setPlayerSkinTrustedInPlace(pkt.data(), a, true));
        EXPECT_EQ(readAt<uint8_t>(skinImpl.data(), a.serializedSkinTrustedOff), 2);
        EXPECT_EQ(readAt<uint8_t>(skinImpl.data(), a.serializedSkinPrimaryUserOff), 0);

        // True + Primary=1 -> True + Primary=0 returns true.
        writeAt<uint8_t>(skinImpl.data(), a.serializedSkinTrustedOff, 2);
        writeAt<uint8_t>(skinImpl.data(), a.serializedSkinPrimaryUserOff, 1);
        EXPECT_TRUE(setPlayerSkinTrustedInPlace(pkt.data(), a, true));
        EXPECT_EQ(readAt<uint8_t>(skinImpl.data(), a.serializedSkinTrustedOff), 2);
        EXPECT_EQ(readAt<uint8_t>(skinImpl.data(), a.serializedSkinPrimaryUserOff), 0);

        // True + Primary=0 -> True returns false (idempotent zero re-encode).
        EXPECT_FALSE(setPlayerSkinTrustedInPlace(pkt.data(), a, true));

        // True -> False(1) preserves mIsPrimaryUser.
        writeAt<uint8_t>(skinImpl.data(), a.serializedSkinPrimaryUserOff, 1);
        EXPECT_TRUE(setPlayerSkinTrustedInPlace(pkt.data(), a, false));
        EXPECT_EQ(readAt<uint8_t>(skinImpl.data(), a.serializedSkinTrustedOff), 1);
        EXPECT_EQ(readAt<uint8_t>(skinImpl.data(), a.serializedSkinPrimaryUserOff), 1);

        // False -> False returns false (idempotent).
        EXPECT_FALSE(setPlayerSkinTrustedInPlace(pkt.data(), a, false));

        // Null packet, null skin ref, and missing anchors return false safely.
        EXPECT_FALSE(setPlayerSkinTrustedInPlace(nullptr, a, true));

        writeAt<uintptr_t>(pkt.data(), a.playerSkinRefOff, 0);
        EXPECT_FALSE(setPlayerSkinTrustedInPlace(pkt.data(), a, true));

        writeAt<uintptr_t>(pkt.data(), a.playerSkinRefOff, reinterpret_cast<uintptr_t>(skinImpl.data()));
        auto missingRef             = a;
        missingRef.playerSkinRefOff = -1;
        EXPECT_FALSE(setPlayerSkinTrustedInPlace(pkt.data(), missingRef, true));

        auto missingTrusted                     = a;
        missingTrusted.serializedSkinTrustedOff = -1;
        EXPECT_FALSE(setPlayerSkinTrustedInPlace(pkt.data(), missingTrusted, true));

        auto missingPrimary                         = a;
        missingPrimary.serializedSkinPrimaryUserOff = -1;
        EXPECT_FALSE(setPlayerSkinTrustedInPlace(pkt.data(), missingPrimary, true));
    }
}

TEST(AndroidNativePacketRemapTest, SetScoreLegacyChangeAndRemove) {
    auto const                            a = makeLegacyAnchors();
    alignas(16) std::array<uint8_t, 0x80> pkt{};

    constexpr int64_t                         kSentinel = 1234567;
    alignas(16) std::array<uint8_t, 0x58 * 4> entries{};
    uint8_t* const                            e0 = entries.data() + 0 * a.setScoreEntryStride;
    uint8_t* const                            e1 = entries.data() + 1 * a.setScoreEntryStride;
    uint8_t* const                            e2 = entries.data() + 2 * a.setScoreEntryStride;
    uint8_t* const                            e3 = entries.data() + 3 * a.setScoreEntryStride;

    // Entry 0: Player (1) target.
    writeAt<uint8_t>(e0, a.setScoreIdentityTypeOff, 1);
    writeAt<int64_t>(e0, a.setScorePlayerIdOff, kSourceUniqueId);
    writeAt<int64_t>(e0, a.setScoreEntityIdOff, kSentinel);

    // Entry 1: Entity (2) target.
    writeAt<uint8_t>(e1, a.setScoreIdentityTypeOff, 2);
    writeAt<int64_t>(e1, a.setScorePlayerIdOff, kSentinel);
    writeAt<int64_t>(e1, a.setScoreEntityIdOff, kSourceUniqueId);

    // Entry 2: FakePlayer (3) must be skipped.
    writeAt<uint8_t>(e2, a.setScoreIdentityTypeOff, 3);
    writeAt<int64_t>(e2, a.setScorePlayerIdOff, kSourceUniqueId);
    writeAt<int64_t>(e2, a.setScoreEntityIdOff, kSourceUniqueId);

    // Entry 3: Player (1) third-party.
    writeAt<uint8_t>(e3, a.setScoreIdentityTypeOff, 1);
    writeAt<int64_t>(e3, a.setScorePlayerIdOff, kOtherUniqueId);
    writeAt<int64_t>(e3, a.setScoreEntityIdOff, kSentinel);

    setVectorBounds(pkt.data(), a.setScoreEntriesVecOff, entries.data(), 4, a.setScoreEntryStride);

    // Remove(1) skips entire packet and returns false.
    writeAt<uint8_t>(pkt.data(), a.setScoreTypeOff, 1);
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::SetScore, pkt.data(), a, kDefaultSpec, nullptr));
    EXPECT_EQ(readAt<int64_t>(e0, a.setScorePlayerIdOff), kSourceUniqueId);
    EXPECT_EQ(readAt<int64_t>(e1, a.setScoreEntityIdOff), kSourceUniqueId);

    // Change(0) remaps matching Player & Entity only.
    writeAt<uint8_t>(pkt.data(), a.setScoreTypeOff, 0);
    EXPECT_TRUE(remapNativePacketInPlace(PacketIds::SetScore, pkt.data(), a, kDefaultSpec, nullptr));

    EXPECT_EQ(readAt<int64_t>(e0, a.setScorePlayerIdOff), kTargetUniqueId);
    EXPECT_EQ(readAt<int64_t>(e0, a.setScoreEntityIdOff), kSentinel);

    EXPECT_EQ(readAt<int64_t>(e1, a.setScorePlayerIdOff), kSentinel);
    EXPECT_EQ(readAt<int64_t>(e1, a.setScoreEntityIdOff), kTargetUniqueId);

    EXPECT_EQ(readAt<int64_t>(e2, a.setScorePlayerIdOff), kSourceUniqueId);
    EXPECT_EQ(readAt<int64_t>(e2, a.setScoreEntityIdOff), kSourceUniqueId);
    EXPECT_EQ(readAt<int64_t>(e3, a.setScorePlayerIdOff), kOtherUniqueId);
}

TEST(AndroidNativePacketRemapTest, SetScoreVariantMixedTagsAndValueless) {
    auto const                            a = makeVariantAnchors();
    alignas(16) std::array<uint8_t, 0x80> pkt{};

    alignas(16) std::array<uint8_t, 0x50 * 6> entries{};
    uint8_t* const                            e0 = entries.data() + 0 * a.setScoreEntryStride;
    uint8_t* const                            e1 = entries.data() + 1 * a.setScoreEntryStride;
    uint8_t* const                            e2 = entries.data() + 2 * a.setScoreEntryStride;
    uint8_t* const                            e3 = entries.data() + 3 * a.setScoreEntryStride;
    uint8_t* const                            e4 = entries.data() + 4 * a.setScoreEntryStride;
    uint8_t* const                            e5 = entries.data() + 5 * a.setScoreEntryStride;

    // tag 0: Remove
    writeAt<int32_t>(e0, a.setScoreVariantTagOff, 0);
    writeAt<int64_t>(e0, a.setScorePlayerIdOff, kSourceUniqueId);
    // tag 1: Player (target)
    writeAt<int32_t>(e1, a.setScoreVariantTagOff, 1);
    writeAt<int64_t>(e1, a.setScorePlayerIdOff, kSourceUniqueId);
    // tag 2: Entity (target)
    writeAt<int32_t>(e2, a.setScoreVariantTagOff, 2);
    writeAt<int64_t>(e2, a.setScoreEntityIdOff, kSourceUniqueId);
    // tag 3: FakePlayer
    writeAt<int32_t>(e3, a.setScoreVariantTagOff, 3);
    writeAt<int64_t>(e3, a.setScorePlayerIdOff, kSourceUniqueId);
    // tag -1: valueless
    writeAt<int32_t>(e4, a.setScoreVariantTagOff, -1);
    writeAt<int64_t>(e4, a.setScorePlayerIdOff, kSourceUniqueId);
    // tag 1: Player (other)
    writeAt<int32_t>(e5, a.setScoreVariantTagOff, 1);
    writeAt<int64_t>(e5, a.setScorePlayerIdOff, kOtherUniqueId);

    setVectorBounds(pkt.data(), a.setScoreEntriesVecOff, entries.data(), 6, a.setScoreEntryStride);

    EXPECT_TRUE(remapNativePacketInPlace(PacketIds::SetScore, pkt.data(), a, kDefaultSpec, nullptr));
    EXPECT_EQ(readAt<int64_t>(e0, a.setScorePlayerIdOff), kSourceUniqueId);
    EXPECT_EQ(readAt<int64_t>(e1, a.setScorePlayerIdOff), kTargetUniqueId);
    EXPECT_EQ(readAt<int64_t>(e2, a.setScoreEntityIdOff), kTargetUniqueId);
    EXPECT_EQ(readAt<int64_t>(e3, a.setScorePlayerIdOff), kSourceUniqueId);
    EXPECT_EQ(readAt<int64_t>(e4, a.setScorePlayerIdOff), kSourceUniqueId);
    EXPECT_EQ(readAt<int64_t>(e5, a.setScorePlayerIdOff), kOtherUniqueId);

    // Packet without matching Player/Entity entries returns false.
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::SetScore, pkt.data(), a, kDefaultSpec, nullptr));
}

TEST(AndroidNativePacketRemapTest, SetScoreboardIdentityLegacyUpdateAndClear) {
    auto const                                a = makeLegacyAnchors();
    alignas(16) std::array<uint8_t, 0x80>     pkt{};
    alignas(16) std::array<uint8_t, 0x18 * 2> entries{};
    uint8_t* const                            e0 = entries.data() + 0 * a.setScoreboardIdentityEntryStride;
    uint8_t* const                            e1 = entries.data() + 1 * a.setScoreboardIdentityEntryStride;

    writeAt<int64_t>(e0, a.setScoreboardIdentityPlayerIdOff, kSourceUniqueId);
    writeAt<int64_t>(e1, a.setScoreboardIdentityPlayerIdOff, kOtherUniqueId);
    setVectorBounds(
        pkt.data(),
        a.setScoreboardIdentityEntriesVecOff,
        entries.data(),
        2,
        a.setScoreboardIdentityEntryStride
    );

    // Clear(1) skips and returns false.
    writeAt<uint8_t>(pkt.data(), a.setScoreboardIdentityTypeOff, 1);
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::SetScoreboardIdentity, pkt.data(), a, kDefaultSpec, nullptr));
    EXPECT_EQ(readAt<int64_t>(e0, a.setScoreboardIdentityPlayerIdOff), kSourceUniqueId);

    // Update(0) remaps matching entry only.
    writeAt<uint8_t>(pkt.data(), a.setScoreboardIdentityTypeOff, 0);
    EXPECT_TRUE(remapNativePacketInPlace(PacketIds::SetScoreboardIdentity, pkt.data(), a, kDefaultSpec, nullptr));
    EXPECT_EQ(readAt<int64_t>(e0, a.setScoreboardIdentityPlayerIdOff), kTargetUniqueId);
    EXPECT_EQ(readAt<int64_t>(e1, a.setScoreboardIdentityPlayerIdOff), kOtherUniqueId);
}

TEST(AndroidNativePacketRemapTest, SetScoreboardIdentityCerealOptionalAndRemove) {
    auto const                                a = makeVariantAnchors();
    alignas(16) std::array<uint8_t, 0x80>     pkt{};
    alignas(16) std::array<uint8_t, 0x20 * 3> entries{};
    uint8_t* const                            e0 = entries.data() + 0 * a.setScoreboardIdentityEntryStride;
    uint8_t* const                            e1 = entries.data() + 1 * a.setScoreboardIdentityEntryStride;
    uint8_t* const                            e2 = entries.data() + 2 * a.setScoreboardIdentityEntryStride;

    // Entry 0: disengaged optional holding matching raw bytes must still be skipped.
    writeAt<int64_t>(e0, a.setScoreboardIdentityPlayerIdOff, kSourceUniqueId);
    writeAt<uint8_t>(e0, a.setScoreboardIdentityPlayerIdHasValOff, 0);

    // Entry 1: engaged other player.
    writeAt<int64_t>(e1, a.setScoreboardIdentityPlayerIdOff, kOtherUniqueId);
    writeAt<uint8_t>(e1, a.setScoreboardIdentityPlayerIdHasValOff, 1);

    // Entry 2: engaged target player.
    writeAt<int64_t>(e2, a.setScoreboardIdentityPlayerIdOff, kSourceUniqueId);
    writeAt<uint8_t>(e2, a.setScoreboardIdentityPlayerIdHasValOff, 1);

    setVectorBounds(
        pkt.data(),
        a.setScoreboardIdentityEntriesVecOff,
        entries.data(),
        3,
        a.setScoreboardIdentityEntryStride
    );

    // Remove(1) skips and returns false.
    writeAt<uint8_t>(pkt.data(), a.setScoreboardIdentityTypeOff, 1);
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::SetScoreboardIdentity, pkt.data(), a, kDefaultSpec, nullptr));
    EXPECT_EQ(readAt<int64_t>(e2, a.setScoreboardIdentityPlayerIdOff), kSourceUniqueId);

    // Update(0) remaps engaged entry 2, leaves disengaged entry 0 and other entry 1 untouched.
    writeAt<uint8_t>(pkt.data(), a.setScoreboardIdentityTypeOff, 0);
    EXPECT_TRUE(remapNativePacketInPlace(PacketIds::SetScoreboardIdentity, pkt.data(), a, kDefaultSpec, nullptr));
    EXPECT_EQ(readAt<int64_t>(e0, a.setScoreboardIdentityPlayerIdOff), kSourceUniqueId);
    EXPECT_EQ(readAt<int64_t>(e1, a.setScoreboardIdentityPlayerIdOff), kOtherUniqueId);
    EXPECT_EQ(readAt<int64_t>(e2, a.setScoreboardIdentityPlayerIdOff), kTargetUniqueId);

    // Re-running with only disengaged sourceUniqueId returns false.
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::SetScoreboardIdentity, pkt.data(), a, kDefaultSpec, nullptr));
}

TEST(AndroidNativePacketRemapTest, AddPlayerSubjectMatchRemapsIdsLinksAndScrubsPrivacy) {
    for (bool const useVariant : {false, true}) {
        ScopedFreeTracker scoped;
        auto const        a = useVariant ? makeVariantAnchors() : makeLegacyAnchors();

        alignas(16) std::array<uint8_t, 0x700>    pkt{};
        alignas(16) std::array<uint8_t, 0x20 * 3> links{};
        uint8_t* const                            l0 = links.data() + 0 * a.actorLinkStride;
        uint8_t* const                            l1 = links.data() + 1 * a.actorLinkStride;
        uint8_t* const                            l2 = links.data() + 2 * a.actorLinkStride;

        writeAt<int64_t>(pkt.data(), a.addPlayerTargetUniqueIdOff, kSourceUniqueId);
        writeAt<uint64_t>(pkt.data(), a.addPlayerRuntimeIdOff, kSourceRuntimeId);
        writeAt(pkt.data(), a.addPlayerUuidOff, kSourceUuid);
        writeMcSsoString(pkt.data(), a.addPlayerNameOff, "LocalPlayer");

        char* expectedFreed = nullptr;
        if (useVariant) {
            expectedFreed = writeMcHeapString(
                pkt.data(),
                a.addPlayerPlatformOnlineIdOff,
                "online_heap_very_long_string_1234",
                scoped.tracker
            );
            writeMcSsoString(pkt.data(), a.addPlayerDeviceIdOff, "device_sso");
        } else {
            writeMcSsoString(pkt.data(), a.addPlayerPlatformOnlineIdOff, "online_sso");
            expectedFreed = writeMcHeapString(
                pkt.data(),
                a.addPlayerDeviceIdOff,
                "device_heap_very_long_string_1234",
                scoped.tracker
            );
        }

        writeAt<int64_t>(l0, a.actorLinkAOff, kSourceUniqueId);
        writeAt<int64_t>(l0, a.actorLinkBOff, 5001);
        writeAt<int64_t>(l1, a.actorLinkAOff, 5002);
        writeAt<int64_t>(l1, a.actorLinkBOff, kSourceUniqueId);
        writeAt<int64_t>(l2, a.actorLinkAOff, 5003);
        writeAt<int64_t>(l2, a.actorLinkBOff, 5004);
        setVectorBounds(pkt.data(), a.addPlayerLinksVecOff, links.data(), 3, a.actorLinkStride);

        EXPECT_TRUE(remapNativePacketInPlace(PacketIds::AddPlayer, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn));

        EXPECT_EQ(readAt<int64_t>(pkt.data(), a.addPlayerTargetUniqueIdOff), kTargetUniqueId);
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.addPlayerRuntimeIdOff), kTargetRuntimeId);
        EXPECT_EQ(readAt<UuidBytes>(pkt.data(), a.addPlayerUuidOff), kTargetUuid);
        EXPECT_EQ(readMcStringView(pkt.data(), a.addPlayerNameOff), "LocalPlayer");
        EXPECT_TRUE(isMcStringEmpty(pkt.data(), a.addPlayerPlatformOnlineIdOff));
        EXPECT_TRUE(isMcStringEmpty(pkt.data(), a.addPlayerDeviceIdOff));

        EXPECT_EQ(readAt<int64_t>(l0, a.actorLinkAOff), kTargetUniqueId);
        EXPECT_EQ(readAt<int64_t>(l0, a.actorLinkBOff), 5001);
        EXPECT_EQ(readAt<int64_t>(l1, a.actorLinkAOff), 5002);
        EXPECT_EQ(readAt<int64_t>(l1, a.actorLinkBOff), kTargetUniqueId);
        EXPECT_EQ(readAt<int64_t>(l2, a.actorLinkAOff), 5003);
        EXPECT_EQ(readAt<int64_t>(l2, a.actorLinkBOff), 5004);

        ASSERT_EQ(scoped.tracker.freedPointers.size(), 1u);
        EXPECT_EQ(scoped.tracker.freedPointers[0], static_cast<void*>(expectedFreed));
    }
}

TEST(AndroidNativePacketRemapTest, AddPlayerLinksOnlyMatchPreservesOtherPlayerSubjectAndPrivacy) {
    for (auto const& a : {makeLegacyAnchors(), makeVariantAnchors()}) {
        ScopedFreeTracker                         scoped;
        alignas(16) std::array<uint8_t, 0x700>    pkt{};
        alignas(16) std::array<uint8_t, 0x20 * 2> links{};
        uint8_t* const                            l0 = links.data() + 0 * a.actorLinkStride;
        uint8_t* const                            l1 = links.data() + 1 * a.actorLinkStride;

        writeAt<int64_t>(pkt.data(), a.addPlayerTargetUniqueIdOff, kOtherUniqueId);
        writeAt<uint64_t>(pkt.data(), a.addPlayerRuntimeIdOff, kOtherRuntimeId);
        writeAt(pkt.data(), a.addPlayerUuidOff, kOtherUuid);
        writeMcHeapString(
            pkt.data(),
            a.addPlayerPlatformOnlineIdOff,
            "other_online_heap_string_12345678",
            scoped.tracker
        );
        writeMcHeapString(pkt.data(), a.addPlayerDeviceIdOff, "other_device_heap_string_12345678", scoped.tracker);

        writeAt<int64_t>(l0, a.actorLinkAOff, kOtherUniqueId);
        writeAt<int64_t>(l0, a.actorLinkBOff, kSourceUniqueId);
        writeAt<int64_t>(l1, a.actorLinkAOff, kOtherUniqueId);
        writeAt<int64_t>(l1, a.actorLinkBOff, 7001);
        setVectorBounds(pkt.data(), a.addPlayerLinksVecOff, links.data(), 2, a.actorLinkStride);

        EXPECT_TRUE(remapNativePacketInPlace(PacketIds::AddPlayer, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn));

        // Link endpoint remapped while other player subject and privacy strings stay intact.
        EXPECT_EQ(readAt<int64_t>(l0, a.actorLinkAOff), kOtherUniqueId);
        EXPECT_EQ(readAt<int64_t>(l0, a.actorLinkBOff), kTargetUniqueId);
        EXPECT_EQ(readAt<int64_t>(l1, a.actorLinkAOff), kOtherUniqueId);
        EXPECT_EQ(readAt<int64_t>(l1, a.actorLinkBOff), 7001);

        EXPECT_EQ(readAt<int64_t>(pkt.data(), a.addPlayerTargetUniqueIdOff), kOtherUniqueId);
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.addPlayerRuntimeIdOff), kOtherRuntimeId);
        EXPECT_EQ(readAt<UuidBytes>(pkt.data(), a.addPlayerUuidOff), kOtherUuid);
        EXPECT_EQ(readMcStringView(pkt.data(), a.addPlayerPlatformOnlineIdOff), "other_online_heap_string_12345678");
        EXPECT_EQ(readMcStringView(pkt.data(), a.addPlayerDeviceIdOff), "other_device_heap_string_12345678");
        EXPECT_TRUE(scoped.tracker.freedPointers.empty());

        // Second pass has neither subject nor link match and returns false.
        EXPECT_FALSE(remapNativePacketInPlace(PacketIds::AddPlayer, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn));
    }
}

TEST(AndroidNativePacketRemapTest, AddActorMultipleLinksBidirectionalRemap) {
    for (auto const& a : {makeLegacyAnchors(), makeVariantAnchors()}) {
        alignas(16) std::array<uint8_t, 0x120>    pkt{};
        alignas(16) std::array<uint8_t, 0x20 * 3> links{};
        uint8_t* const                            l0 = links.data() + 0 * a.actorLinkStride;
        uint8_t* const                            l1 = links.data() + 1 * a.actorLinkStride;
        uint8_t* const                            l2 = links.data() + 2 * a.actorLinkStride;

        writeAt<int64_t>(pkt.data(), a.addActorEntityIdOff, 9001);
        writeAt<uint64_t>(pkt.data(), a.addActorRuntimeIdOff, 9002);

        writeAt<int64_t>(l0, a.actorLinkAOff, kSourceUniqueId);
        writeAt<int64_t>(l0, a.actorLinkBOff, 9001);
        writeAt<int64_t>(l1, a.actorLinkAOff, 9001);
        writeAt<int64_t>(l1, a.actorLinkBOff, kSourceUniqueId);
        writeAt<int64_t>(l2, a.actorLinkAOff, 9003);
        writeAt<int64_t>(l2, a.actorLinkBOff, 9004);
        setVectorBounds(pkt.data(), a.addActorLinksVecOff, links.data(), 3, a.actorLinkStride);

        EXPECT_TRUE(remapNativePacketInPlace(PacketIds::AddActor, pkt.data(), a, kDefaultSpec, nullptr));
        EXPECT_EQ(readAt<int64_t>(pkt.data(), a.addActorEntityIdOff), 9001);
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.addActorRuntimeIdOff), 9002);
        EXPECT_EQ(readAt<int64_t>(l0, a.actorLinkAOff), kTargetUniqueId);
        EXPECT_EQ(readAt<int64_t>(l0, a.actorLinkBOff), 9001);
        EXPECT_EQ(readAt<int64_t>(l1, a.actorLinkAOff), 9001);
        EXPECT_EQ(readAt<int64_t>(l1, a.actorLinkBOff), kTargetUniqueId);
        EXPECT_EQ(readAt<int64_t>(l2, a.actorLinkAOff), 9003);
        EXPECT_EQ(readAt<int64_t>(l2, a.actorLinkBOff), 9004);

        EXPECT_FALSE(remapNativePacketInPlace(PacketIds::AddActor, pkt.data(), a, kDefaultSpec, nullptr));
    }
}

TEST(AndroidNativePacketRemapTest, SetActorLinkRemapsAAndB) {
    auto const                            a = makeVariantAnchors();
    alignas(16) std::array<uint8_t, 0x80> pkt{};

    // Match A only.
    writeAt<int64_t>(pkt.data(), a.setActorLinkOff + a.actorLinkAOff, kSourceUniqueId);
    writeAt<int64_t>(pkt.data(), a.setActorLinkOff + a.actorLinkBOff, 3001);
    EXPECT_TRUE(remapNativePacketInPlace(PacketIds::SetActorLink, pkt.data(), a, kDefaultSpec, nullptr));
    EXPECT_EQ(readAt<int64_t>(pkt.data(), a.setActorLinkOff + a.actorLinkAOff), kTargetUniqueId);
    EXPECT_EQ(readAt<int64_t>(pkt.data(), a.setActorLinkOff + a.actorLinkBOff), 3001);

    // Match B only.
    writeAt<int64_t>(pkt.data(), a.setActorLinkOff + a.actorLinkAOff, 3002);
    writeAt<int64_t>(pkt.data(), a.setActorLinkOff + a.actorLinkBOff, kSourceUniqueId);
    EXPECT_TRUE(remapNativePacketInPlace(PacketIds::SetActorLink, pkt.data(), a, kDefaultSpec, nullptr));
    EXPECT_EQ(readAt<int64_t>(pkt.data(), a.setActorLinkOff + a.actorLinkAOff), 3002);
    EXPECT_EQ(readAt<int64_t>(pkt.data(), a.setActorLinkOff + a.actorLinkBOff), kTargetUniqueId);

    // Match both A and B.
    writeAt<int64_t>(pkt.data(), a.setActorLinkOff + a.actorLinkAOff, kSourceUniqueId);
    writeAt<int64_t>(pkt.data(), a.setActorLinkOff + a.actorLinkBOff, kSourceUniqueId);
    EXPECT_TRUE(remapNativePacketInPlace(PacketIds::SetActorLink, pkt.data(), a, kDefaultSpec, nullptr));
    EXPECT_EQ(readAt<int64_t>(pkt.data(), a.setActorLinkOff + a.actorLinkAOff), kTargetUniqueId);
    EXPECT_EQ(readAt<int64_t>(pkt.data(), a.setActorLinkOff + a.actorLinkBOff), kTargetUniqueId);

    // No match.
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::SetActorLink, pkt.data(), a, kDefaultSpec, nullptr));
}

TEST(AndroidNativePacketRemapTest, RemoveActorAndPlayerActionRemap) {
    auto const a = makeVariantAnchors();

    alignas(16) std::array<uint8_t, 0x60> removePkt{};
    writeAt<int64_t>(removePkt.data(), a.removeActorEntityIdOff, kSourceUniqueId);
    EXPECT_TRUE(remapNativePacketInPlace(PacketIds::RemoveActor, removePkt.data(), a, kDefaultSpec, nullptr));
    EXPECT_EQ(readAt<int64_t>(removePkt.data(), a.removeActorEntityIdOff), kTargetUniqueId);
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::RemoveActor, removePkt.data(), a, kDefaultSpec, nullptr));

    alignas(16) std::array<uint8_t, 0x60> actionPkt{};
    writeAt<uint64_t>(actionPkt.data(), a.playerActionRuntimeIdOff, kSourceRuntimeId);
    writeAt<int32_t>(actionPkt.data(), a.playerActionActionOff, 5);
    EXPECT_TRUE(remapNativePacketInPlace(PacketIds::PlayerAction, actionPkt.data(), a, kDefaultSpec, nullptr));
    EXPECT_EQ(readAt<uint64_t>(actionPkt.data(), a.playerActionRuntimeIdOff), kTargetRuntimeId);
    EXPECT_EQ(readAt<int32_t>(actionPkt.data(), a.playerActionActionOff), 5);
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::PlayerAction, actionPkt.data(), a, kDefaultSpec, nullptr));
}

TEST(AndroidNativePacketRemapTest, MissingAnchorsNullPacketUnsupportedIdAndEmptySpecReturnFalse) {
    alignas(16) std::array<uint8_t, 0x700> pkt{};
    AndroidPacketAnchors const             emptyAnchors{};
    auto const                             validAnchors = makeVariantAnchors();

    constexpr std::array<uint16_t, 9> kCoreIds{
        PacketIds::AddPlayer,
        PacketIds::AddActor,
        PacketIds::RemoveActor,
        PacketIds::PlayerAction,
        PacketIds::SetActorLink,
        PacketIds::PlayerList,
        PacketIds::PlayerSkin,
        PacketIds::SetScore,
        PacketIds::SetScoreboardIdentity
    };

    for (uint16_t const id : kCoreIds) {
        EXPECT_FALSE(remapNativePacketInPlace(id, nullptr, validAnchors, kDefaultSpec, &FreeTracker::freeFn));
        EXPECT_FALSE(remapNativePacketInPlace(id, pkt.data(), emptyAnchors, kDefaultSpec, &FreeTracker::freeFn));
        EXPECT_FALSE(
            remapNativePacketInPlace(id, pkt.data(), validAnchors, ports::LocalPlayerRemapSpec{}, &FreeTracker::freeFn)
        );
    }

    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::SetTime, pkt.data(), validAnchors, kDefaultSpec, nullptr));
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::MovePlayer, pkt.data(), validAnchors, kDefaultSpec, nullptr));
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::SubChunkPacket, pkt.data(), validAnchors, kDefaultSpec, nullptr));
    EXPECT_FALSE(remapNativePacketInPlace(uint16_t{9}, pkt.data(), validAnchors, kDefaultSpec, nullptr));
    EXPECT_FALSE(remapNativePacketInPlace(9999, pkt.data(), validAnchors, kDefaultSpec, nullptr));

    auto brokenAddPlayer                 = validAnchors;
    brokenAddPlayer.addPlayerLinksVecOff = -1;
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::AddPlayer, pkt.data(), brokenAddPlayer, kDefaultSpec, nullptr));

    auto brokenAddActor                = validAnchors;
    brokenAddActor.addActorLinksVecOff = -1;
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::AddActor, pkt.data(), brokenAddActor, kDefaultSpec, nullptr));

    auto brokenLink            = validAnchors;
    brokenLink.setActorLinkOff = -1;
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::SetActorLink, pkt.data(), brokenLink, kDefaultSpec, nullptr));

    auto brokenRemove                   = validAnchors;
    brokenRemove.removeActorEntityIdOff = -1;
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::RemoveActor, pkt.data(), brokenRemove, kDefaultSpec, nullptr));

    auto brokenAction                     = validAnchors;
    brokenAction.playerActionRuntimeIdOff = -1;
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::PlayerAction, pkt.data(), brokenAction, kDefaultSpec, nullptr));

    auto brokenPlayerList                    = validAnchors;
    brokenPlayerList.playerListEntriesVecOff = -1;
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::PlayerList, pkt.data(), brokenPlayerList, kDefaultSpec, nullptr));

    auto brokenSkin              = validAnchors;
    brokenSkin.playerSkinUuidOff = -1;
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::PlayerSkin, pkt.data(), brokenSkin, kDefaultSpec, nullptr));

    auto brokenScore                  = validAnchors;
    brokenScore.setScoreEntriesVecOff = -1;
    EXPECT_FALSE(remapNativePacketInPlace(PacketIds::SetScore, pkt.data(), brokenScore, kDefaultSpec, nullptr));

    auto brokenIdentity                               = validAnchors;
    brokenIdentity.setScoreboardIdentityEntriesVecOff = -1;
    EXPECT_FALSE(
        remapNativePacketInPlace(PacketIds::SetScoreboardIdentity, pkt.data(), brokenIdentity, kDefaultSpec, nullptr)
    );
}

struct SingleIdPacketCase {
    uint16_t packetId;
    int32_t AndroidPacketAnchors::* field;
};

template <typename IdType, size_t N>
void verifySingleIdExtendedPackets(
    std::array<SingleIdPacketCase, N> const& cases,
    IdType                                   sourceId,
    IdType                                   targetId,
    IdType                                   otherId
) {
    for (auto const& a : {makeLegacyAnchors(), makeVariantAnchors()}) {
        for (auto const& entry : cases) {
            SCOPED_TRACE(entry.packetId);
            int32_t const off = a.*(entry.field);
            ASSERT_GE(off, 0);
            EXPECT_TRUE(hasRemapLayout(entry.packetId, a));

            alignas(16) std::array<uint8_t, 0x200> pkt{};
            writeAt<IdType>(pkt.data(), off, sourceId);
            EXPECT_TRUE(remapNativePacketInPlace(entry.packetId, pkt.data(), a, kDefaultSpec, nullptr));
            EXPECT_EQ(readAt<IdType>(pkt.data(), off), targetId);
            EXPECT_FALSE(remapNativePacketInPlace(entry.packetId, pkt.data(), a, kDefaultSpec, nullptr));
            EXPECT_EQ(readAt<IdType>(pkt.data(), off), targetId);

            writeAt<IdType>(pkt.data(), off, otherId);
            EXPECT_FALSE(remapNativePacketInPlace(entry.packetId, pkt.data(), a, kDefaultSpec, nullptr));
            EXPECT_EQ(readAt<IdType>(pkt.data(), off), otherId);

            auto broken           = a;
            broken.*(entry.field) = -1;
            writeAt<IdType>(pkt.data(), off, sourceId);
            EXPECT_FALSE(hasRemapLayout(entry.packetId, broken));
            EXPECT_FALSE(remapNativePacketInPlace(entry.packetId, pkt.data(), broken, kDefaultSpec, nullptr));
            EXPECT_EQ(readAt<IdType>(pkt.data(), off), sourceId);

            EXPECT_FALSE(remapNativePacketInPlace(entry.packetId, nullptr, a, kDefaultSpec, nullptr));
            EXPECT_FALSE(
                remapNativePacketInPlace(entry.packetId, pkt.data(), a, ports::LocalPlayerRemapSpec{}, nullptr)
            );
        }
    }
}

TEST(AndroidNativePacketRemapTest, Parity33Packets) {
    auto const                 legacy  = makeLegacyAnchors();
    auto const                 variant = makeVariantAnchors();
    AndroidPacketAnchors const empty{};

    EXPECT_EQ(core::recording::kLocalPlayerRemapPackets.size(), 33u);
    for (auto const& entry : core::recording::kLocalPlayerRemapPackets) {
        SCOPED_TRACE(entry.packetId);
        EXPECT_TRUE(hasRemapLayout(entry.packetId, legacy));
        EXPECT_TRUE(hasRemapLayout(entry.packetId, variant));
        EXPECT_FALSE(hasRemapLayout(entry.packetId, empty));
    }

    constexpr std::array<uint16_t, 5> kNonRemapIds{
        PacketIds::MovePlayer,
        uint16_t{9}, // TextPacket
        PacketIds::SubChunkPacket,
        PacketIds::SetTime,
        uint16_t{9999}
    };
    alignas(16) std::array<uint8_t, 0x200> pkt{};
    for (uint16_t const id : kNonRemapIds) {
        SCOPED_TRACE(id);
        EXPECT_FALSE(hasRemapLayout(id, legacy));
        EXPECT_FALSE(hasRemapLayout(id, variant));
        EXPECT_FALSE(hasRemapLayout(id, empty));
        EXPECT_FALSE(remapNativePacketInPlace(id, pkt.data(), legacy, kDefaultSpec, &FreeTracker::freeFn));
        EXPECT_FALSE(remapNativePacketInPlace(id, pkt.data(), variant, kDefaultSpec, &FreeTracker::freeFn));
    }
}

TEST(AndroidNativePacketRemapTest, TakeItemActorItemActorBothAndMiss) {
    for (auto const& a : {makeLegacyAnchors(), makeVariantAnchors()}) {
        alignas(16) std::array<uint8_t, 0x80> pkt{};

        // Item runtime ID only match.
        writeAt<uint64_t>(pkt.data(), a.takeItemActorItemIdOff, kSourceRuntimeId);
        writeAt<uint64_t>(pkt.data(), a.takeItemActorActorIdOff, kOtherRuntimeId);
        EXPECT_TRUE(remapNativePacketInPlace(PacketIds::TakeItemActor, pkt.data(), a, kDefaultSpec, nullptr));
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.takeItemActorItemIdOff), kTargetRuntimeId);
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.takeItemActorActorIdOff), kOtherRuntimeId);

        // Actor runtime ID only match.
        writeAt<uint64_t>(pkt.data(), a.takeItemActorItemIdOff, kOtherRuntimeId);
        writeAt<uint64_t>(pkt.data(), a.takeItemActorActorIdOff, kSourceRuntimeId);
        EXPECT_TRUE(remapNativePacketInPlace(PacketIds::TakeItemActor, pkt.data(), a, kDefaultSpec, nullptr));
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.takeItemActorItemIdOff), kOtherRuntimeId);
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.takeItemActorActorIdOff), kTargetRuntimeId);

        // Both fields match.
        writeAt<uint64_t>(pkt.data(), a.takeItemActorItemIdOff, kSourceRuntimeId);
        writeAt<uint64_t>(pkt.data(), a.takeItemActorActorIdOff, kSourceRuntimeId);
        EXPECT_TRUE(remapNativePacketInPlace(PacketIds::TakeItemActor, pkt.data(), a, kDefaultSpec, nullptr));
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.takeItemActorItemIdOff), kTargetRuntimeId);
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.takeItemActorActorIdOff), kTargetRuntimeId);

        // Neither matches.
        writeAt<uint64_t>(pkt.data(), a.takeItemActorItemIdOff, kOtherRuntimeId);
        writeAt<uint64_t>(pkt.data(), a.takeItemActorActorIdOff, kOtherRuntimeId + 1);
        EXPECT_FALSE(remapNativePacketInPlace(PacketIds::TakeItemActor, pkt.data(), a, kDefaultSpec, nullptr));
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.takeItemActorItemIdOff), kOtherRuntimeId);
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.takeItemActorActorIdOff), kOtherRuntimeId + 1);

        // Missing or colliding anchors return false.
        auto missingItem                   = a;
        missingItem.takeItemActorItemIdOff = -1;
        EXPECT_FALSE(hasRemapLayout(PacketIds::TakeItemActor, missingItem));
        EXPECT_FALSE(
            remapNativePacketInPlace(PacketIds::TakeItemActor, pkt.data(), missingItem, kDefaultSpec, nullptr)
        );

        auto missingActor                    = a;
        missingActor.takeItemActorActorIdOff = -1;
        EXPECT_FALSE(hasRemapLayout(PacketIds::TakeItemActor, missingActor));
        EXPECT_FALSE(
            remapNativePacketInPlace(PacketIds::TakeItemActor, pkt.data(), missingActor, kDefaultSpec, nullptr)
        );

        auto colliding                    = a;
        colliding.takeItemActorActorIdOff = colliding.takeItemActorItemIdOff;
        EXPECT_FALSE(hasRemapLayout(PacketIds::TakeItemActor, colliding));
        EXPECT_FALSE(remapNativePacketInPlace(PacketIds::TakeItemActor, pkt.data(), colliding, kDefaultSpec, nullptr));
    }
}

TEST(AndroidNativePacketRemapTest, EmoteRuntimeIdRemapPrivacyScrubAndCorruptStringSafety) {
    for (auto const& a : {makeLegacyAnchors(), makeVariantAnchors()}) {
        ScopedFreeTracker                      scoped;
        alignas(16) std::array<uint8_t, 0x100> pkt{};

        // Hit with SSO Xuid + heap PlatformId.
        writeAt<uint64_t>(pkt.data(), a.emoteRuntimeIdOff, kSourceRuntimeId);
        writeMcSsoString(pkt.data(), a.emoteXuidOff, "emote_xuid_sso");
        char* const platformPtr1 =
            writeMcHeapString(pkt.data(), a.emotePlatformIdOff, "emote_platform_heap_0123456789ab", scoped.tracker);
        EXPECT_TRUE(remapNativePacketInPlace(PacketIds::Emote, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn));
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.emoteRuntimeIdOff), kTargetRuntimeId);
        EXPECT_TRUE(isMcStringEmpty(pkt.data(), a.emoteXuidOff));
        EXPECT_TRUE(isMcStringEmpty(pkt.data(), a.emotePlatformIdOff));
        ASSERT_EQ(scoped.tracker.freedPointers.size(), 1u);
        EXPECT_EQ(scoped.tracker.freedPointers[0], static_cast<void*>(platformPtr1));
        EXPECT_FALSE(remapNativePacketInPlace(PacketIds::Emote, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn));
        EXPECT_EQ(scoped.tracker.freedPointers.size(), 1u);

        // Hit with heap Xuid + heap PlatformId.
        writeAt<uint64_t>(pkt.data(), a.emoteRuntimeIdOff, kSourceRuntimeId);
        char* const xuidPtr =
            writeMcHeapString(pkt.data(), a.emoteXuidOff, "emote_xuid_heap_0123456789abcdef", scoped.tracker);
        char* const platformPtr2 =
            writeMcHeapString(pkt.data(), a.emotePlatformIdOff, "emote_plat_heap_0123456789abcdef", scoped.tracker);
        EXPECT_TRUE(remapNativePacketInPlace(PacketIds::Emote, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn));
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.emoteRuntimeIdOff), kTargetRuntimeId);
        EXPECT_TRUE(isMcStringEmpty(pkt.data(), a.emoteXuidOff));
        EXPECT_TRUE(isMcStringEmpty(pkt.data(), a.emotePlatformIdOff));
        ASSERT_EQ(scoped.tracker.freedPointers.size(), 3u);
        EXPECT_EQ(scoped.tracker.freedPointers[1], static_cast<void*>(xuidPtr));
        EXPECT_EQ(scoped.tracker.freedPointers[2], static_cast<void*>(platformPtr2));

        // Miss preserves runtime ID and both privacy strings untouched.
        scoped.tracker.reset();
        writeAt<uint64_t>(pkt.data(), a.emoteRuntimeIdOff, kOtherRuntimeId);
        char* const otherXuidPtr =
            writeMcHeapString(pkt.data(), a.emoteXuidOff, "other_emote_xuid_heap_0123456789", scoped.tracker);
        char* const otherPlatPtr =
            writeMcHeapString(pkt.data(), a.emotePlatformIdOff, "other_emote_plat_heap_0123456789", scoped.tracker);
        EXPECT_FALSE(remapNativePacketInPlace(PacketIds::Emote, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn));
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.emoteRuntimeIdOff), kOtherRuntimeId);
        EXPECT_EQ(readMcStringView(pkt.data(), a.emoteXuidOff), "other_emote_xuid_heap_0123456789");
        EXPECT_EQ(readMcStringView(pkt.data(), a.emotePlatformIdOff), "other_emote_plat_heap_0123456789");
        EXPECT_TRUE(scoped.tracker.freedPointers.empty());
        EXPECT_EQ(
            std::find(scoped.tracker.freedPointers.begin(), scoped.tracker.freedPointers.end(), otherXuidPtr),
            scoped.tracker.freedPointers.end()
        );
        EXPECT_EQ(
            std::find(scoped.tracker.freedPointers.begin(), scoped.tracker.freedPointers.end(), otherPlatPtr),
            scoped.tracker.freedPointers.end()
        );

        // Corrupted Xuid (SSO len 23 > 22) rejects safely without overwriting runtime ID.
        std::memset(pkt.data(), 0, pkt.size());
        writeAt<uint64_t>(pkt.data(), a.emoteRuntimeIdOff, kSourceRuntimeId);
        pkt[static_cast<size_t>(a.emoteXuidOff)] = static_cast<uint8_t>(23u << 1);
        writeMcSsoString(pkt.data(), a.emotePlatformIdOff, "ok_platform");
        EXPECT_FALSE(remapNativePacketInPlace(PacketIds::Emote, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn));
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.emoteRuntimeIdOff), kSourceRuntimeId);

        // Valid SSO Xuid + corrupted PlatformId rejects safely without overwriting runtime ID.
        writeMcSsoString(pkt.data(), a.emoteXuidOff, "ok_xuid");
        pkt[static_cast<size_t>(a.emotePlatformIdOff)] = static_cast<uint8_t>(23u << 1);
        EXPECT_FALSE(remapNativePacketInPlace(PacketIds::Emote, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn));
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.emoteRuntimeIdOff), kSourceRuntimeId);

        // Heap string with missing freeFn rejects safely without overwriting runtime ID.
        writeMcHeapString(pkt.data(), a.emoteXuidOff, "heap_no_free_fn_0123456789abcdef", scoped.tracker);
        writeMcSsoString(pkt.data(), a.emotePlatformIdOff, "ok_platform");
        EXPECT_FALSE(remapNativePacketInPlace(PacketIds::Emote, pkt.data(), a, kDefaultSpec, nullptr));
        EXPECT_EQ(readAt<uint64_t>(pkt.data(), a.emoteRuntimeIdOff), kSourceRuntimeId);

        // Missing anchors return false.
        auto missingXuid         = a;
        missingXuid.emoteXuidOff = -1;
        EXPECT_FALSE(hasRemapLayout(PacketIds::Emote, missingXuid));
        EXPECT_FALSE(
            remapNativePacketInPlace(PacketIds::Emote, pkt.data(), missingXuid, kDefaultSpec, &FreeTracker::freeFn)
        );
    }
}

TEST(AndroidNativePacketRemapTest, AnimateEntityVectorRemapEmptyMissAndInvalidBounds) {
    for (auto const& a : {makeLegacyAnchors(), makeVariantAnchors()}) {
        alignas(16) std::array<uint8_t, 0x80> pkt{};
        alignas(16) std::array<uint64_t, 4>
                    ids{kOtherRuntimeId, kSourceRuntimeId, kOtherRuntimeId + 1, kSourceRuntimeId};
        auto* const rawIds = reinterpret_cast<uint8_t*>(ids.data());

        // Multi-element [other, source, other, source] remaps all matching entries.
        setVectorBounds(pkt.data(), a.animateEntityRuntimeIdsVecOff, rawIds, ids.size(), sizeof(uint64_t));
        EXPECT_TRUE(remapNativePacketInPlace(PacketIds::TriggerAnimation, pkt.data(), a, kDefaultSpec, nullptr));
        EXPECT_EQ(ids[0], kOtherRuntimeId);
        EXPECT_EQ(ids[1], kTargetRuntimeId);
        EXPECT_EQ(ids[2], kOtherRuntimeId + 1);
        EXPECT_EQ(ids[3], kTargetRuntimeId);

        // No match on re-run returns false and preserves values.
        EXPECT_FALSE(remapNativePacketInPlace(PacketIds::TriggerAnimation, pkt.data(), a, kDefaultSpec, nullptr));
        EXPECT_EQ(ids[0], kOtherRuntimeId);
        EXPECT_EQ(ids[1], kTargetRuntimeId);
        EXPECT_EQ(ids[2], kOtherRuntimeId + 1);
        EXPECT_EQ(ids[3], kTargetRuntimeId);

        // Empty vectors return false.
        setVectorBounds(pkt.data(), a.animateEntityRuntimeIdsVecOff, nullptr, 0, sizeof(uint64_t));
        EXPECT_FALSE(remapNativePacketInPlace(PacketIds::TriggerAnimation, pkt.data(), a, kDefaultSpec, nullptr));
        auto const begin = reinterpret_cast<uintptr_t>(ids.data());
        writeAt(pkt.data(), a.animateEntityRuntimeIdsVecOff, std::array<uintptr_t, 3>{begin, begin, begin});
        EXPECT_FALSE(remapNativePacketInPlace(PacketIds::TriggerAnimation, pkt.data(), a, kDefaultSpec, nullptr));

        // Invalid vector bounds: end < begin.
        ids = {kSourceRuntimeId, kSourceRuntimeId, kOtherRuntimeId, kOtherRuntimeId};
        writeAt(pkt.data(), a.animateEntityRuntimeIdsVecOff, std::array<uintptr_t, 3>{begin + 16, begin, begin + 16});
        EXPECT_FALSE(remapNativePacketInPlace(PacketIds::TriggerAnimation, pkt.data(), a, kDefaultSpec, nullptr));
        EXPECT_EQ(ids[0], kSourceRuntimeId);
        EXPECT_EQ(ids[1], kSourceRuntimeId);

        // Invalid vector bounds: non-8B aligned end.
        writeAt(pkt.data(), a.animateEntityRuntimeIdsVecOff, std::array<uintptr_t, 3>{begin, begin + 4, begin + 4});
        EXPECT_FALSE(remapNativePacketInPlace(PacketIds::TriggerAnimation, pkt.data(), a, kDefaultSpec, nullptr));
        EXPECT_EQ(ids[0], kSourceRuntimeId);

        // Invalid vector bounds: non-8B aligned capacity.
        writeAt(pkt.data(), a.animateEntityRuntimeIdsVecOff, std::array<uintptr_t, 3>{begin, begin + 8, begin + 12});
        EXPECT_FALSE(remapNativePacketInPlace(PacketIds::TriggerAnimation, pkt.data(), a, kDefaultSpec, nullptr));
        EXPECT_EQ(ids[0], kSourceRuntimeId);

        // Missing anchor returns false.
        auto missingVec                          = a;
        missingVec.animateEntityRuntimeIdsVecOff = -1;
        EXPECT_FALSE(hasRemapLayout(PacketIds::TriggerAnimation, missingVec));
        EXPECT_FALSE(
            remapNativePacketInPlace(PacketIds::TriggerAnimation, pkt.data(), missingVec, kDefaultSpec, nullptr)
        );
    }
}

TEST(AndroidNativePacketRemapTest, ExtendedSingleRuntimeIdPacketsDualGenerationBatch) {
    constexpr std::array<SingleIdPacketCase, 12> kRuntimeCases{
        {
         {PacketIds::ActorEvent, &AndroidPacketAnchors::actorEventRuntimeIdOff},
         {PacketIds::MobEffect, &AndroidPacketAnchors::mobEffectRuntimeIdOff},
         {PacketIds::UpdateAttributes, &AndroidPacketAnchors::updateAttributesRuntimeIdOff},
         {PacketIds::PlayerEquipment, &AndroidPacketAnchors::mobEquipmentRuntimeIdOff},
         {PacketIds::MobArmorEquipment, &AndroidPacketAnchors::mobArmorEquipmentRuntimeIdOff},
         {PacketIds::SetActorData, &AndroidPacketAnchors::setActorDataRuntimeIdOff},
         {PacketIds::SetActorMotion, &AndroidPacketAnchors::setActorMotionRuntimeIdOff},
         {PacketIds::Animate, &AndroidPacketAnchors::animateRuntimeIdOff},
         {PacketIds::Respawn, &AndroidPacketAnchors::respawnRuntimeIdOff},
         {PacketIds::EmoteList, &AndroidPacketAnchors::emoteListRuntimeIdOff},
         {PacketIds::MotionPredictionHints, &AndroidPacketAnchors::motionPredictionHintsRuntimeIdOff},
         {PacketIds::MovementEffect, &AndroidPacketAnchors::movementEffectRuntimeIdOff},
         }
    };
    verifySingleIdExtendedPackets<uint64_t>(kRuntimeCases, kSourceRuntimeId, kTargetRuntimeId, kOtherRuntimeId);
}

TEST(AndroidNativePacketRemapTest, ExtendedSingleUniqueIdPacketsDualGenerationBatch) {
    constexpr std::array<SingleIdPacketCase, 7> kUniqueCases{
        {
         {PacketIds::BossEvent, &AndroidPacketAnchors::bossEventBossIdOff},
         {PacketIds::SpawnParticleEffect, &AndroidPacketAnchors::spawnParticleEffectActorIdOff},
         {PacketIds::LevelSoundEvent, &AndroidPacketAnchors::levelSoundEventActorIdOff},
         {PacketIds::UpdatePlayerGameType, &AndroidPacketAnchors::updatePlayerGameTypeTargetOff},
         {PacketIds::UpdateAbilitiesPacket, &AndroidPacketAnchors::updateAbilitiesTargetPlayerOff},
         {PacketIds::PlayerUpdateEntityOverridesPacket, &AndroidPacketAnchors::playerUpdateEntityOverridesIdOff},
         {PacketIds::PlayerLocation, &AndroidPacketAnchors::playerLocationIdOff},
         }
    };
    verifySingleIdExtendedPackets<int64_t>(kUniqueCases, kSourceUniqueId, kTargetUniqueId, kOtherUniqueId);
}

TEST(AndroidNativePacketRemapTest, RemapNativePacketInPlaceStatusDistinguishesNotMatchedRemappedFailed) {
    for (auto const& a : {makeLegacyAnchors(), makeVariantAnchors()}) {
        ScopedFreeTracker                     scoped;
        alignas(16) std::array<uint8_t, 0x80> pkt{};
        alignas(16) std::array<uint8_t, 0x90> entry{};
        uint8_t* const                        e = entry.data();

        // Valid remote entry returns NotMatched.
        if (a.playerListIsVariantLayout) {
            writeAt<int32_t>(e, a.playerListVariantTagOff, a.playerListVariantAddTag);
        } else {
            writeAt<uint8_t>(pkt.data(), a.playerListActionOff, 0);
        }
        writeAt(e, a.playerListAddUuidOff, kOtherUuid);
        writeAt(e, a.playerListAddUniqueIdOff, kOtherUniqueId);
        writeMcSsoString(e, a.playerListAddXuidOff, "other_xuid");
        writeMcSsoString(e, a.playerListAddPlatformOnlineIdOff, "other_online");
        setVectorBounds(pkt.data(), a.playerListEntriesVecOff, e, 1, a.playerListEntryStride);
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(PacketIds::PlayerList, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn),
            ports::LocalPlayerRemapStatus::NotMatched
        );

        // Local entry with valid privacy strings returns Remapped.
        writeAt(e, a.playerListAddUuidOff, kSourceUuid);
        writeAt(e, a.playerListAddUniqueIdOff, kSourceUniqueId);
        writeMcSsoString(e, a.playerListAddXuidOff, "local_xuid");
        writeMcSsoString(e, a.playerListAddPlatformOnlineIdOff, "local_online");
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(PacketIds::PlayerList, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn),
            ports::LocalPlayerRemapStatus::Remapped
        );
        EXPECT_EQ(readAt<int64_t>(e, a.playerListAddUniqueIdOff), kTargetUniqueId);
        EXPECT_EQ(readAt<UuidBytes>(e, a.playerListAddUuidOff), kTargetUuid);

        // Missing layout or null packet returns Failed.
        auto missingLayout                 = a;
        missingLayout.playerListAddXuidOff = -1;
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(
                PacketIds::PlayerList,
                pkt.data(),
                missingLayout,
                kDefaultSpec,
                &FreeTracker::freeFn
            ),
            ports::LocalPlayerRemapStatus::Failed
        );
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(PacketIds::PlayerList, nullptr, a, kDefaultSpec, &FreeTracker::freeFn),
            ports::LocalPlayerRemapStatus::Failed
        );

        // Invalid vector bounds return Failed.
        auto const begin = reinterpret_cast<uintptr_t>(e);
        writeAt(pkt.data(), a.playerListEntriesVecOff, std::array<uintptr_t, 3>{begin + 8, begin, begin + 8});
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(PacketIds::PlayerList, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn),
            ports::LocalPlayerRemapStatus::Failed
        );

        // Corrupted privacy string fails scrubbing and preserves original local IDs.
        setVectorBounds(pkt.data(), a.playerListEntriesVecOff, e, 1, a.playerListEntryStride);
        writeAt(e, a.playerListAddUuidOff, kSourceUuid);
        writeAt(e, a.playerListAddUniqueIdOff, kSourceUniqueId);
        e[static_cast<size_t>(a.playerListAddXuidOff)] = static_cast<uint8_t>(23u << 1);
        writeMcSsoString(e, a.playerListAddPlatformOnlineIdOff, "local_online");
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(PacketIds::PlayerList, pkt.data(), a, kDefaultSpec, &FreeTracker::freeFn),
            ports::LocalPlayerRemapStatus::Failed
        );
        EXPECT_EQ(readAt<int64_t>(e, a.playerListAddUniqueIdOff), kSourceUniqueId);
        EXPECT_EQ(readAt<UuidBytes>(e, a.playerListAddUuidOff), kSourceUuid);
    }
}

TEST(AndroidNativePacketRemapTest, SetPlayerListSkinsTrustedInPlaceCoversLegacyAndVariantLayouts) {
    // Legacy flat PlayerList layout: Add entries updated, null skin skipped, Remove skipped.
    {
        auto const                                a = makeLegacyAnchors();
        alignas(16) std::array<uint8_t, 0x80>     pkt{};
        alignas(16) std::array<uint8_t, 0x68 * 3> entries{};
        alignas(16) std::array<uint8_t, 0x200>    skin0{};
        alignas(16) std::array<uint8_t, 0x200>    skin2{};

        uint8_t* const e0 = entries.data() + 0 * a.playerListEntryStride;
        uint8_t* const e1 = entries.data() + 1 * a.playerListEntryStride;
        uint8_t* const e2 = entries.data() + 2 * a.playerListEntryStride;

        writeAt<uint8_t>(skin0.data(), a.serializedSkinTrustedOff, 1);
        writeAt<uint8_t>(skin0.data(), a.serializedSkinPrimaryUserOff, 1);
        writeAt<uint8_t>(skin2.data(), a.serializedSkinTrustedOff, 2);
        writeAt<uint8_t>(skin2.data(), a.serializedSkinPrimaryUserOff, 1);

        writeAt<uintptr_t>(e0, a.playerListAddSkinRefOff, reinterpret_cast<uintptr_t>(skin0.data()));
        writeAt<uintptr_t>(e1, a.playerListAddSkinRefOff, 0);
        writeAt<uintptr_t>(e2, a.playerListAddSkinRefOff, reinterpret_cast<uintptr_t>(skin2.data()));
        setVectorBounds(pkt.data(), a.playerListEntriesVecOff, entries.data(), 3, a.playerListEntryStride);

        // Remove action skips all entries and returns false.
        writeAt<uint8_t>(pkt.data(), a.playerListActionOff, 1);
        EXPECT_FALSE(setPlayerListSkinsTrustedInPlace(pkt.data(), a, true));
        EXPECT_EQ(readAt<uint8_t>(skin0.data(), a.serializedSkinTrustedOff), 1);
        EXPECT_EQ(readAt<uint8_t>(skin0.data(), a.serializedSkinPrimaryUserOff), 1);

        // Add action trusts skin0 and clears primaryUser on both skin0 and skin2.
        writeAt<uint8_t>(pkt.data(), a.playerListActionOff, 0);
        EXPECT_TRUE(setPlayerListSkinsTrustedInPlace(pkt.data(), a, true));
        EXPECT_EQ(readAt<uint8_t>(skin0.data(), a.serializedSkinTrustedOff), 2);
        EXPECT_EQ(readAt<uint8_t>(skin0.data(), a.serializedSkinPrimaryUserOff), 0);
        EXPECT_EQ(readAt<uint8_t>(skin2.data(), a.serializedSkinTrustedOff), 2);
        EXPECT_EQ(readAt<uint8_t>(skin2.data(), a.serializedSkinPrimaryUserOff), 0);

        // Re-running with trusted=true is idempotent and returns false.
        EXPECT_FALSE(setPlayerListSkinsTrustedInPlace(pkt.data(), a, true));

        // Setting trusted=false reverts trusted flag and second call is idempotent.
        EXPECT_TRUE(setPlayerListSkinsTrustedInPlace(pkt.data(), a, false));
        EXPECT_EQ(readAt<uint8_t>(skin0.data(), a.serializedSkinTrustedOff), 1);
        EXPECT_EQ(readAt<uint8_t>(skin2.data(), a.serializedSkinTrustedOff), 1);
        EXPECT_FALSE(setPlayerListSkinsTrustedInPlace(pkt.data(), a, false));
    }

    // Variant PlayerList layout: mixed Add/Remove and null skin pointer.
    {
        auto const                                a = makeVariantAnchors();
        alignas(16) std::array<uint8_t, 0x80>     pkt{};
        alignas(16) std::array<uint8_t, 0x88 * 3> entries{};
        alignas(16) std::array<uint8_t, 0x200>    skinAdd{};
        alignas(16) std::array<uint8_t, 0x200>    skinRemove{};

        uint8_t* const e0 = entries.data() + 0 * a.playerListEntryStride;
        uint8_t* const e1 = entries.data() + 1 * a.playerListEntryStride;
        uint8_t* const e2 = entries.data() + 2 * a.playerListEntryStride;

        writeAt<uint8_t>(skinAdd.data(), a.serializedSkinTrustedOff, 1);
        writeAt<uint8_t>(skinAdd.data(), a.serializedSkinPrimaryUserOff, 1);
        writeAt<uint8_t>(skinRemove.data(), a.serializedSkinTrustedOff, 1);
        writeAt<uint8_t>(skinRemove.data(), a.serializedSkinPrimaryUserOff, 1);

        writeAt<int32_t>(e0, a.playerListVariantTagOff, a.playerListVariantAddTag);
        writeAt<uintptr_t>(e0, a.playerListAddSkinRefOff, reinterpret_cast<uintptr_t>(skinAdd.data()));
        writeAt<int32_t>(e1, a.playerListVariantTagOff, a.playerListVariantAddTag);
        writeAt<uintptr_t>(e1, a.playerListAddSkinRefOff, 0);
        writeAt<int32_t>(e2, a.playerListVariantTagOff, a.playerListVariantRemoveTag);
        writeAt<uintptr_t>(e2, a.playerListAddSkinRefOff, reinterpret_cast<uintptr_t>(skinRemove.data()));
        setVectorBounds(pkt.data(), a.playerListEntriesVecOff, entries.data(), 3, a.playerListEntryStride);

        EXPECT_TRUE(setPlayerListSkinsTrustedInPlace(pkt.data(), a, true));
        EXPECT_EQ(readAt<uint8_t>(skinAdd.data(), a.serializedSkinTrustedOff), 2);
        EXPECT_EQ(readAt<uint8_t>(skinAdd.data(), a.serializedSkinPrimaryUserOff), 0);
        EXPECT_EQ(readAt<uint8_t>(skinRemove.data(), a.serializedSkinTrustedOff), 1);
        EXPECT_EQ(readAt<uint8_t>(skinRemove.data(), a.serializedSkinPrimaryUserOff), 1);
        EXPECT_FALSE(setPlayerListSkinsTrustedInPlace(pkt.data(), a, true));

        // Null packet, missing anchors, and invalid vector bounds return false.
        EXPECT_FALSE(setPlayerListSkinsTrustedInPlace(nullptr, a, true));
        auto missingRef                    = a;
        missingRef.playerListAddSkinRefOff = -1;
        EXPECT_FALSE(setPlayerListSkinsTrustedInPlace(pkt.data(), missingRef, true));
        auto missingTrusted                     = a;
        missingTrusted.serializedSkinTrustedOff = -1;
        EXPECT_FALSE(setPlayerListSkinsTrustedInPlace(pkt.data(), missingTrusted, true));
        auto const begin = reinterpret_cast<uintptr_t>(entries.data());
        writeAt(pkt.data(), a.playerListEntriesVecOff, std::array<uintptr_t, 3>{begin + 8, begin, begin + 8});
        EXPECT_FALSE(setPlayerListSkinsTrustedInPlace(pkt.data(), a, true));
    }
}

TEST(AndroidNativePacketRemapTest, StartGameAndUpdateTradeInPlaceRemapAndStatus) {
    for (auto const& a : {makeLegacyAnchors(), makeVariantAnchors()}) {
        // StartGame: uniqueId, runtimeId, both, neither, SourceUnresolved, missing layout
        alignas(16) std::array<uint8_t, 0x80> sgPkt{};
        writeAt<int64_t>(sgPkt.data(), a.startGameEntityIdOff, kSourceUniqueId);
        writeAt<uint64_t>(sgPkt.data(), a.startGameRuntimeIdOff, kSourceRuntimeId);
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(PacketIds::StartGame, sgPkt.data(), a, kDefaultSpec, nullptr),
            ports::LocalPlayerRemapStatus::Remapped
        );
        EXPECT_EQ(readAt<int64_t>(sgPkt.data(), a.startGameEntityIdOff), kTargetUniqueId);
        EXPECT_EQ(readAt<uint64_t>(sgPkt.data(), a.startGameRuntimeIdOff), kTargetRuntimeId);
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(PacketIds::StartGame, sgPkt.data(), a, kDefaultSpec, nullptr),
            ports::LocalPlayerRemapStatus::NotMatched
        );

        ports::LocalPlayerRemapSpec const uuidOnly{.sourceUuid = kSourceUuid, .targetUuid = kTargetUuid};
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(PacketIds::StartGame, sgPkt.data(), a, uuidOnly, nullptr),
            ports::LocalPlayerRemapStatus::SourceUnresolved
        );

        auto brokenSg                 = a;
        brokenSg.startGameEntityIdOff = -1;
        EXPECT_FALSE(hasRemapLayout(PacketIds::StartGame, brokenSg));
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(PacketIds::StartGame, sgPkt.data(), brokenSg, kDefaultSpec, nullptr),
            ports::LocalPlayerRemapStatus::Failed
        );

        // UpdateTrade: entityUniqueId, lastTradingPlayer, both, neither, SourceUnresolved, missing layout
        alignas(16) std::array<uint8_t, 0x80> tradePkt{};
        writeAt<int64_t>(tradePkt.data(), a.updateTradeEntityIdOff, kOtherUniqueId);
        writeAt<int64_t>(tradePkt.data(), a.updateTradeLastPlayerOff, kSourceUniqueId);
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(PacketIds::UpdateTrade, tradePkt.data(), a, kDefaultSpec, nullptr),
            ports::LocalPlayerRemapStatus::Remapped
        );
        EXPECT_EQ(readAt<int64_t>(tradePkt.data(), a.updateTradeEntityIdOff), kOtherUniqueId);
        EXPECT_EQ(readAt<int64_t>(tradePkt.data(), a.updateTradeLastPlayerOff), kTargetUniqueId);
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(PacketIds::UpdateTrade, tradePkt.data(), a, kDefaultSpec, nullptr),
            ports::LocalPlayerRemapStatus::NotMatched
        );

        writeAt<int64_t>(tradePkt.data(), a.updateTradeEntityIdOff, kSourceUniqueId);
        writeAt<int64_t>(tradePkt.data(), a.updateTradeLastPlayerOff, kOtherUniqueId);
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(PacketIds::UpdateTrade, tradePkt.data(), a, kDefaultSpec, nullptr),
            ports::LocalPlayerRemapStatus::Remapped
        );
        EXPECT_EQ(readAt<int64_t>(tradePkt.data(), a.updateTradeEntityIdOff), kTargetUniqueId);
        EXPECT_EQ(readAt<int64_t>(tradePkt.data(), a.updateTradeLastPlayerOff), kOtherUniqueId);

        ports::LocalPlayerRemapSpec const runtimeOnly{
            .sourceRuntimeId = kSourceRuntimeId,
            .targetRuntimeId = kTargetRuntimeId,
        };
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(PacketIds::UpdateTrade, tradePkt.data(), a, runtimeOnly, nullptr),
            ports::LocalPlayerRemapStatus::SourceUnresolved
        );

        auto brokenTrade                     = a;
        brokenTrade.updateTradeLastPlayerOff = -1;
        EXPECT_FALSE(hasRemapLayout(PacketIds::UpdateTrade, brokenTrade));
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(PacketIds::UpdateTrade, tradePkt.data(), brokenTrade, kDefaultSpec, nullptr),
            ports::LocalPlayerRemapStatus::Failed
        );

        // Non-remap packet ID returns NotApplicable
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(PacketIds::SetTime, sgPkt.data(), a, kDefaultSpec, nullptr),
            ports::LocalPlayerRemapStatus::NotApplicable
        );
    }
}

TEST(AndroidNativePacketRemapTest, UnknownPlayerListTagAndSkinTrustStatus) {
    for (auto const& a : {makeLegacyAnchors(), makeVariantAnchors()}) {
        // PlayerSkin trust status: Changed -> Unchanged -> Invalid
        alignas(16) std::array<uint8_t, 0x80>  skinPkt{};
        alignas(16) std::array<uint8_t, 0x200> skin{};
        writeAt<uint8_t>(skin.data(), a.serializedSkinTrustedOff, 1);
        writeAt<uint8_t>(skin.data(), a.serializedSkinPrimaryUserOff, 1);
        writeAt<uintptr_t>(skinPkt.data(), a.playerSkinRefOff, reinterpret_cast<uintptr_t>(skin.data()));

        EXPECT_EQ(setPlayerSkinTrustedInPlaceStatus(skinPkt.data(), a, true), ports::PacketTransformStatus::Changed);
        EXPECT_EQ(setPlayerSkinTrustedInPlaceStatus(skinPkt.data(), a, true), ports::PacketTransformStatus::Unchanged);
        EXPECT_EQ(setPlayerSkinTrustedInPlaceStatus(nullptr, a, true), ports::PacketTransformStatus::Invalid);

        // PlayerList unknown action / variant tag -> Failed (remap) and Invalid (skin trust)
        alignas(16) std::array<uint8_t, 0x80> plPkt{};
        alignas(16) std::array<uint8_t, 0x90> entry{};
        setVectorBounds(plPkt.data(), a.playerListEntriesVecOff, entry.data(), 1, a.playerListEntryStride);
        if (a.playerListIsVariantLayout) {
            writeAt<int32_t>(entry.data(), a.playerListVariantTagOff, 99);
        } else {
            writeAt<uint8_t>(plPkt.data(), a.playerListActionOff, 2);
        }
        EXPECT_EQ(
            remapNativePacketInPlaceStatus(PacketIds::PlayerList, plPkt.data(), a, kDefaultSpec, &FreeTracker::freeFn),
            ports::LocalPlayerRemapStatus::Failed
        );
        EXPECT_EQ(setPlayerListSkinsTrustedInPlaceStatus(plPkt.data(), a, true), ports::PacketTransformStatus::Invalid);

        // Valid PlayerList skin trust status: Changed -> Unchanged -> Invalid (null)
        writeAt<uint8_t>(skin.data(), a.serializedSkinTrustedOff, 1);
        writeAt<uint8_t>(skin.data(), a.serializedSkinPrimaryUserOff, 1);
        writeAt<uintptr_t>(entry.data(), a.playerListAddSkinRefOff, reinterpret_cast<uintptr_t>(skin.data()));
        if (a.playerListIsVariantLayout) {
            writeAt<int32_t>(entry.data(), a.playerListVariantTagOff, a.playerListVariantAddTag);
        } else {
            writeAt<uint8_t>(plPkt.data(), a.playerListActionOff, 0);
        }
        EXPECT_EQ(setPlayerListSkinsTrustedInPlaceStatus(plPkt.data(), a, true), ports::PacketTransformStatus::Changed);
        EXPECT_EQ(
            setPlayerListSkinsTrustedInPlaceStatus(plPkt.data(), a, true),
            ports::PacketTransformStatus::Unchanged
        );
        EXPECT_EQ(setPlayerListSkinsTrustedInPlaceStatus(nullptr, a, true), ports::PacketTransformStatus::Invalid);
    }
}

TEST(AndroidNativePacketRemapTest, NonZeroSerializationModeReturnsUnsupportedWithoutDowngrade) {
    testing::FakePacketCodec   fakeCodec;
    ports::IPacketCodec const& codec = fakeCodec;
    core::format::ByteBuffer   removeBuf;
    removeBuf.writeVarInt64(kSourceUniqueId);

    core::format::ByteBuffer skinBuf;
    skinBuf.write(kSourceUuid.data(), kSourceUuid.size());
    skinBuf.writeByte(0u);
    skinBuf.writeString("skin_tail");

    core::format::ByteBuffer listBuf;
    listBuf.writeByte(0u);
    listBuf.writeUnsignedVarInt(1u);
    listBuf.write(kSourceUuid.data(), kSourceUuid.size());
    listBuf.writeVarInt64(kSourceUniqueId);
    listBuf.writeString("SourcePlayer");
    listBuf.writeByte(0u);

    // Baseline default/zero mode performs the expected remap and skin trust transforms.
    for (std::optional<uint32_t> const zeroMode : {std::optional<uint32_t>{}, std::optional<uint32_t>{0u}}) {
        EXPECT_EQ(
            codec.remapLocalPlayerPacket(PacketIds::RemoveActor, removeBuf.view(), kDefaultSpec, zeroMode).status,
            ports::LocalPlayerRemapStatus::Remapped
        );
        EXPECT_EQ(
            codec.setPlayerSkinTrusted(skinBuf.view(), true, zeroMode).status,
            ports::PacketTransformStatus::Changed
        );
        EXPECT_EQ(
            codec.setPlayerListSkinsTrusted(listBuf.view(), true, zeroMode).status,
            ports::PacketTransformStatus::Changed
        );
    }

    // Explicit non-zero serializationMode (1u, 2u) must fail closed as Unsupported without silent downgrade.
    for (uint32_t const nonZeroMode : {1u, 2u}) {
        auto const remapRemove =
            codec.remapLocalPlayerPacket(PacketIds::RemoveActor, removeBuf.view(), kDefaultSpec, nonZeroMode);
        EXPECT_EQ(remapRemove.status, ports::LocalPlayerRemapStatus::Unsupported);
        EXPECT_TRUE(remapRemove.payload.empty());

        auto const remapSkin =
            codec.remapLocalPlayerPacket(PacketIds::PlayerSkin, skinBuf.view(), kDefaultSpec, nonZeroMode);
        EXPECT_EQ(remapSkin.status, ports::LocalPlayerRemapStatus::Unsupported);
        EXPECT_TRUE(remapSkin.payload.empty());

        auto const remapList =
            codec.remapLocalPlayerPacket(PacketIds::PlayerList, listBuf.view(), kDefaultSpec, nonZeroMode);
        EXPECT_EQ(remapList.status, ports::LocalPlayerRemapStatus::Unsupported);
        EXPECT_TRUE(remapList.payload.empty());

        auto const skinTrust = codec.setPlayerSkinTrusted(skinBuf.view(), true, nonZeroMode);
        EXPECT_EQ(skinTrust.status, ports::PacketTransformStatus::Unsupported);
        EXPECT_TRUE(skinTrust.payload.empty());

        auto const listSkinTrust = codec.setPlayerListSkinsTrusted(listBuf.view(), true, nonZeroMode);
        EXPECT_EQ(listSkinTrust.status, ports::PacketTransformStatus::Unsupported);
        EXPECT_TRUE(listSkinTrust.payload.empty());
    }
}

} // namespace
} // namespace playback::platform::android
