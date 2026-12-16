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

using Anchors = AndroidPacketAnchors;

struct Remap {
    uint8_t*                           p;
    Anchors const&                     a;
    ports::LocalPlayerRemapSpec const& spec;
    McFreeFn                           freeFn;

    bool runtime(uint8_t* base, int32_t off) const noexcept {
        return remapField<uint64_t>(base, off, spec, recording::remapRuntimeIdIfMatches);
    }
    bool unique(uint8_t* base, int32_t off) const noexcept {
        return remapField<int64_t>(base, off, spec, recording::remapUniqueIdIfMatches);
    }
    bool link(uint8_t* e) const noexcept {
        bool matched  = unique(e, a.actorLinkAOff);
        matched      |= unique(e, a.actorLinkBOff);
        return matched;
    }
    bool addPlayer() const noexcept {
        auto links = load<Entries>(p, a.addPlayerLinksVecOff);
        if (!links.valid(a.actorLinkStride)) return false;
        bool linksMatched = links.remap(a.actorLinkStride, [this](uint8_t* e) { return link(e); });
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
    bool addActor() const noexcept {
        auto links = load<Entries>(p, a.addActorLinksVecOff);
        return links.remap(a.actorLinkStride, [this](uint8_t* e) { return link(e); });
    }
    bool removeActor() const noexcept { return unique(p, a.removeActorEntityIdOff); }
    bool playerAction() const noexcept { return runtime(p, a.playerActionRuntimeIdOff); }
    bool setActorLink() const noexcept { return link(p + a.setActorLinkOff); }
    bool playerList() const noexcept { return remapList(p, a, spec, freeFn); }
    bool playerSkin() const noexcept {
        return remapField<UuidBytes>(p, a.playerSkinUuidOff, spec, recording::remapUuidIfMatches);
    }
    bool setScore() const noexcept {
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
    bool setScoreboardIdentity() const noexcept {
        if (p[a.setScoreboardIdentityTypeOff] != 0) return false;
        auto identities = load<Entries>(p, a.setScoreboardIdentityEntriesVecOff);
        return identities.remap(a.setScoreboardIdentityEntryStride, [&](uint8_t* e) {
            if (a.setScoreboardIdentityHasOptionalPlayerId && !e[a.setScoreboardIdentityPlayerIdHasValOff])
                return false;
            return unique(e, a.setScoreboardIdentityPlayerIdOff);
        });
    }
    bool takeItemActor() const noexcept {
        bool matched  = runtime(p, a.takeItemActorItemIdOff);
        matched      |= runtime(p, a.takeItemActorActorIdOff);
        return matched;
    }
    bool emote() const noexcept {
        auto id = load<uint64_t>(p, a.emoteRuntimeIdOff);
        if (!recording::remapRuntimeIdIfMatches(id, spec)) return false;
        if (a.emoteXuidOff - a.emoteRuntimeIdOff < 8 || a.emotePlatformIdOff - a.emoteXuidOff < 24) return false;
        auto xuid     = inspectString(p, a.emoteXuidOff, freeFn);
        auto platform = inspectString(p, a.emotePlatformIdOff, freeFn);
        if (!xuid || !platform || (xuid->allocation && xuid->allocation == platform->allocation)) return false;
        xuid->clear(freeFn);
        platform->clear(freeFn);
        store(p, a.emoteRuntimeIdOff, spec.targetRuntimeId);
        return true;
    }
    bool animateEntity() const noexcept {
        auto idsVec = load<Entries>(p, a.animateEntityRuntimeIdsVecOff);
        return idsVec.remap(sizeof(uint64_t), [this](uint8_t* e) { return runtime(e, 0); });
    }
};

struct RemapEntry {
    uint16_t packetId;
    bool (*hasLayout)(Anchors const&) noexcept;
    bool (*remap)(Remap const&) noexcept;
};

template <bool (Anchors::*Layout)() const noexcept, bool (Remap::*Apply)() const noexcept>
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

bool remapNativePacketInPlace(
    uint16_t                           packetId,
    uint8_t*                           packetBase,
    AndroidPacketAnchors const&        anchors,
    ports::LocalPlayerRemapSpec const& spec,
    McFreeFn                           freeFn
) noexcept {
    auto entry = findEntry(packetId);
    return packetBase && entry && entry->hasLayout(anchors) && entry->remap({packetBase, anchors, spec, freeFn});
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
