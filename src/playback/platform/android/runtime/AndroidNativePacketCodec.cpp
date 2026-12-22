#include "playback/platform/android/runtime/AndroidNativePacketCodec.h"

#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/LocalPlayerRemap.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#include "playback/platform/android/runtime/AndroidNativePacketRemap.h"
#include "playback/utils/Log.h"

#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <type_traits>
#include <utility>

namespace playback::platform::android {
namespace {
using Runtime = AndroidGameRuntime;
using Pos     = std::array<int32_t, 3>;
using Offset  = core::protocol::SubChunkRequestOffset;
using Map     = std::array<int8_t, 256>;
static_assert(sizeof(Offset) == 3 && sizeof(void*) == 8);
constexpr size_t maxString = 16 * 1024 * 1024;
struct InvalidPacket {};

constexpr bool isUnsupportedSerializationMode(std::optional<uint32_t> mode) noexcept {
    return !core::protocol::isSupportedSerializationMode(mode);
}

// Top-level fields rely on the resolved packet layout. Vector elements additionally have a known extent.
struct View {
    uint8_t* base;
    int      extent = std::numeric_limits<int>::max();
    View     field(int off, int width = 1) const {
        if (!base || off < 0 || off > extent - width) throw InvalidPacket{};
        return {base + off, extent - off};
    }
    template <class T>
    T get(int off) const {
        static_assert(std::is_trivially_copyable_v<T>);
        T result;
        std::memcpy(&result, field(off, sizeof(T)).base, sizeof(T));
        return result;
    }
    template <class T>
    void put(int off, T value) const {
        static_assert(std::is_trivially_copyable_v<T>);
        std::memcpy(field(off, sizeof(T)).base, &value, sizeof(T));
    }
};

struct ScopedNativePacket : View {
    Runtime&                    rt = Runtime::instance();
    AndroidPacketAnchors const& a  = rt.anchors().packets;
    Runtime::RawSharedPtr       owner;
    explicit ScopedNativePacket(uint16_t id) : View{nullptr} {
        if (!rt.isPacketCodecReady() || !a.hasAllPacketLayouts()) throw InvalidPacket{};
        owner = rt.createNativePacket(id);
        base  = static_cast<uint8_t*>(owner.ptr);
        if (!base) {
            rt.releaseNativeSharedPtr(owner);
            throw InvalidPacket{};
        }
    }
    ScopedNativePacket(uint16_t id, std::string_view payload) : ScopedNativePacket(id) {
        if (!rt.readNativePacket(base, payload)) throw InvalidPacket{};
    }
    ScopedNativePacket(ScopedNativePacket const&)            = delete;
    ScopedNativePacket& operator=(ScopedNativePacket const&) = delete;
    ~ScopedNativePacket() { rt.releaseNativeSharedPtr(owner); }
    std::string write() const { return rt.writeNativePacket(base); }
};

void* allocate(size_t bytes) {
    auto fn = reinterpret_cast<void* (*)(size_t)>(Runtime::instance().mcNewFn());
    if (fn)
        if (auto ptr = fn(bytes)) return ptr;
    throw InvalidPacket{};
}

std::string_view readMcString(View v, int off) {
    auto s   = v.field(off, 24);
    auto tag = s.get<uint8_t>(0);
    if (!(tag & 1)) {
        if (tag > 44) throw InvalidPacket{};
        return {reinterpret_cast<char const*>(s.base + 1), size_t(tag >> 1)};
    }
    auto len = s.get<size_t>(8);
    auto ptr = s.get<char const*>(16);
    if (!ptr || len > maxString || len >= (s.get<size_t>(0) & ~size_t{1})) throw InvalidPacket{};
    return {ptr, len};
}

void assignMcString(View v, int off, std::string_view text) {
    auto s   = v.field(off, 24);
    auto len = text.size();
    if (len > maxString) throw InvalidPacket{};
    auto release = reinterpret_cast<void (*)(void*)>(Runtime::instance().mcDeleteFn());
    auto old     = (s.get<uint8_t>(0) & 1) ? s.get<void*>(16) : nullptr;
    if (old && !release) throw InvalidPacket{};
    if (len <= 22) {
        std::memset(s.base, 0, 24);
        s.base[0] = static_cast<uint8_t>(len << 1);
        if (len) std::memcpy(s.base + 1, text.data(), len);
    } else {
        auto cap = (len + 16) & ~size_t{15};
        auto ptr = static_cast<char*>(allocate(cap));
        std::memcpy(ptr, text.data(), len);
        ptr[len] = '\0';
        s.put(0, cap | 1ULL);
        s.put(8, len);
        s.put(16, ptr);
    }
    if (old) release(old);
}

struct Entries {
    uint8_t* begin;
    size_t   count;
    int      stride;
    View     operator[](size_t i) const { return {begin + i * stride, stride}; }
};
Entries readVecBounds(View v, int off, int stride) {
    auto [b, e, cap] = v.get<std::array<uintptr_t, 3>>(off);
    if (stride <= 0 || (!b && cap) || e < b || cap < e || (e - b) % stride || (cap - b) % stride
        || cap - b > PTRDIFF_MAX)
        throw InvalidPacket{};
    return {reinterpret_cast<uint8_t*>(b), (e - b) / stride, stride};
}
Entries allocZeroVec(View v, int off, int stride, size_t count) {
    if (readVecBounds(v, off, stride).begin || count > size_t(PTRDIFF_MAX) / stride) throw InvalidPacket{};
    if (!count) return {nullptr, 0, stride};
    auto bytes = count * stride;
    auto b     = static_cast<uint8_t*>(allocate(bytes));
    std::memset(b, 0, bytes);
    v.put(off, std::array<uint8_t*, 3>{b, b + bytes, b + bytes});
    return {b, count, stride};
}

bool asciiEqual(std::string_view lhs, std::string_view rhs) {
    auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; };
    if (lhs.size() != rhs.size()) return false;
    for (size_t i = 0; i < lhs.size(); ++i)
        if (lower(lhs[i]) != lower(rhs[i])) return false;
    return true;
}
bool isRemove(ScopedNativePacket const& p, View entry) {
    auto& a       = p.a;
    bool  variant = a.playerListIsVariantLayout;
    int   tag     = variant ? entry.get<int32_t>(a.playerListVariantTagOff) : p.get<uint8_t>(a.playerListActionOff);
    if (tag == (variant ? a.playerListVariantAddTag : 0)) return false;
    if (tag == (variant ? a.playerListVariantRemoveTag : 1)) return true;
    throw InvalidPacket{};
}
int8_t rotationByte(float degrees) {
    if (!std::isfinite(degrees)) return 0;
    return static_cast<int8_t>(static_cast<int>(std::floor(std::fmod(degrees, 360.0f) * 256.0f / 360.0f)));
}
core::protocol::SubChunkCoord absoluteCoord(int32_t dim, Pos c, Offset o) {
    return {dim, int32_t(int64_t(c[0]) + o.dx), int32_t(int64_t(c[1]) + o.dy), int32_t(int64_t(c[2]) + o.dz)};
}
Entries initSubChunks(ScopedNativePacket& p, int32_t dim, Pos center, size_t count) {
    auto& a = p.a;
    p.put<uint8_t>(a.subChunkCacheEnabledOff, 0);
    p.put(a.subChunkDimOff, dim);
    p.put(a.subChunkCenterPosOff, center);
    return allocZeroVec(p, a.subChunkDataVecOff, a.subChunkEntryStride, count);
}
void writeEntry(AndroidPacketAnchors const& a, View e, Offset off, core::protocol::SubChunkEntryData const& d) {
    e.put(a.subChunkEntryPosOff, off);
    e.put(a.subChunkEntryResultOff, d.result);
    e.put(a.subChunkEntryHmTypeOff, d.heightMapType);
    e.put(a.subChunkEntryRhmTypeOff, d.renderHeightMapType);
    if (d.heightMapData) e.put(a.subChunkEntryHmDataOff, *d.heightMapData);
    if (d.renderHeightMapData) e.put(a.subChunkEntryRhmDataOff, *d.renderHeightMapData);
    if (d.blobId) e.put(a.subChunkEntryBlobIdOff, *d.blobId);
    if (a.subChunkIsCerealLayout) {
        e.put<uint8_t>(a.subChunkEntryDataEngagedOff, d.serializedSubChunk.has_value());
        e.put<uint8_t>(a.subChunkEntryHmEngagedOff, d.heightMapData.has_value());
        e.put<uint8_t>(a.subChunkEntryRhmEngagedOff, d.renderHeightMapData.has_value());
        e.put<uint8_t>(a.subChunkEntryBlobEngagedOff, d.blobId.has_value());
    }
    if (d.serializedSubChunk) assignMcString(e, a.subChunkEntryDataStrOff, *d.serializedSubChunk);
}
} // namespace

std::optional<core::protocol::StartGameIdentity>
AndroidNativePacketCodec::parseStartGameIdentity(std::string_view payload) const noexcept try {
    ScopedNativePacket p(11, payload);
    auto&              a = p.a;
    auto [x, y, z]       = p.get<std::array<float, 3>>(a.startGamePosOff);
    auto [pitch, yaw]    = p.get<std::array<float, 2>>(a.startGameRotOff);
    return core::protocol::StartGameIdentity{
        p.get<int64_t>(a.startGameEntityIdOff),
        p.get<uint64_t>(a.startGameRuntimeIdOff),
        p.get<int32_t>(a.startGamePlayerGameTypeOff),
        x,
        y,
        z,
        pitch,
        yaw
    };
} catch (...) {
    return {};
}

bool AndroidNativePacketCodec::parseStartGameEnvironment(
    std::string_view                            payload,
    core::protocol::StartGameEnvironmentValues& out
) const noexcept try {
    ScopedNativePacket p(11, payload);
    auto&              a        = p.a;
    auto               settings = p.field(a.startGameSettingsOff);
    auto rules = readVecBounds(settings.field(a.levelSettingsGameRulesOff), a.gameRulesVecOff, a.gameRuleStride);
    core::protocol::StartGameEnvironmentValues values;
    // DaylightCycle::AlwaysDay (1) || LockTime (2), matching Win64. Stop-time is only the unresolved-offset fallback.
    if (a.levelSettingsDaylightCycleOff >= 0) {
        auto const cycle      = settings.get<uint8_t>(a.levelSettingsDaylightCycleOff);
        values.daylightLocked = cycle == 1 || cycle == 2;
    } else {
        values.daylightLocked = settings.get<int32_t>(a.levelSettingsDayCycleStopTimeOff) != -1;
    }
    if (values.daylightLocked) values.gameRuleDoDaylightCycle = out.gameRuleDoDaylightCycle;
    values.rainLevel      = settings.get<float>(a.levelSettingsRainLevelOff);
    values.lightningLevel = settings.get<float>(a.levelSettingsLightningLevelOff);
    if (a.levelSettingsSeedOff >= 0) values.randomSeed = settings.get<int64_t>(a.levelSettingsSeedOff);
    for (size_t i = 0; i < rules.count; ++i) {
        auto r = rules[i];
        if (!r.get<uint8_t>(a.gameRuleEnabledOff) || r.get<uint8_t>(a.gameRuleTypeOff) != 1) continue;
        auto name  = readMcString(r, a.gameRuleNameOff);
        bool value = r.get<uint8_t>(a.gameRuleValueOff) != 0;
        if (!values.daylightLocked && asciiEqual(name, "doDayLightCycle")) values.gameRuleDoDaylightCycle = value;
        if (asciiEqual(name, "doWeatherCycle")) values.gameRuleDoWeatherCycle = value;
    }
    out = values;
    return true;
} catch (...) {
    return false;
}

std::optional<core::protocol::AddPlayerHeader>
AndroidNativePacketCodec::parseAddPlayerHeader(std::string_view payload) const noexcept try {
    ScopedNativePacket p(12, payload);
    auto&              a = p.a;
    auto [x, y, z]       = p.get<std::array<float, 3>>(a.addPlayerPosOff);
    auto [pitch, yaw]    = p.get<std::array<float, 2>>(a.addPlayerRotOff);
    return core::protocol::AddPlayerHeader{
        p.get<Uuid>(a.addPlayerUuidOff),
        std::string(readMcString(p, a.addPlayerNameOff)),
        p.get<uint64_t>(a.addPlayerRuntimeIdOff),
        x,
        y,
        z,
        pitch,
        yaw,
        p.get<float>(a.addPlayerHeadYawOff)
    };
} catch (...) {
    return {};
}

std::string AndroidNativePacketCodec::encodeMinimalAddPlayer(core::protocol::MinimalAddPlayerSpec const& s) const try {
    ScopedNativePacket p(12);
    auto&              a = p.a;
    p.put(a.addPlayerUuidOff, s.uuid);
    assignMcString(p, a.addPlayerNameOff, s.name);
    p.put(a.addPlayerRuntimeIdOff, s.runtimeId);
    p.put(a.addPlayerPosOff, std::array{s.x, s.y, s.z});
    p.put(a.addPlayerRotOff, std::array{s.pitch, s.yaw});
    p.put(a.addPlayerHeadYawOff, s.headYaw);
    auto const resolvedGameType = core::protocol::resolvePlayerGameType(s.gameType);
    p.put(a.addPlayerGameTypeOff, resolvedGameType);
    p.put(a.addPlayerTargetUniqueIdOff, s.uniqueId);
    return p.write();
} catch (...) {
    return {};
}

bool AndroidNativePacketCodec::parsePlayerListEntries(
    std::string_view                                     payload,
    std::vector<core::protocol::PlayerListEntrySummary>& out
) const noexcept try {
    ScopedNativePacket p(63, payload);
    auto&              a = p.a;
    if (!a.playerListIsVariantLayout) {
        auto const action = p.get<uint8_t>(a.playerListActionOff);
        if (action != 0 && action != 1) throw InvalidPacket{};
    }
    auto list = readVecBounds(p, a.playerListEntriesVecOff, a.playerListEntryStride);
    std::vector<core::protocol::PlayerListEntrySummary> parsed;
    parsed.reserve(list.count);
    for (size_t i = 0; i < list.count; ++i) {
        auto e = list[i];
        if (isRemove(p, e)) parsed.push_back({e.get<Uuid>(a.playerListRemoveUuidOff), 0, {}, true});
        else
            parsed.push_back(
                {e.get<Uuid>(a.playerListAddUuidOff),
                 e.get<int64_t>(a.playerListAddUniqueIdOff),
                 std::string(readMcString(e, a.playerListAddNameOff)),
                 false}
            );
    }
    out = std::move(parsed);
    return true;
} catch (...) {
    return false;
}

core::protocol::LocalPlayerRemapResult AndroidNativePacketCodec::remapLocalPlayerPacket(
    uint16_t                                    packetId,
    std::string_view                            payload,
    core::protocol::LocalPlayerRemapSpec const& spec,
    std::optional<uint32_t>                     serializationMode
) const try {
    auto const precondition = core::recording::classifyLocalPlayerRemapPrecondition(packetId, spec);
    if (precondition != core::protocol::LocalPlayerRemapStatus::NotMatched) {
        return {precondition, {}};
    }
    if (isUnsupportedSerializationMode(serializationMode)) {
        return {core::protocol::LocalPlayerRemapStatus::Unsupported, {}};
    }
    if (!Runtime::instance().isPacketCodecReady()) {
        return {core::protocol::LocalPlayerRemapStatus::Unsupported, {}};
    }
    if (!hasRemapLayout(packetId, Runtime::instance().anchors().packets)) {
        playback::log::warn(
            game::activeContext(),
            "AndroidNativePacketCodec::remapPacket failed: packetId={} stage=no_layout",
            packetId
        );
        return {core::protocol::LocalPlayerRemapStatus::Failed, {}};
    }
    ScopedNativePacket p(packetId, payload);
    auto               freeFn = reinterpret_cast<McFreeFn>(p.rt.mcDeleteFn());
    switch (remapNativePacketInPlaceStatus(packetId, p.base, p.a, spec, freeFn)) {
    case core::protocol::LocalPlayerRemapStatus::NotApplicable:
        return {core::protocol::LocalPlayerRemapStatus::NotApplicable, {}};
    case core::protocol::LocalPlayerRemapStatus::SourceUnresolved:
        return {core::protocol::LocalPlayerRemapStatus::SourceUnresolved, {}};
    case core::protocol::LocalPlayerRemapStatus::NotMatched:
        return {core::protocol::LocalPlayerRemapStatus::NotMatched, {}};
    case core::protocol::LocalPlayerRemapStatus::Remapped: {
        auto result = p.write();
        if (result.empty()) {
            playback::log::warn(
                game::activeContext(),
                "AndroidNativePacketCodec::remapPacket failed: packetId={} stage=write_empty",
                packetId
            );
            return {core::protocol::LocalPlayerRemapStatus::Failed, {}};
        }
        return {core::protocol::LocalPlayerRemapStatus::Remapped, std::move(result)};
    }
    case core::protocol::LocalPlayerRemapStatus::Unsupported:
        return {core::protocol::LocalPlayerRemapStatus::Unsupported, {}};
    case core::protocol::LocalPlayerRemapStatus::Failed:
        playback::log::warn(
            game::activeContext(),
            "AndroidNativePacketCodec::remapPacket failed: packetId={} stage=in_place_failed",
            packetId
        );
        return {core::protocol::LocalPlayerRemapStatus::Failed, {}};
    }
    playback::log::warn(
        game::activeContext(),
        "AndroidNativePacketCodec::remapPacket failed: packetId={} stage=in_place_failed",
        packetId
    );
    return {core::protocol::LocalPlayerRemapStatus::Failed, {}};
} catch (...) {
    playback::log::warn(
        game::activeContext(),
        "AndroidNativePacketCodec::remapPacket failed: packetId={} stage=exception",
        packetId
    );
    return {core::protocol::LocalPlayerRemapStatus::Failed, {}};
}

core::protocol::PacketTransformResult AndroidNativePacketCodec::setPlayerSkinTrusted(
    std::string_view        payload,
    bool                    trusted,
    std::optional<uint32_t> serializationMode
) const try {
    if (isUnsupportedSerializationMode(serializationMode)) {
        return {core::protocol::PacketTransformStatus::Unsupported, {}};
    }
    if (!Runtime::instance().anchors().packets.hasPlayerSkinPacketLayout()) {
        return {core::protocol::PacketTransformStatus::Invalid, {}};
    }
    ScopedNativePacket p(core::protocol::PacketIds::PlayerSkin, payload);
    switch (setPlayerSkinTrustedInPlaceStatus(p.base, p.a, trusted)) {
    case core::protocol::PacketTransformStatus::Unchanged:
        return {core::protocol::PacketTransformStatus::Unchanged, {}};
    case core::protocol::PacketTransformStatus::Changed: {
        auto result = p.write();
        if (result.empty()) return {core::protocol::PacketTransformStatus::Invalid, {}};
        return {core::protocol::PacketTransformStatus::Changed, std::move(result)};
    }
    case core::protocol::PacketTransformStatus::Unsupported:
        return {core::protocol::PacketTransformStatus::Unsupported, {}};
    case core::protocol::PacketTransformStatus::Invalid:
        return {core::protocol::PacketTransformStatus::Invalid, {}};
    }
    return {core::protocol::PacketTransformStatus::Invalid, {}};
} catch (...) {
    return {core::protocol::PacketTransformStatus::Invalid, {}};
}

core::protocol::PacketTransformResult AndroidNativePacketCodec::setPlayerListSkinsTrusted(
    std::string_view        payload,
    bool                    trusted,
    std::optional<uint32_t> serializationMode
) const try {
    if (isUnsupportedSerializationMode(serializationMode)) {
        return {core::protocol::PacketTransformStatus::Unsupported, {}};
    }
    if (!Runtime::instance().anchors().packets.hasPlayerListSkinLayout()) {
        return {core::protocol::PacketTransformStatus::Invalid, {}};
    }
    ScopedNativePacket p(core::protocol::PacketIds::PlayerList, payload);
    switch (setPlayerListSkinsTrustedInPlaceStatus(p.base, p.a, trusted)) {
    case core::protocol::PacketTransformStatus::Unchanged:
        return {core::protocol::PacketTransformStatus::Unchanged, {}};
    case core::protocol::PacketTransformStatus::Changed: {
        auto result = p.write();
        if (result.empty()) return {core::protocol::PacketTransformStatus::Invalid, {}};
        return {core::protocol::PacketTransformStatus::Changed, std::move(result)};
    }
    case core::protocol::PacketTransformStatus::Unsupported:
        return {core::protocol::PacketTransformStatus::Unsupported, {}};
    case core::protocol::PacketTransformStatus::Invalid:
        return {core::protocol::PacketTransformStatus::Invalid, {}};
    }
    return {core::protocol::PacketTransformStatus::Invalid, {}};
} catch (...) {
    return {core::protocol::PacketTransformStatus::Invalid, {}};
}

std::string AndroidNativePacketCodec::encodeMovePlayer(core::protocol::MovePlayerSpec const& s) const try {
    ScopedNativePacket p(19);
    auto&              a = p.a;
    p.put(a.movePlayerRuntimeIdOff, s.runtimeId);
    p.put(a.movePlayerPosOff, std::array{s.x, s.y, s.z});
    p.put(a.movePlayerRotOff, std::array{s.pitch, s.yaw});
    p.put(a.movePlayerHeadYawOff, s.headYaw);
    p.put<uint8_t>(a.movePlayerModeOff, s.teleport ? 2 : 0);
    p.put<uint8_t>(a.movePlayerOnGroundOff, s.onGround);
    p.put(a.movePlayerTickOff, s.tick);
    if (a.movePlayerTeleportHasValueOff >= 0) p.put<uint8_t>(a.movePlayerTeleportHasValueOff, s.teleport);
    if (s.teleport) {
        p.put<int32_t>(a.movePlayerTeleportCauseOff, 0);
        p.put<int32_t>(a.movePlayerTeleportEntityTypeOff, -1);
    }
    return p.write();
} catch (...) {
    return {};
}

std::string AndroidNativePacketCodec::encodeMoveAbsoluteActor(core::protocol::MoveAbsoluteActorSpec const& s) const
    try {
    ScopedNativePacket p(18);
    auto&              a = p.a;
    p.put(a.moveActorAbsRuntimeIdOff, s.runtimeId);
    p.put<uint8_t>(a.moveActorAbsHeaderOff, (s.onGround ? 1 : 0) | (s.teleport ? 2 : 0));
    p.put(a.moveActorAbsPosOff, std::array{s.x, s.y, s.z});
    p.put(a.moveActorAbsRotXOff, rotationByte(s.pitch));
    p.put(a.moveActorAbsRotYOff, rotationByte(s.yaw));
    p.put(a.moveActorAbsRotHeadYOff, rotationByte(s.headYaw));
    if (a.moveActorAbsRotBodyYOff >= 0) p.put(a.moveActorAbsRotBodyYOff, rotationByte(s.yaw));
    return p.write();
} catch (...) {
    return {};
}

std::optional<core::protocol::LevelChunkHeader>
AndroidNativePacketCodec::parseLevelChunkHeader(std::string_view payload) const noexcept try {
    ScopedNativePacket p(58, payload);
    auto&              a   = p.a;
    auto [chunkX, chunkZ]  = p.get<std::array<int32_t, 2>>(a.levelChunkPosXOff);
    bool const requestMode = a.levelChunkClientNeedsSubchunksOff >= 0
                               ? (p.get<uint8_t>(a.levelChunkClientNeedsSubchunksOff) != 0)
                               : (p.get<uint8_t>(a.levelChunkClientReqLimitHasValOff) != 0);
    return core::protocol::LevelChunkHeader{
        p.get<int32_t>(a.levelChunkDimOff),
        chunkX,
        chunkZ,
        p.get<uint8_t>(a.levelChunkCacheEnabledOff) != 0,
        requestMode
    };
} catch (...) {
    return {};
}

bool AndroidNativePacketCodec::parseSubChunkPacket(
    std::string_view                       payload,
    core::protocol::DecodedSubChunkPacket& out
) const try {
    ScopedNativePacket                    p(174, payload);
    auto&                                 a       = p.a;
    auto                                  entries = readVecBounds(p, a.subChunkDataVecOff, a.subChunkEntryStride);
    auto                                  dim     = p.get<int32_t>(a.subChunkDimOff);
    auto                                  center  = p.get<Pos>(a.subChunkCenterPosOff);
    bool                                  cached  = p.get<uint8_t>(a.subChunkCacheEnabledOff) != 0;
    core::protocol::DecodedSubChunkPacket parsed{dim, center[0], center[1], center[2], cached, {}};
    parsed.entries.reserve(entries.count);
    for (size_t i = 0; i < entries.count; ++i) {
        auto  e       = entries[i];
        auto& d       = parsed.entries.emplace_back();
        auto  present = [&](int off, bool legacy) {
            return a.subChunkIsCerealLayout ? e.get<uint8_t>(off) != 0 : legacy;
        };
        d.coord               = absoluteCoord(dim, center, e.get<Offset>(a.subChunkEntryPosOff));
        d.result              = e.get<uint8_t>(a.subChunkEntryResultOff);
        d.heightMapType       = e.get<uint8_t>(a.subChunkEntryHmTypeOff);
        d.renderHeightMapType = e.get<uint8_t>(a.subChunkEntryRhmTypeOff);
        if (present(a.subChunkEntryDataEngagedOff, true))
            d.serializedSubChunk.emplace(readMcString(e, a.subChunkEntryDataStrOff));
        if (present(a.subChunkEntryHmEngagedOff, d.heightMapType == 1))
            d.heightMapData = e.get<Map>(a.subChunkEntryHmDataOff);
        if (present(a.subChunkEntryRhmEngagedOff, d.renderHeightMapType == 1))
            d.renderHeightMapData = e.get<Map>(a.subChunkEntryRhmDataOff);
        if (present(a.subChunkEntryBlobEngagedOff, cached)) d.blobId = e.get<uint64_t>(a.subChunkEntryBlobIdOff);
    }
    out = std::move(parsed);
    return true;
} catch (...) {
    return false;
}

std::string AndroidNativePacketCodec::encodeSubChunkPacket(
    int32_t                                            dim,
    int32_t                                            centerX,
    int32_t                                            centerY,
    int32_t                                            centerZ,
    std::span<core::protocol::SubChunkEntryData const> entries
) const try {
    ScopedNativePacket p(174);
    Pos                center{centerX, centerY, centerZ};
    auto               nativeEntries = initSubChunks(p, dim, center, entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        auto const&   d  = entries[i];
        int64_t const dx = int64_t(d.coord.x) - int64_t(centerX);
        int64_t const dy = int64_t(d.coord.y) - int64_t(centerY);
        int64_t const dz = int64_t(d.coord.z) - int64_t(centerZ);
        if (dx < std::numeric_limits<int8_t>::min() || dx > std::numeric_limits<int8_t>::max()
            || dy < std::numeric_limits<int8_t>::min() || dy > std::numeric_limits<int8_t>::max()
            || dz < std::numeric_limits<int8_t>::min() || dz > std::numeric_limits<int8_t>::max()) {
            return {};
        }
        writeEntry(
            p.a,
            nativeEntries[i],
            Offset{static_cast<int8_t>(dx), static_cast<int8_t>(dy), static_cast<int8_t>(dz)},
            d
        );
    }
    auto result = p.write();
    if (result.empty()) return {};
    return result;
} catch (...) {
    return {};
}

bool AndroidNativePacketCodec::parseSubChunkPacketEntries(
    std::string_view                                payload,
    std::vector<core::protocol::SubChunkEntryData>& out
) const {
    core::protocol::DecodedSubChunkPacket packet;
    if (!parseSubChunkPacket(payload, packet)) return false;
    out.insert(
        out.end(),
        std::make_move_iterator(packet.entries.begin()),
        std::make_move_iterator(packet.entries.end())
    );
    return true;
}

std::optional<core::protocol::DecodedSubChunkRequest>
AndroidNativePacketCodec::decodeSubChunkRequestPacket(std::string_view payload) const noexcept try {
    ScopedNativePacket p(175, payload);
    auto&              a = p.a;
    auto [x, y, z]       = p.get<Pos>(a.subChunkReqCenterPosOff);
    core::protocol::DecodedSubChunkRequest req{p.get<int32_t>(a.subChunkReqDimOff), x, y, z, {}};
    auto                                   offsets = readVecBounds(p, a.subChunkReqOffsetsVecOff, sizeof(Offset));
    req.offsets.resize(offsets.count);
    if (offsets.count) std::memcpy(req.offsets.data(), offsets.begin, offsets.count * sizeof(Offset));
    return req;
} catch (...) {
    return {};
}

std::string AndroidNativePacketCodec::encodeSubChunkResponsePacket(
    int32_t                 dim,
    int32_t                 x,
    int32_t                 y,
    int32_t                 z,
    std::span<Offset const> offsets,
    Index const&            index,
    size_t*                 outMatchedCount,
    size_t*                 outAllAirCount
) const try {
    if (outMatchedCount) *outMatchedCount = 0;
    if (outAllAirCount) *outAllAirCount = 0;
    ScopedNativePacket                p(174);
    Pos                               center{x, y, z};
    auto                              entries = initSubChunks(p, dim, center, offsets.size());
    core::protocol::SubChunkEntryData air;
    air.result     = 6; // SuccessAllAir
    size_t matched = 0;
    for (size_t i = 0; i < offsets.size(); ++i) {
        auto it = index.find(absoluteCoord(dim, center, offsets[i]));
        if (it != index.end()) ++matched;
        writeEntry(p.a, entries[i], offsets[i], it == index.end() ? air : it->second);
    }
    auto result = p.write();
    if (result.empty()) return {};
    if (outMatchedCount) *outMatchedCount = matched;
    if (outAllAirCount) *outAllAirCount = offsets.size() - matched;
    return result;
} catch (...) {
    return {};
}

core::protocol::EncodedPersistentChunkPackets
AndroidNativePacketCodec::encodePersistentChunkPackets(core::format::PersistentChunkColumn const& col) const try {
    ScopedNativePacket level(58);
    auto&              a = level.a;
    level.put(a.levelChunkPosXOff, std::array{col.chunkX, col.chunkZ});
    level.put(a.levelChunkDimOff, col.dimensionId);
    level.put<int32_t>(a.levelChunkSubChunksCountOff, 0);
    level.put<uint8_t>(a.levelChunkCacheEnabledOff, 0);
    if (a.levelChunkClientNeedsSubchunksOff >= 0) level.put<uint8_t>(a.levelChunkClientNeedsSubchunksOff, 1);
    if (a.levelChunkClientReqLimitHasValOff >= 0) level.put<uint8_t>(a.levelChunkClientReqLimitHasValOff, 1);
    if (a.levelChunkClientReqLimitOff >= 0) {
        if (a.levelChunkClientReqLimitWidth == 2) level.put<int16_t>(a.levelChunkClientReqLimitOff, -1);
        else if (a.levelChunkClientReqLimitWidth == 4) level.put<int32_t>(a.levelChunkClientReqLimitOff, -1);
        else return {};
    } else if (a.levelChunkClientReqLimitHasValOff >= 0) return {};
    assignMcString(level, a.levelChunkSerializedOff, col.biomesAndBorders);
    core::protocol::EncodedPersistentChunkPackets packets{level.write(), {}};
    if (packets.levelChunkPayload.empty() || col.subChunks.empty()) return packets;
    ScopedNativePacket sub(174);
    auto               entries =
        initSubChunks(sub, col.dimensionId, {col.chunkX, col.minimumSubChunkY, col.chunkZ}, col.subChunks.size());
    for (size_t i = 0; i < entries.count; ++i) {
        auto&                             s = col.subChunks[i];
        core::protocol::SubChunkEntryData d;
        d.result = s.allAir ? 6 : 1;
        if (!s.allAir || !s.serializedSubChunk.empty()) d.serializedSubChunk = s.serializedSubChunk;
        d.heightMapType = static_cast<uint8_t>(s.heightMapType);
        if (d.heightMapType == 1) {
            if (s.heightMapBytes.size() != sizeof(Map)) return {};
            std::memcpy(d.heightMapData.emplace().data(), s.heightMapBytes.data(), sizeof(Map));
        }
        writeEntry(sub.a, entries[i], {s.offsetX, s.offsetY, s.offsetZ}, d);
    }
    packets.subChunkPayload = sub.write();
    if (packets.subChunkPayload.empty()) return {};
    return packets;
} catch (...) {
    return {};
}

std::optional<int32_t>
AndroidNativePacketCodec::extractPacketDimension(uint16_t id, std::string_view payload) const noexcept try {
    if (id != 58 && id != 61 && id != 174) return {};
    ScopedNativePacket p(id, payload);
    if (id == 61) return p.get<int32_t>(p.a.changeDimensionDimOff);
    return p.get<int32_t>(id == 58 ? p.a.levelChunkDimOff : p.a.subChunkDimOff);
} catch (...) {
    return {};
}

std::optional<core::protocol::ChangeDimensionTarget>
AndroidNativePacketCodec::parseChangeDimension(std::string_view payload) const noexcept try {
    ScopedNativePacket                    p(61, payload);
    core::protocol::ChangeDimensionTarget target{p.get<int32_t>(p.a.changeDimensionDimOff)};
    if (p.a.changeDimensionPosOff >= 0) {
        auto const [x, y, z] = p.get<std::array<float, 3>>(p.a.changeDimensionPosOff);
        if (std::isfinite(x) && std::isfinite(y) && std::isfinite(z)) target = {target.dimensionId, x, y, z, true};
    }
    return target;
} catch (...) {
    return {};
}

std::optional<core::protocol::SetTimePacketView>
AndroidNativePacketCodec::parseSetTime(std::string_view payload) const noexcept try {
    ScopedNativePacket p(10, payload);
    return core::protocol::SetTimePacketView{p.get<int32_t>(p.a.setTimeTimeOff)};
} catch (...) {
    return {};
}

std::optional<core::protocol::LevelEventPacketView>
AndroidNativePacketCodec::parseLevelEvent(std::string_view payload) const noexcept try {
    ScopedNativePacket p(25, payload);
    auto&              a = p.a;
    auto [x, y, z]       = p.get<std::array<float, 3>>(a.levelEventPosOff);
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return {};
    return core::protocol::LevelEventPacketView{
        p.get<int32_t>(a.levelEventIdOff),
        x,
        y,
        z,
        p.get<int32_t>(a.levelEventDataOff)
    };
} catch (...) {
    return {};
}

std::optional<core::protocol::GameRulesChangedPacketView>
AndroidNativePacketCodec::parseGameRulesChanged(std::string_view payload) const noexcept try {
    ScopedNativePacket                         p(72, payload);
    auto&                                      a     = p.a;
    auto                                       rules = readVecBounds(p, a.gameRulesChangedVecOff, a.gameRuleStride);
    core::protocol::GameRulesChangedPacketView view;
    view.rules.reserve(rules.count);
    for (size_t i = 0; i < rules.count; ++i) {
        auto elem = rules[i];
        auto type = static_cast<core::protocol::GameRuleType>(elem.get<uint8_t>(a.gameRuleTypeOff));
        if (elem.get<uint32_t>(a.gameRuleVariantTagOff) != static_cast<uint32_t>(type)) return {};
        auto& entry    = view.rules.emplace_back();
        entry.name     = readMcString(elem, a.gameRuleNameOff);
        entry.editable = elem.get<uint8_t>(a.gameRuleEditableOff) != 0;
        entry.type     = type;
        switch (type) {
        case core::protocol::GameRuleType::Invalid:
            break;
        case core::protocol::GameRuleType::Bool:
            entry.boolValue = elem.get<uint8_t>(a.gameRuleValueOff) != 0;
            break;
        case core::protocol::GameRuleType::Int:
            entry.intBits = elem.get<uint32_t>(a.gameRuleValueOff);
            break;
        case core::protocol::GameRuleType::Float:
            entry.floatValue = elem.get<float>(a.gameRuleValueOff);
            if (!std::isfinite(entry.floatValue)) return {};
            break;
        default:
            return {};
        }
    }
    return view;
} catch (...) {
    return {};
}

std::string AndroidNativePacketCodec::encodeGameRulesChanged(std::span<core::protocol::GameRuleEntry const> rules) const
    try {
    ScopedNativePacket p(72);
    auto&              a = p.a;
    size_t             n = 0;
    for (auto const& entry : rules)
        if (entry.type <= core::protocol::GameRuleType::Float) ++n;
    if (!n) return p.write();

    auto stride = a.gameRuleStride;
    auto vec    = p.field(a.gameRulesChangedVecOff, 3 * sizeof(void*));
    if (readVecBounds(vec, 0, stride).begin || n > size_t(PTRDIFF_MAX) / stride) return {};
    auto bytes = n * stride;
    auto raw   = static_cast<uint8_t*>(allocate(bytes));
    std::memset(raw, 0, bytes);
    vec.put(0, std::array<uint8_t*, 3>{raw, raw, raw + bytes});
    auto end = raw;
    for (auto const& entry : rules) {
        if (entry.type > core::protocol::GameRuleType::Float) continue;
        View elem{end, stride};
        if (a.gameRuleDefaultCtorVa) reinterpret_cast<void (*)(void*)>(a.gameRuleDefaultCtorVa)(elem.base);
        else {
            elem.put<uint8_t>(a.gameRuleEnabledOff, 1);
            if (a.gameRuleNeedsDefaultCtor) {
                if (!a.hasGameRuleInlineInit()) return {};
                elem.put(a.gameRuleInlineFlagsOff, std::array<uint8_t, 4>{1, 1, 1, 1});
                auto node = elem.field(a.gameRuleInlineSentinelOff + int(sizeof(void*))).base;
                elem.put(a.gameRuleInlineSentinelOff, node);
                elem.put(a.gameRuleInlineConfigOff, a.gameRuleInlineConfigVal);
            }
        }
        // Let the native destructor own each constructed element before string allocation can fail.
        end += stride;
        vec.put(sizeof(void*), end);
        assignMcString(elem, a.gameRuleNameOff, entry.name);
        elem.put<uint8_t>(a.gameRuleEditableOff, entry.editable);
        elem.put(a.gameRuleTypeOff, static_cast<uint8_t>(entry.type));
        elem.put(a.gameRuleVariantTagOff, static_cast<uint32_t>(entry.type));
        switch (entry.type) {
        case core::protocol::GameRuleType::Invalid:
            break;
        case core::protocol::GameRuleType::Bool:
            elem.put<uint8_t>(a.gameRuleValueOff, entry.boolValue);
            break;
        case core::protocol::GameRuleType::Int:
            elem.put(a.gameRuleValueOff, entry.intBits);
            break;
        case core::protocol::GameRuleType::Float:
            elem.put(a.gameRuleValueOff, entry.floatValue);
            break;
        }
    }
    return p.write();
} catch (...) {
    return {};
}

std::optional<core::protocol::AddActorHeader>
AndroidNativePacketCodec::parseAddActorHeader(std::string_view payload) const noexcept try {
    ScopedNativePacket p(13, payload);
    auto&              a = p.a;
    auto [x, y, z]       = p.get<std::array<float, 3>>(a.addActorPosOff);
    auto [pitch, yaw]    = p.get<std::array<float, 2>>(a.addActorRotOff);
    auto headYaw         = p.get<float>(a.addActorHeadYawOff);
    auto bodyYaw         = p.get<float>(a.addActorBodyYawOff);
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || !std::isfinite(pitch) || !std::isfinite(yaw)
        || !std::isfinite(headYaw) || !std::isfinite(bodyYaw))
        return {};
    return core::protocol::AddActorHeader{
        p.get<int64_t>(a.addActorEntityIdOff),
        p.get<uint64_t>(a.addActorRuntimeIdOff),
        std::string(readMcString(p, a.addActorTypeStrOff)),
        x,
        y,
        z,
        pitch,
        yaw,
        headYaw,
        bodyYaw
    };
} catch (...) {
    return {};
}

std::string AndroidNativePacketCodec::encodeRemoveActor(int64_t uniqueId) const try {
    ScopedNativePacket p(14);
    p.put<int64_t>(p.a.removeActorEntityIdOff, uniqueId);
    return p.write();
} catch (...) {
    return {};
}

std::optional<core::protocol::ActorSpawnIds>
AndroidNativePacketCodec::parseActorSpawnIds(std::string_view payload) const noexcept {
    auto const readVarUInt64 = [&payload]() noexcept -> std::optional<uint64_t> {
        uint64_t value = 0;
        for (unsigned shift = 0; shift < 64 && !payload.empty(); shift += 7) {
            auto const byte = static_cast<uint8_t>(payload.front());
            payload.remove_prefix(1);
            if (shift == 63 && byte > 1) return std::nullopt;
            value |= static_cast<uint64_t>(byte & 0x7f) << shift;
            if ((byte & 0x80) == 0) return value;
        }
        return std::nullopt;
    };
    auto const encoded = readVarUInt64();
    if (!encoded) return std::nullopt;
    auto const runtimeId = readVarUInt64();
    if (!runtimeId) return std::nullopt;
    auto const magnitude = static_cast<int64_t>(*encoded >> 1);
    return core::protocol::ActorSpawnIds{(*encoded & 1) ? ~magnitude : magnitude, *runtimeId};
}

std::optional<int64_t> AndroidNativePacketCodec::parseRemoveActorUniqueId(std::string_view payload) const noexcept try {
    ScopedNativePacket p(14, payload);
    return p.get<int64_t>(p.a.removeActorEntityIdOff);
} catch (...) {
    return {};
}

std::optional<core::protocol::SetDisplayObjectiveHeader>
AndroidNativePacketCodec::parseSetDisplayObjectiveHeader(std::string_view payload) const noexcept try {
    ScopedNativePacket p(107, payload);
    return core::protocol::SetDisplayObjectiveHeader{
        std::string(readMcString(p, p.a.setDisplayObjSlotOff)),
        std::string(readMcString(p, p.a.setDisplayObjNameOff))
    };
} catch (...) {
    return {};
}

std::optional<std::string> AndroidNativePacketCodec::parseRemoveObjectiveName(std::string_view payload) const noexcept
    try {
    ScopedNativePacket p(106, payload);
    return std::string(readMcString(p, p.a.removeObjNameOff));
} catch (...) {
    return {};
}

std::string AndroidNativePacketCodec::encodeRemoveObjective(std::string_view objectiveName) const try {
    ScopedNativePacket p(106);
    assignMcString(p, p.a.removeObjNameOff, objectiveName);
    return p.write();
} catch (...) {
    return {};
}

std::optional<core::protocol::ContainerOpenHeader>
AndroidNativePacketCodec::parseContainerOpenHeader(std::string_view payload) const noexcept try {
    ScopedNativePacket p(46, payload);
    auto&              a = p.a;
    auto [x, y, z]       = p.get<Pos>(a.containerOpenPosOff);
    return core::protocol::ContainerOpenHeader{
        p.get<int8_t>(a.containerOpenIdOff),
        p.get<int8_t>(a.containerOpenTypeOff),
        x,
        y,
        z,
        p.get<int64_t>(a.containerOpenEntityIdOff)
    };
} catch (...) {
    return {};
}

std::optional<core::protocol::ContainerCloseHeader>
AndroidNativePacketCodec::parseContainerCloseHeader(std::string_view payload) const noexcept try {
    ScopedNativePacket p(47, payload);
    auto&              a = p.a;
    return core::protocol::ContainerCloseHeader{
        p.get<int8_t>(a.containerCloseIdOff),
        p.get<int8_t>(a.containerCloseTypeOff),
        p.get<uint8_t>(a.containerCloseServerInitiatedOff) != 0
    };
} catch (...) {
    return {};
}

std::string AndroidNativePacketCodec::encodeContainerClose(
    int8_t containerId,
    int8_t containerType,
    bool   serverInitiatedClose
) const try {
    ScopedNativePacket p(47);
    p.put(p.a.containerCloseIdOff, containerId);
    p.put(p.a.containerCloseTypeOff, containerType);
    p.put<uint8_t>(p.a.containerCloseServerInitiatedOff, serverInitiatedClose);
    return p.write();
} catch (...) {
    return {};
}

std::optional<core::protocol::UpdateTradeHeader>
AndroidNativePacketCodec::parseUpdateTradeHeader(std::string_view payload) const noexcept try {
    ScopedNativePacket p(80, payload);
    auto&              a = p.a;
    return core::protocol::UpdateTradeHeader{
        p.get<int8_t>(a.updateTradeContainerIdOff),
        p.get<int8_t>(a.updateTradeContainerTypeOff),
        p.get<int32_t>(a.updateTradeSizeOff),
        p.get<int32_t>(a.updateTradeTraderTierOff),
        p.get<int64_t>(a.updateTradeEntityIdOff),
        p.get<int64_t>(a.updateTradeLastPlayerOff)
    };
} catch (...) {
    return {};
}

std::optional<core::protocol::UpdateEquipHeader>
AndroidNativePacketCodec::parseUpdateEquipHeader(std::string_view payload) const noexcept try {
    ScopedNativePacket p(81, payload);
    auto&              a = p.a;
    return core::protocol::UpdateEquipHeader{
        p.get<int8_t>(a.updateEquipContainerIdOff),
        p.get<int8_t>(a.updateEquipContainerTypeOff),
        p.get<int32_t>(a.updateEquipSizeOff),
        p.get<int64_t>(a.updateEquipEntityIdOff)
    };
} catch (...) {
    return {};
}

} // namespace playback::platform::android
