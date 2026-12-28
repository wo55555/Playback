#include "playback/platform/android/runtime/AndroidNativePacketRemap.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/LocalPlayerRemap.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <optional>

namespace playback::platform::android {
namespace {
namespace ids       = core::protocol::PacketIds;
namespace recording = core::recording;
using UuidBytes     = std::array<uint8_t, 16>;
using RemapStatus   = core::protocol::LocalPlayerRemapStatus;

constexpr RemapStatus statusFromMatched(bool matched) noexcept {
    return matched ? RemapStatus::Remapped : RemapStatus::NotMatched;
}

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
bool remapField(uint8_t* base, int32_t off, core::protocol::LocalPlayerRemapSpec const& spec, Remap remap) noexcept {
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
    RemapStatus remapStatus(int32_t stride, Visit visit) const noexcept {
        if (!valid(stride)) return RemapStatus::Failed;
        bool matched    = false;
        bool unresolved = false;
        for (auto pos = begin; pos != end; pos += stride) {
            auto const st = visit(reinterpret_cast<uint8_t*>(pos));
            if (st == RemapStatus::Failed) return RemapStatus::Failed;
            if (st == RemapStatus::SourceUnresolved) unresolved = true;
            else if (st == RemapStatus::Remapped) matched = true;
        }
        if (unresolved) return RemapStatus::SourceUnresolved;
        return statusFromMatched(matched);
    }
};
static_assert(sizeof(Entries) == 24);

struct StringLayout {
    uint8_t* data;
    void*    allocation;
    bool     nonempty;

    void clear(McFreeFn freeFn) const noexcept {
        std::memset(data, 0, 24);
        if (allocation) freeFn(allocation);
    }
};

std::optional<StringLayout> inspectString(uint8_t* base, int32_t off, McFreeFn freeFn) noexcept {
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
    return StringLayout{s, old, len != 0};
}

// Distinguish an empty string from an invalid layout when scrubbing private fields.
std::optional<bool> clearString(uint8_t* base, int32_t off, McFreeFn freeFn) noexcept {
    auto layout = inspectString(base, off, freeFn);
    if (!layout) return {};
    layout->clear(freeFn);
    return layout->nonempty;
}

RemapStatus remapList(
    uint8_t*                           p,
    AndroidPacketAnchors const&        a,
    core::protocol::LocalPlayerRemapSpec const& spec,
    McFreeFn                           freeFn
) noexcept {
    auto const stride  = a.playerListEntryStride;
    bool const variant = a.playerListIsVariantLayout;
    if (stride < 24 || a.playerListAddUniqueIdOff > stride - 8 || a.playerListAddUuidOff > stride - 16
        || a.playerListRemoveUuidOff > stride - 16 || a.playerListAddXuidOff > stride - 24
        || a.playerListAddPlatformOnlineIdOff > stride - 24
        || (variant
            && (a.playerListVariantTagOff > stride - 4 || a.playerListVariantAddTag == a.playerListVariantRemoveTag)))
        return RemapStatus::Failed;
    if (!variant && p[a.playerListActionOff] != 0 && p[a.playerListActionOff] != 1) return RemapStatus::Failed;
    return load<Entries>(p, a.playerListEntriesVecOff).remapStatus(stride, [&](uint8_t* e) {
        int tag = variant ? load<int32_t>(e, a.playerListVariantTagOff) : p[a.playerListActionOff];
        if (tag == (variant ? a.playerListVariantRemoveTag : 1)) {
            if (!spec.sourceUuid.has_value()) return RemapStatus::SourceUnresolved;
            return statusFromMatched(
                remapField<UuidBytes>(e, a.playerListRemoveUuidOff, spec, recording::remapUuidIfMatches)
            );
        }
        if (tag != (variant ? a.playerListVariantAddTag : 0)) return RemapStatus::Failed;
        auto id   = load<int64_t>(e, a.playerListAddUniqueIdOff);
        auto uuid = load<UuidBytes>(e, a.playerListAddUuidOff);
        if (!recording::matchesLocalPlayerIdentity(id, std::nullopt, uuid, spec)) return RemapStatus::NotMatched;
        if (!clearString(e, a.playerListAddXuidOff, freeFn)
            || !clearString(e, a.playerListAddPlatformOnlineIdOff, freeFn)) {
            return RemapStatus::Failed;
        }
        store(e, a.playerListAddUniqueIdOff, spec.targetUniqueId);
        store(e, a.playerListAddUuidOff, spec.targetUuid);
        return RemapStatus::Remapped;
    });
}

using Anchors = AndroidPacketAnchors;

struct Remap {
    uint8_t*                           p;
    Anchors const&                     a;
    core::protocol::LocalPlayerRemapSpec const& spec;
    McFreeFn                           freeFn;

    bool runtimeBool(uint8_t* base, int32_t off) const noexcept {
        return remapField<uint64_t>(base, off, spec, recording::remapRuntimeIdIfMatches);
    }
    bool uniqueBool(uint8_t* base, int32_t off) const noexcept {
        return remapField<int64_t>(base, off, spec, recording::remapUniqueIdIfMatches);
    }
    RemapStatus runtime(uint8_t* base, int32_t off) const noexcept { return statusFromMatched(runtimeBool(base, off)); }
    RemapStatus unique(uint8_t* base, int32_t off) const noexcept { return statusFromMatched(uniqueBool(base, off)); }
    RemapStatus link(uint8_t* e) const noexcept {
        bool matched  = uniqueBool(e, a.actorLinkAOff);
        matched      |= uniqueBool(e, a.actorLinkBOff);
        return statusFromMatched(matched);
    }
    RemapStatus startGame() const noexcept {
        bool matched  = uniqueBool(p, a.startGameEntityIdOff);
        matched      |= runtimeBool(p, a.startGameRuntimeIdOff);
        return statusFromMatched(matched);
    }
    RemapStatus addPlayer() const noexcept {
        auto links       = load<Entries>(p, a.addPlayerLinksVecOff);
        auto linksStatus = links.remapStatus(a.actorLinkStride, [this](uint8_t* e) { return link(e); });
        if (linksStatus == RemapStatus::Failed) return RemapStatus::Failed;
        auto id      = load<int64_t>(p, a.addPlayerTargetUniqueIdOff);
        auto runtime = load<uint64_t>(p, a.addPlayerRuntimeIdOff);
        auto uuid    = load<UuidBytes>(p, a.addPlayerUuidOff);
        if (!recording::matchesLocalPlayerIdentity(id, runtime, uuid, spec)) return linksStatus;
        if (!clearString(p, a.addPlayerPlatformOnlineIdOff, freeFn) || !clearString(p, a.addPlayerDeviceIdOff, freeFn))
            return RemapStatus::Failed;
        store(p, a.addPlayerTargetUniqueIdOff, spec.targetUniqueId);
        store(p, a.addPlayerRuntimeIdOff, spec.targetRuntimeId);
        store(p, a.addPlayerUuidOff, spec.targetUuid);
        return RemapStatus::Remapped;
    }
    RemapStatus addActor() const noexcept {
        auto links = load<Entries>(p, a.addActorLinksVecOff);
        return links.remapStatus(a.actorLinkStride, [this](uint8_t* e) { return link(e); });
    }
    RemapStatus removeActor() const noexcept { return unique(p, a.removeActorEntityIdOff); }
    RemapStatus playerAction() const noexcept { return runtime(p, a.playerActionRuntimeIdOff); }
    RemapStatus setActorLink() const noexcept { return link(p + a.setActorLinkOff); }
    RemapStatus playerList() const noexcept { return remapList(p, a, spec, freeFn); }
    RemapStatus updateTrade() const noexcept {
        bool matched  = uniqueBool(p, a.updateTradeEntityIdOff);
        matched      |= uniqueBool(p, a.updateTradeLastPlayerOff);
        return statusFromMatched(matched);
    }
    RemapStatus playerSkin() const noexcept {
        return statusFromMatched(remapField<UuidBytes>(p, a.playerSkinUuidOff, spec, recording::remapUuidIfMatches));
    }
    RemapStatus setScore() const noexcept {
        bool variant = a.setScoreIsVariantLayout;
        if (!variant) {
            if (a.setScoreIdentityTypeOff >= a.setScoreEntryStride) return RemapStatus::Failed;
            if (p[a.setScoreTypeOff] != 0) return RemapStatus::NotMatched;
        }
        auto scores = load<Entries>(p, a.setScoreEntriesVecOff);
        return scores.remapStatus(a.setScoreEntryStride, [&](uint8_t* e) {
            int tag = variant ? load<int32_t>(e, a.setScoreVariantTagOff) : e[a.setScoreIdentityTypeOff];
            if (tag == (variant ? a.setScoreVariantPlayerTag : 1)) return unique(e, a.setScorePlayerIdOff);
            if (tag == (variant ? a.setScoreVariantEntityTag : 2)) return unique(e, a.setScoreEntityIdOff);
            return RemapStatus::NotMatched;
        });
    }
    RemapStatus setScoreboardIdentity() const noexcept {
        if (p[a.setScoreboardIdentityTypeOff] != 0) return RemapStatus::NotMatched;
        auto identities = load<Entries>(p, a.setScoreboardIdentityEntriesVecOff);
        return identities.remapStatus(a.setScoreboardIdentityEntryStride, [&](uint8_t* e) {
            if (a.setScoreboardIdentityHasOptionalPlayerId && !e[a.setScoreboardIdentityPlayerIdHasValOff])
                return RemapStatus::NotMatched;
            return unique(e, a.setScoreboardIdentityPlayerIdOff);
        });
    }
    RemapStatus takeItemActor() const noexcept {
        bool matched  = runtimeBool(p, a.takeItemActorItemIdOff);
        matched      |= runtimeBool(p, a.takeItemActorActorIdOff);
        return statusFromMatched(matched);
    }
    RemapStatus emote() const noexcept {
        auto id = load<uint64_t>(p, a.emoteRuntimeIdOff);
        if (!recording::remapRuntimeIdIfMatches(id, spec)) return RemapStatus::NotMatched;
        if (a.emoteXuidOff - a.emoteRuntimeIdOff < 8 || a.emotePlatformIdOff - a.emoteXuidOff < 24)
            return RemapStatus::Failed;
        auto xuid     = inspectString(p, a.emoteXuidOff, freeFn);
        auto platform = inspectString(p, a.emotePlatformIdOff, freeFn);
        if (!xuid || !platform || (xuid->allocation && xuid->allocation == platform->allocation))
            return RemapStatus::Failed;
        xuid->clear(freeFn);
        platform->clear(freeFn);
        store(p, a.emoteRuntimeIdOff, spec.targetRuntimeId);
        return RemapStatus::Remapped;
    }
    RemapStatus animateEntity() const noexcept {
        auto idsVec = load<Entries>(p, a.animateEntityRuntimeIdsVecOff);
        return idsVec.remapStatus(sizeof(uint64_t), [this](uint8_t* e) { return runtime(e, 0); });
    }
};

struct RemapEntry {
    uint16_t packetId;
    bool (*hasLayout)(Anchors const&) noexcept;
    RemapStatus (*remap)(Remap const&) noexcept;
};

template <bool (Anchors::*Layout)() const noexcept, RemapStatus (Remap::*Apply)() const noexcept>
constexpr RemapEntry packet(uint16_t id) noexcept {
    return {
        id,
        [](Anchors const& a) noexcept { return (a.*Layout)(); },
        [](Remap const& r) noexcept { return (r.*Apply)(); }
    };
}

template <int32_t Anchors::* Offset, auto Apply>
constexpr RemapEntry field(uint16_t id) noexcept {
    return {
        id,
        [](Anchors const& a) noexcept { return a.*Offset >= 0; },
        [](Remap const& r) noexcept { return (r.*Apply)(r.p, r.a.*Offset); }
    };
}

constexpr RemapEntry kRemapEntries[] = {
    packet<&Anchors::hasStartGameRemapLayout, &Remap::startGame>(ids::StartGame),
    packet<&Anchors::hasAddPlayerRemapLayout, &Remap::addPlayer>(ids::AddPlayer),
    packet<&Anchors::hasAddActorRemapLayout, &Remap::addActor>(ids::AddActor),
    packet<&Anchors::hasRemoveActorPacketLayout, &Remap::removeActor>(ids::RemoveActor),
    packet<&Anchors::hasTakeItemActorPacketLayout, &Remap::takeItemActor>(ids::TakeItemActor),
    field<&Anchors::actorEventRuntimeIdOff, &Remap::runtime>(ids::ActorEvent),
    field<&Anchors::mobEffectRuntimeIdOff, &Remap::runtime>(ids::MobEffect),
    field<&Anchors::updateAttributesRuntimeIdOff, &Remap::runtime>(ids::UpdateAttributes),
    field<&Anchors::mobEquipmentRuntimeIdOff, &Remap::runtime>(ids::PlayerEquipment),
    field<&Anchors::mobArmorEquipmentRuntimeIdOff, &Remap::runtime>(ids::MobArmorEquipment),
    packet<&Anchors::hasPlayerActionPacketLayout, &Remap::playerAction>(ids::PlayerAction),
    field<&Anchors::setActorDataRuntimeIdOff, &Remap::runtime>(ids::SetActorData),
    field<&Anchors::setActorMotionRuntimeIdOff, &Remap::runtime>(ids::SetActorMotion),
    packet<&Anchors::hasSetActorLinkPacketLayout, &Remap::setActorLink>(ids::SetActorLink),
    field<&Anchors::animateRuntimeIdOff, &Remap::runtime>(ids::Animate),
    field<&Anchors::respawnRuntimeIdOff, &Remap::runtime>(ids::Respawn),
    packet<&Anchors::hasPlayerListRemapLayout, &Remap::playerList>(ids::PlayerList),
    field<&Anchors::bossEventBossIdOff, &Remap::unique>(ids::BossEvent),
    packet<&Anchors::hasUpdateTradeRemapLayout, &Remap::updateTrade>(ids::UpdateTrade),
    packet<&Anchors::hasPlayerSkinPacketLayout, &Remap::playerSkin>(ids::PlayerSkin),
    packet<&Anchors::hasSetScorePacketLayout, &Remap::setScore>(ids::SetScore),
    packet<&Anchors::hasSetScoreboardIdentityPacketLayout, &Remap::setScoreboardIdentity>(ids::SetScoreboardIdentity),
    field<&Anchors::spawnParticleEffectActorIdOff, &Remap::unique>(ids::SpawnParticleEffect),
    field<&Anchors::levelSoundEventActorIdOff, &Remap::unique>(ids::LevelSoundEvent),
    packet<&Anchors::hasEmotePacketLayout, &Remap::emote>(ids::Emote),
    field<&Anchors::updatePlayerGameTypeTargetOff, &Remap::unique>(ids::UpdatePlayerGameType),
    field<&Anchors::emoteListRuntimeIdOff, &Remap::runtime>(ids::EmoteList),
    field<&Anchors::motionPredictionHintsRuntimeIdOff, &Remap::runtime>(ids::MotionPredictionHints),
    packet<&Anchors::hasAnimateEntityPacketLayout, &Remap::animateEntity>(ids::TriggerAnimation),
    field<&Anchors::updateAbilitiesTargetPlayerOff, &Remap::unique>(ids::UpdateAbilitiesPacket),
    field<&Anchors::movementEffectRuntimeIdOff, &Remap::runtime>(ids::MovementEffect),
    field<&Anchors::playerUpdateEntityOverridesIdOff, &Remap::unique>(ids::PlayerUpdateEntityOverridesPacket),
    field<&Anchors::playerLocationIdOff, &Remap::unique>(ids::PlayerLocation),
};

static_assert(std::size(kRemapEntries) == core::recording::kLocalPlayerRemapPackets.size());
static_assert(
    [] {
        for (std::size_t i = 0; i < std::size(kRemapEntries); ++i) {
            auto const& entry = kRemapEntries[i];
            if (!entry.hasLayout || !entry.remap
                || entry.packetId != core::recording::kLocalPlayerRemapPackets[i].packetId)
                return false;
            if (i && kRemapEntries[i - 1].packetId >= entry.packetId) return false;
        }
        return true;
    }(),
    "Android remap handlers must match every policy in ascending packet ID order"
);

RemapEntry const* findEntry(uint16_t packetId) noexcept {
    auto it = std::lower_bound(
        std::begin(kRemapEntries),
        std::end(kRemapEntries),
        packetId,
        [](RemapEntry const& entry, uint16_t id) { return entry.packetId < id; }
    );
    return it != std::end(kRemapEntries) && it->packetId == packetId ? it : nullptr;
}
} // namespace

bool clearMcLibcxxString(uint8_t* base, int32_t off, McFreeFn freeFn) noexcept {
    return clearString(base, off, freeFn).value_or(false);
}

bool hasRemapLayout(uint16_t packetId, AndroidPacketAnchors const& anchors) noexcept {
    auto entry = findEntry(packetId);
    return entry && entry->hasLayout(anchors);
}

core::protocol::LocalPlayerRemapStatus remapNativePacketInPlaceStatus(
    uint16_t                           packetId,
    uint8_t*                           packetBase,
    AndroidPacketAnchors const&        anchors,
    core::protocol::LocalPlayerRemapSpec const& spec,
    McFreeFn                           freeFn
) noexcept {
    auto const pre = recording::classifyLocalPlayerRemapPrecondition(packetId, spec);
    if (pre == RemapStatus::NotApplicable) return RemapStatus::NotApplicable;
    auto entry = findEntry(packetId);
    if (!packetBase || !entry || !entry->hasLayout(anchors)) return RemapStatus::Failed;
    if (pre == RemapStatus::SourceUnresolved) return RemapStatus::SourceUnresolved;
    return entry->remap({packetBase, anchors, spec, freeFn});
}

bool remapNativePacketInPlace(
    uint16_t                           packetId,
    uint8_t*                           packetBase,
    AndroidPacketAnchors const&        anchors,
    core::protocol::LocalPlayerRemapSpec const& spec,
    McFreeFn                           freeFn
) noexcept {
    return remapNativePacketInPlaceStatus(packetId, packetBase, anchors, spec, freeFn) == RemapStatus::Remapped;
}

namespace {
core::protocol::PacketTransformStatus
trustSkinRefInPlaceStatus(uint8_t* holder, int32_t refOff, AndroidPacketAnchors const& a, bool trusted) noexcept {
    if (!holder || refOff < 0 || a.serializedSkinTrustedOff < 0 || a.serializedSkinPrimaryUserOff < 0) {
        return core::protocol::PacketTransformStatus::Invalid;
    }
    auto skin = reinterpret_cast<uint8_t*>(load<uintptr_t>(holder, refOff));
    if (!skin) return core::protocol::PacketTransformStatus::Invalid;
    uint8_t const target  = trusted ? 2u : 1u;
    auto&         flag    = skin[a.serializedSkinTrustedOff];
    auto&         primary = skin[a.serializedSkinPrimaryUserOff];
    if (flag == target && !(trusted && primary != 0)) return core::protocol::PacketTransformStatus::Unchanged;
    flag = target;
    if (trusted) primary = 0;
    return core::protocol::PacketTransformStatus::Changed;
}
} // namespace

core::protocol::PacketTransformStatus
setPlayerSkinTrustedInPlaceStatus(uint8_t* p, AndroidPacketAnchors const& a, bool trusted) noexcept {
    if (!p || !a.hasPlayerSkinPacketLayout()) return core::protocol::PacketTransformStatus::Invalid;
    return trustSkinRefInPlaceStatus(p, a.playerSkinRefOff, a, trusted);
}

bool validatePlayerListLayoutInPlace(uint8_t const* p, AndroidPacketAnchors const& a) noexcept {
    if (!p || !a.hasPlayerListPacketLayout()) return false;
    auto const stride  = a.playerListEntryStride;
    bool const variant = a.playerListIsVariantLayout;
    if (stride <= 0) return false;
    if (variant
        && (a.playerListVariantTagOff > stride - 4 || a.playerListVariantAddTag == a.playerListVariantRemoveTag)) {
        return false;
    }
    if (!variant && p[a.playerListActionOff] != 0 && p[a.playerListActionOff] != 1) {
        return false;
    }
    auto const entries = load<Entries>(p, a.playerListEntriesVecOff);
    if (!entries.valid(stride)) return false;
    for (auto pos = entries.begin; pos != entries.end; pos += stride) {
        auto const* e   = reinterpret_cast<uint8_t const*>(pos);
        int const   tag = variant ? load<int32_t>(e, a.playerListVariantTagOff) : p[a.playerListActionOff];
        if (tag == (variant ? a.playerListVariantRemoveTag : 1)) continue;
        if (tag != (variant ? a.playerListVariantAddTag : 0)) return false;
    }
    return true;
}

core::protocol::PacketTransformStatus
setPlayerListSkinsTrustedInPlaceStatus(uint8_t* p, AndroidPacketAnchors const& a, bool trusted) noexcept {
    if (!a.hasPlayerListSkinLayout() || !validatePlayerListLayoutInPlace(p, a)) {
        return core::protocol::PacketTransformStatus::Invalid;
    }
    auto const stride  = a.playerListEntryStride;
    bool const variant = a.playerListIsVariantLayout;
    auto const entries = load<Entries>(p, a.playerListEntriesVecOff);
    bool       changed = false;
    for (auto pos = entries.begin; pos != entries.end; pos += stride) {
        auto* e   = reinterpret_cast<uint8_t*>(pos);
        int   tag = variant ? load<int32_t>(e, a.playerListVariantTagOff) : p[a.playerListActionOff];
        if (tag == (variant ? a.playerListVariantRemoveTag : 1)) continue;
        if (load<uintptr_t>(e, a.playerListAddSkinRefOff) == 0) continue;
        auto const st = trustSkinRefInPlaceStatus(e, a.playerListAddSkinRefOff, a, trusted);
        if (st == core::protocol::PacketTransformStatus::Invalid) return core::protocol::PacketTransformStatus::Invalid;
        if (st == core::protocol::PacketTransformStatus::Changed) changed = true;
    }
    return changed ? core::protocol::PacketTransformStatus::Changed : core::protocol::PacketTransformStatus::Unchanged;
}

bool setPlayerSkinTrustedInPlace(uint8_t* p, AndroidPacketAnchors const& a, bool trusted) noexcept {
    return setPlayerSkinTrustedInPlaceStatus(p, a, trusted) == core::protocol::PacketTransformStatus::Changed;
}

bool setPlayerListSkinsTrustedInPlace(uint8_t* p, AndroidPacketAnchors const& a, bool trusted) noexcept {
    return setPlayerListSkinsTrustedInPlaceStatus(p, a, trusted) == core::protocol::PacketTransformStatus::Changed;
}

} // namespace playback::platform::android
