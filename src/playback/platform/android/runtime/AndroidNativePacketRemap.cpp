#include "playback/platform/android/runtime/AndroidNativePacketRemap.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/LocalPlayerRemap.h"

#include <array>
#include <cstring>
#include <optional>

namespace playback::platform::android {
namespace {
namespace ids       = core::protocol::PacketIds;
namespace recording = core::recording;
using UuidBytes     = std::array<uint8_t, 16>;

template <class T>
T load(uint8_t const* base, int32_t off) noexcept {
    T value;
    std::memcpy(&value, base + off, sizeof(T));
    return value;
}

template <class T>
void store(uint8_t* base, int32_t off, T const& value) noexcept {
    std::memcpy(base + off, &value, sizeof(T));
}

template <class T, class Remap>
bool remapField(uint8_t* base, int32_t off, ports::LocalPlayerRemapSpec const& spec, Remap remap) noexcept {
    auto value = load<T>(base, off);
    if (!remap(value, spec)) return false;
    store(base, off, value);
    return true;
}

struct Entries {
    uintptr_t begin, end, cap;

    bool valid(int32_t stride) const noexcept {
        return stride > 0 && (begin || !cap) && begin <= end && end <= cap && cap - begin <= PTRDIFF_MAX
            && (end - begin) % stride == 0 && (cap - begin) % stride == 0;
    }

    template <class Visit>
    bool remap(int32_t stride, Visit visit) const noexcept {
        if (!valid(stride)) return false;
        bool matched = false;
        for (auto pos = begin; pos != end; pos += stride) matched |= visit(reinterpret_cast<uint8_t*>(pos));
        return matched;
    }
};
static_assert(sizeof(Entries) == 24);

// Distinguish an empty string from an invalid layout when scrubbing private fields.
std::optional<bool> clearString(uint8_t* base, int32_t off, McFreeFn freeFn) noexcept {
    if (!base || off < 0) return {};
    auto     s   = base + off;
    uint64_t len = s[0] >> 1;
    void*    old = nullptr;
    if (s[0] & 1) {
        auto const cap = load<uint64_t>(s, 0) & ~uint64_t{1};
        len            = load<uint64_t>(s, 8);
        old            = load<void*>(s, 16);
        if (!freeFn || !old || len >= cap || len > 16 * 1024 * 1024) return {};
    } else if (len > 22) {
        return {};
    }
    std::memset(s, 0, 24);
    if (old) freeFn(old);
    return len != 0;
}

bool remapList(
    uint8_t*                           p,
    AndroidPacketAnchors const&        a,
    ports::LocalPlayerRemapSpec const& spec,
    McFreeFn                           freeFn
) noexcept {
    auto const stride  = a.playerListEntryStride;
    bool const variant = a.playerListIsVariantLayout;
    if (stride < 24 || a.playerListAddUniqueIdOff > stride - 8 || a.playerListAddUuidOff > stride - 16
        || a.playerListRemoveUuidOff > stride - 16 || a.playerListAddXuidOff > stride - 24
        || a.playerListAddPlatformOnlineIdOff > stride - 24
        || (variant
            && (a.playerListVariantTagOff > stride - 4 || a.playerListVariantAddTag == a.playerListVariantRemoveTag)))
        return false;
    bool valid   = true;
    bool matched = load<Entries>(p, a.playerListEntriesVecOff).remap(stride, [&](uint8_t* e) {
        int tag = variant ? load<int32_t>(e, a.playerListVariantTagOff) : p[a.playerListActionOff];
        if (tag == (variant ? a.playerListVariantRemoveTag : 1)) {
            return remapField<UuidBytes>(e, a.playerListRemoveUuidOff, spec, recording::remapUuidIfMatches);
        }
        if (tag != (variant ? a.playerListVariantAddTag : 0)) return false;
        auto id   = load<int64_t>(e, a.playerListAddUniqueIdOff);
        auto uuid = load<UuidBytes>(e, a.playerListAddUuidOff);
        if (!recording::matchesLocalPlayerIdentity(id, std::nullopt, uuid, spec)) return false;
        if (!clearString(e, a.playerListAddXuidOff, freeFn)
            || !clearString(e, a.playerListAddPlatformOnlineIdOff, freeFn)) {
            valid = false;
            return false;
        }
        store(e, a.playerListAddUniqueIdOff, spec.targetUniqueId);
        store(e, a.playerListAddUuidOff, spec.targetUuid);
        return true;
    });
    return valid && matched;
}
} // namespace

bool clearMcLibcxxString(uint8_t* base, int32_t off, McFreeFn freeFn) noexcept {
    return clearString(base, off, freeFn).value_or(false);
}

bool detail::hasCoreRemapLayout(uint16_t packetId, AndroidPacketAnchors const& a) noexcept {
    switch (packetId) {
    case ids::AddPlayer:
        return a.hasAddPlayerRemapLayout();
    case ids::AddActor:
        return a.hasAddActorRemapLayout();
    case ids::RemoveActor:
        return a.hasRemoveActorPacketLayout();
    case ids::PlayerAction:
        return a.hasPlayerActionPacketLayout();
    case ids::SetActorLink:
        return a.hasSetActorLinkPacketLayout();
    case ids::PlayerList:
        return a.hasPlayerListRemapLayout();
    case ids::PlayerSkin:
        return a.hasPlayerSkinPacketLayout();
    case ids::SetScore:
        return a.hasSetScorePacketLayout();
    case ids::SetScoreboardIdentity:
        return a.hasSetScoreboardIdentityPacketLayout();
    default:
        return false;
    }
}

bool remapCoreNativePacketInPlace(
    uint16_t                           packetId,
    uint8_t*                           p,
    AndroidPacketAnchors const&        a,
    ports::LocalPlayerRemapSpec const& spec,
    McFreeFn                           freeFn
) noexcept {
    if (!p || !detail::hasCoreRemapLayout(packetId, a)) return false;
    auto unique = [&](uint8_t* base, int32_t off) {
        return remapField<int64_t>(base, off, spec, recording::remapUniqueIdIfMatches);
    };
    auto link = [&](uint8_t* e) {
        bool matched  = unique(e, a.actorLinkAOff);
        matched      |= unique(e, a.actorLinkBOff);
        return matched;
    };
    switch (packetId) {
    case ids::AddPlayer: {
        auto links = load<Entries>(p, a.addPlayerLinksVecOff);
        if (!links.valid(a.actorLinkStride)) return false;
        bool linksMatched = links.remap(a.actorLinkStride, link);
        auto id           = load<int64_t>(p, a.addPlayerTargetUniqueIdOff);
        auto runtime      = load<uint64_t>(p, a.addPlayerRuntimeIdOff);
        auto uuid         = load<UuidBytes>(p, a.addPlayerUuidOff);
        if (!recording::matchesLocalPlayerIdentity(id, runtime, uuid, spec)) return linksMatched;
        if (!clearString(p, a.addPlayerPlatformOnlineIdOff, freeFn) || !clearString(p, a.addPlayerDeviceIdOff, freeFn))
            return false;
        store(p, a.addPlayerTargetUniqueIdOff, spec.targetUniqueId);
        store(p, a.addPlayerRuntimeIdOff, spec.targetRuntimeId);
        store(p, a.addPlayerUuidOff, spec.targetUuid);
        return true;
    }
    case ids::AddActor:
        return load<Entries>(p, a.addActorLinksVecOff).remap(a.actorLinkStride, link);
    case ids::RemoveActor:
        return unique(p, a.removeActorEntityIdOff);
    case ids::PlayerAction:
        return remapField<uint64_t>(p, a.playerActionRuntimeIdOff, spec, recording::remapRuntimeIdIfMatches);
    case ids::SetActorLink:
        return link(p + a.setActorLinkOff);
    case ids::PlayerList:
        return remapList(p, a, spec, freeFn);
    case ids::PlayerSkin:
        return remapField<UuidBytes>(p, a.playerSkinUuidOff, spec, recording::remapUuidIfMatches);
    case ids::SetScore: {
        bool variant = a.setScoreIsVariantLayout;
        if (!variant && (p[a.setScoreTypeOff] != 0 || a.setScoreIdentityTypeOff >= a.setScoreEntryStride)) return false;
        auto scores = load<Entries>(p, a.setScoreEntriesVecOff);
        return scores.remap(a.setScoreEntryStride, [&](uint8_t* e) {
            int tag = variant ? load<int32_t>(e, a.setScoreVariantTagOff) : e[a.setScoreIdentityTypeOff];
            if (tag == (variant ? a.setScoreVariantPlayerTag : 1)) return unique(e, a.setScorePlayerIdOff);
            if (tag == (variant ? a.setScoreVariantEntityTag : 2)) return unique(e, a.setScoreEntityIdOff);
            return false;
        });
    }
    case ids::SetScoreboardIdentity: {
        if (p[a.setScoreboardIdentityTypeOff] != 0) return false;
        auto identities = load<Entries>(p, a.setScoreboardIdentityEntriesVecOff);
        return identities.remap(a.setScoreboardIdentityEntryStride, [&](uint8_t* e) {
            if (a.setScoreboardIdentityHasOptionalPlayerId && !e[a.setScoreboardIdentityPlayerIdHasValOff])
                return false;
            return unique(e, a.setScoreboardIdentityPlayerIdOff);
        });
    }
    default:
        return false;
    }
}

bool setPlayerSkinTrustedInPlace(uint8_t* p, AndroidPacketAnchors const& a, bool trusted) noexcept {
    if (!p || !a.hasPlayerSkinPacketLayout()) return false;
    auto skin = reinterpret_cast<uint8_t*>(load<uintptr_t>(p, a.playerSkinRefOff));
    if (!skin) return false;
    uint8_t const target  = trusted ? 2u : 1u;
    auto&         flag    = skin[a.serializedSkinTrustedOff];
    auto&         primary = skin[a.serializedSkinPrimaryUserOff];
    if (flag == target && !(trusted && primary != 0)) return false;
    flag = target;
    if (trusted) primary = 0;
    return true;
}

} // namespace playback::platform::android
