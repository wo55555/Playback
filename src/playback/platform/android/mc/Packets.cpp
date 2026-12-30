#include "playback/platform/android/runtime/AndroidGameRuntime.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/RuntimeInternal.h"

#include "playback/core/model/SceneVisibility.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/PacketLifecycle.h"
#include "playback/core/protocol/PlayerNametagCodec.h"
#include "playback/core/protocol/PlayerSkinService.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/protocol/LocalPlayerRemap.h"
#include "playback/core/replay/PacketStreamer.h"
#include "playback/core/replay/ReplayCommandDispatcher.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/core/model/ReplayWorldSpec.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/core/utils/Utf8Truncate.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/runtime/AndroidNativePacketRemap.h"
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include "playback/platform/android/runtime/AndroidNativePacketCodec.h"
#endif
#include "playback/state/EditorContext.h"
#include "playback/utils/Log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playback::game::world {
void restoreReplayNametag(Runtime& rt, void* player, core::protocol::AddPlayerHeader const& spawn);
namespace internal {
bool duplicateDataItemType(Runtime& rt);
}
}

namespace playback::platform::android {

using namespace detail;

namespace detail {
std::optional<game::UuidBytes> playerUuid(void const* player, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(player) || a.userEntityIdComponentStride <= 0 || a.userEntityIdUuidOff < 0) return {};
    game::UuidBytes uuid{};
    auto reader = [](uintptr_t at, size_t n, void* dst) { return readProcessMemory(mc::stripTag(at), n, dst); };
    auto const probe = probeEntityComponentBytes(
        reader, mc::stripTag(player), kUserEntityIdentifierComponentId,
        a.userEntityIdComponentStride, a.userEntityIdUuidOff, uuid.data(), uuid.size()
    );
    if (probe.stage != ProbeStage::ok || core::protocol::isZeroPlayerUuid(uuid)) return {};
    return uuid;
}
} // namespace detail

namespace {
void appendVarUInt(std::string& out, uint64_t value) {
    do {
        auto byte = static_cast<uint8_t>(value & 0x7Fu);
        value >>= 7u;
        if (value != 0) byte |= 0x80u;
        out.push_back(static_cast<char>(byte));
    } while (value != 0);
}

void appendWireString(std::string& out, std::string_view text) {
    appendVarUInt(out, text.size());
    out.append(text);
}

[[nodiscard]] bool skipVarUInt32(std::string_view& cursor) noexcept {
    auto const v = core::protocol::readVarUInt(cursor);
    return v.has_value() && *v <= UINT32_MAX;
}

[[nodiscard]] bool skipVarUInt64(std::string_view& cursor) noexcept {
    return core::protocol::readVarUInt(cursor).has_value();
}

// Mirrors WindowsNetworkHooks::normalizeBlockPayload: when the live palette uses sequential
// runtime IDs (!isHashed()), rewrite UpdateBlock/UpdateBlockSynced/UpdateSubChunkBlocks
// runtime IDs to portable Block::mSerializationIdHashForNetwork values in the recording copy.
[[nodiscard]] bool normalizeBlockPayload(
    uint16_t                  packetId,
    std::string_view          payload,
    void*                     level,
    AndroidGameAnchors const& a,
    std::string&              out
) {
    bool const isBatch  = packetId == core::protocol::PacketIds::UpdateSubChunkBlocks;
    bool const isSynced = packetId == core::protocol::PacketIds::UpdateBlockSynced;
    if (packetId != core::protocol::PacketIds::UpdateBlock && !isSynced && !isBatch) return false;
    if (!isSanePtr(level) || a.levelBlockPaletteOff < 0 || a.blockPaletteIsHashedSlot < 0
        || a.blockPaletteSeqVecOff < 0 || a.blockSerializationIdHashForNetworkOff < 0) {
        return false;
    }

    auto const* palette = readField<void const*>(level, a.levelBlockPaletteOff);
    if (!isSanePtr(palette)) return false;

    using IsHashedFn = bool (*)(void const*);
    auto const isHashedFn = resolveInstanceVtableFn(palette, a.blockPaletteIsHashedSlot, 0, a);
    if (!isHashedFn || reinterpret_cast<IsHashedFn>(isHashedFn)(palette)) return false;

    auto const begin = mc::stripTag(readField<uintptr_t>(palette, a.blockPaletteSeqVecOff));
    auto const end =
        mc::stripTag(readField<uintptr_t>(palette, a.blockPaletteSeqVecOff + static_cast<int32_t>(sizeof(uintptr_t))));
    if (!isSaneAddr(begin) || !isSaneAddr(end) || end <= begin || (end - begin) % sizeof(void*) != 0) return false;
    auto const count = static_cast<size_t>((end - begin) / sizeof(void*));
    if (count > (size_t{1} << 20)) return false;
    auto const* const entries = reinterpret_cast<void const* const*>(begin);

    auto const lookupHash = [&](uint32_t runtimeId) noexcept -> std::optional<uint32_t> {
        if (runtimeId >= count) return std::nullopt;
        auto const* block = entries[runtimeId];
        if (!isSanePtr(block)) return std::nullopt;
        auto const hash = readField<uint32_t>(block, a.blockSerializationIdHashForNetworkOff);
        if (hash == 0 || hash == runtimeId) return std::nullopt;
        return hash;
    };

    std::string_view cursor     = payload;
    size_t           copiedUpTo = 0;
    bool             rewritten  = false;
    std::string      rebuilt;

    auto const parseEntry = [&]() -> bool {
        // x, y, z are all ULEB128 on the wire (y is zigzag >= 944 or unsigned < 944).
        if (!skipVarUInt32(cursor) || !skipVarUInt32(cursor) || !skipVarUInt32(cursor)) return false;
        auto const ridStart = payload.size() - cursor.size();
        auto const rawRid   = core::protocol::readVarUInt(cursor);
        if (!rawRid || *rawRid > UINT32_MAX) return false;
        auto const ridEnd = payload.size() - cursor.size();

        if (!skipVarUInt32(cursor)) return false;
        if (!isBatch && !skipVarUInt32(cursor)) return false;
        if ((isBatch || isSynced) && (!skipVarUInt64(cursor) || !skipVarUInt64(cursor))) return false;

        if (auto const hash = lookupHash(static_cast<uint32_t>(*rawRid))) {
            if (!rewritten) {
                rebuilt.reserve(payload.size() + 16u);
                rewritten = true;
            }
            rebuilt.append(payload.data() + copiedUpTo, ridStart - copiedUpTo);
            appendVarUInt(rebuilt, *hash);
            copiedUpTo = ridEnd;
        }
        return true;
    };

    if (isBatch) {
        for (int i = 0; i < 3; ++i) {
            if (!skipVarUInt32(cursor)) return false;
        }
        for (int layer = 0; layer < 2; ++layer) {
            auto const n = core::protocol::readVarUInt(cursor);
            if (!n || *n > 4096u || *n > cursor.size() / 7u) return false;
            for (uint64_t i = 0; i < *n; ++i) {
                if (!parseEntry()) return false;
            }
        }
    } else {
        if (!parseEntry()) return false;
    }

    if (!cursor.empty() || !rewritten) return false;
    rebuilt.append(payload.data() + copiedUpTo, payload.size() - copiedUpTo);
    out = std::move(rebuilt);
    return true;
}

[[nodiscard]] std::optional<std::string_view> decodeCommandRequestCommand(std::string_view payload) noexcept {
    auto       bytes = payload;
    auto const len   = core::protocol::readVarUInt(bytes);
    if (!len || *len > bytes.size()) return std::nullopt;
    return bytes.substr(0, static_cast<size_t>(*len));
}

// 1.26.10–1.26.66 TextPacket (ID 9) MessageOnly layout:
// localize(bool), variant(u8=0 MessageOnly), type(u8=0 Raw), message(str),
// xuid(str), platformId(str), hasFilteredMessage(bool=false).
[[nodiscard]] std::string encodeRawTextPacket(std::string_view message) {
    std::string out;
    out.reserve(message.size() + 16u);
    out.push_back(0); // localize = false
    out.push_back(0); // variant = MessageOnly (0)
    out.push_back(0); // TextPacketType::Raw (0)
    appendWireString(out, message);
    out.push_back(0); // xuid = ""
    out.push_back(0); // platformId = ""
    out.push_back(0); // filteredMessage = nullopt
    return out;
}

[[nodiscard]] std::vector<core::replay::ReplayCommandTarget>
buildReplayCommandTargets(state::EditorState const& state) {
    core::model::SceneVisibility const* visibility = state.project ? &state.project->visibility : nullptr;
    std::vector<core::replay::ReplayCommandTarget> targets;
    targets.reserve(
        state.replayPlayers.size() + state.replayEntities.size()
        + (visibility ? visibility->hiddenEntities.size() : 0)
    );
    std::unordered_set<std::string> seen;

    for (auto const& player : state.replayPlayers) {
        std::string key = player.recorder ? std::string{} : player.uuid;
        if (!seen.insert(key).second) continue;
        bool const  hidden = visibility && visibility->isHidden(key);
        std::string name   = !player.name.empty() ? player.name : (player.recorder ? "Recorder" : player.uuid);
        targets.push_back({std::move(key), std::move(name), "player", true, hidden});
    }

    for (auto const& entity : state.replayEntities) {
        if (!seen.insert(entity.choice).second) continue;
        bool const hidden = visibility && visibility->isHidden(entity.choice);
        targets.push_back({entity.choice, entity.label, entity.label, false, hidden});
    }

    if (visibility) {
        for (auto const& hiddenKey : visibility->hiddenEntities) {
            if (!seen.insert(hiddenKey).second) continue;
            bool const  isRecorder = hiddenKey.empty();
            std::string name       = isRecorder ? "Recorder" : hiddenKey;
            targets.push_back({hiddenKey, std::move(name), isRecorder ? "player" : "", isRecorder, true});
        }
    }

    return targets;
}

// Reads and dispatches can interleave across threads. Never hold this mutex across a native call.
struct PacketReads {
    std::mutex                                         mutex;
    std::unordered_map<void const*, ReadPacketCapture> entries;
    std::deque<void const*>                            fifo;

    ReadPacketCapture take(void const* pkt) {
        std::lock_guard lock(mutex);
        auto            node = entries.extract(pkt);
        if (node.empty()) return {};
        std::erase(fifo, pkt);
        return std::move(node.mapped());
    }
};
auto& packetReads = *new PacketReads;

using core::protocol::PlayerUuid;
using SkinCache = core::protocol::ReplaySkinCache<ScopedMcSharedPtr>;
using NameCache = core::protocol::ReplaySkinCache<std::string>;

// Game-thread only. Keep the most recently updated skins and names across actor despawns.
auto&                 skinCache = *new SkinCache;
auto&                 nameCache = *new NameCache;
// Incremented on every cache reset so in-flight dispatches cannot commit stale entries into a new session.
std::atomic<uint64_t> cacheGeneration{0};

bool readActorMemory(uintptr_t address, size_t bytes, void* out) noexcept {
    address = mc::stripTag(address);
    return isSanePtr(reinterpret_cast<void const*>(address)) && readProcessMemory(address, bytes, out);
}

int readReplayClientSubId(AndroidGameRuntime const& rt, void const* player) noexcept {
    auto const& a = rt.anchors();
    if (!isSanePtr(player) || a.playerClientSubIdOff < 0) return 0;
    uint8_t    value = 0;
    auto const base  = mc::stripTag(reinterpret_cast<uintptr_t>(player));
    if (!readActorMemory(base + static_cast<size_t>(a.playerClientSubIdOff), sizeof(value), &value)) return 0;
    return static_cast<int>(value);
}

// Player + playerSkinOff holds a pointer to SerializedSkinRef (shared_ptr<SerializedSkinImpl> at +0x00).
// Fail closed (return true) when anchors are missing or any read fails so unknown skins are protected.
bool isLivePersonaPlayer(AndroidGameRuntime const& rt, void const* player) noexcept {
    auto const& a = rt.anchors();
    if (!isSanePtr(player) || a.playerSkinOff < 0 || !a.packets.hasPlayerSkinPersonaLayout()) return true;
    auto const base = mc::stripTag(reinterpret_cast<uintptr_t>(player));
    uintptr_t  ref  = 0;
    if (!readActorMemory(base + static_cast<size_t>(a.playerSkinOff), sizeof(ref), &ref)) return true;
    ref = mc::stripTag(ref);
    if (!isSaneAddr(ref)) return true;
    uintptr_t impl = 0;
    if (!readActorMemory(ref, sizeof(impl), &impl)) return true;
    impl = mc::stripTag(impl);
    if (!isSaneAddr(impl)) return true;
    uint8_t flag = 0;
    if (!readActorMemory(impl + static_cast<size_t>(a.packets.serializedSkinPersonaOff), sizeof(flag), &flag))
        return true;
    return flag != 0;
}

bool cacheStillCurrent(AndroidGameRuntime const& rt, uint64_t expectedGen, uint64_t expectedSession) noexcept {
    if (cacheGeneration.load(std::memory_order_acquire) != expectedGen) return false;
    auto const currentSession = rt.worldSessionId();
    return expectedSession == 0 || currentSession == expectedSession;
}

void rememberReplayPlayerName(PlayerUuid const& uuid, std::string_view name) {
    if (core::protocol::isZeroPlayerUuid(uuid) || !core::protocol::isValidPlayerNametag(name)) return;
    NameCache::Batch batch;
    nameCache.stageEmplace(batch, uuid, name);
    nameCache.commitBatch(std::move(batch));
}

std::string lookupReplayPlayerName(PlayerUuid const& uuid) {
    if (auto const* name = nameCache.find(uuid)) return *name;
    return {};
}

std::string resolveReplayPlayerName(PlayerUuid const& uuid, std::string_view candidate) {
    if (core::protocol::isValidPlayerNametag(candidate)) return std::string(candidate);
    return lookupReplayPlayerName(uuid);
}

void retainSkinOwner(AndroidGameRuntime::RawSharedPtr const& ref) noexcept {
    auto* owners = reinterpret_cast<int64_t*>(static_cast<uint8_t*>(ref.cntrl) + sizeof(void*));
    __atomic_add_fetch(owners, int64_t{1}, __ATOMIC_RELAXED);
}

// Retain only when the allocated cache node constructs its scoped owner.
struct BorrowedSkinRef {
    AndroidGameRuntime::RawSharedPtr ref;

    operator AndroidGameRuntime::RawSharedPtr() const noexcept {
        retainSkinOwner(ref);
        return ref;
    }
};

bool hasUsableReplaySkin(std::string_view payload, AndroidGameAnchors const& a) noexcept {
    std::span<uint8_t const> const bytes{reinterpret_cast<uint8_t const*>(payload.data()), payload.size()};
    return core::protocol::hasUsablePlayerSkinWirePayload(bytes, core::protocol::isGameVersionAtLeast(a.majorLine, 60));
}

bool retainReplaySkin(
    SkinCache::Batch& batch, uint8_t const* base, int32_t uuidOff, int32_t refOff, AndroidGameAnchors const& a
) {
    AndroidGameRuntime::RawSharedPtr ref;
    ref.ptr   = readField<void*>(base + refOff, 0);
    ref.cntrl = readField<void*>(base + refOff, sizeof(void*));
    if (!isSanePtr(ref.ptr) || !isSanePtr(ref.cntrl) || !isValidVtable(readField<uintptr_t>(ref.cntrl, 0), a)) return false;
    auto const uuid = readField<PlayerUuid>(base, uuidOff);
    if (core::protocol::isZeroPlayerUuid(uuid)) return true;
    return skinCache.stageEmplace(batch, uuid, BorrowedSkinRef{ref});
}

bool preparePlayerList(
    AndroidGameRuntime& rt, uint8_t* packet, AndroidGameAnchors const& anchors, SkinCache::Batch& batch,
    NameCache::Batch& names
) {
    auto const& a = anchors.packets;
    // Validate the vector, stride, action and variant tags before touching any entry or trusting skins.
    if (!validatePlayerListLayoutInPlace(packet, a)) return false;
    auto const stride = a.playerListEntryStride;
    if (a.playerListAddUuidOff > stride - static_cast<int32_t>(sizeof(PlayerUuid))
        || a.playerListRemoveUuidOff > stride - static_cast<int32_t>(sizeof(PlayerUuid))
        || a.playerListAddSkinRefOff > stride - static_cast<int32_t>(sizeof(AndroidGameRuntime::RawSharedPtr))
        || !a.hasPlayerSkinPacketLayout()) return false;
    using Status = core::protocol::PacketTransformStatus;
    if (setPlayerListSkinsTrustedInPlaceStatus(packet, a, true) == Status::Invalid) return false;
    ScopedMcSharedPtr scratch(AndroidGameRuntime::RawSharedPtr{});
    auto usableScratchSkin = [&] {
        auto const payload = rt.writeNativePacket(scratch.sp.ptr);
        return hasUsableReplaySkin(payload, anchors);
    };
    auto const entries = readField<std::array<uintptr_t, 3>>(packet, a.playerListEntriesVecOff);
    for (auto pos = entries[0]; pos != entries[1]; pos += stride) {
        auto* entry = reinterpret_cast<uint8_t*>(pos);
        bool const remove = a.playerListIsVariantLayout
            ? readField<int32_t>(entry, a.playerListVariantTagOff) == a.playerListVariantRemoveTag
            : packet[a.playerListActionOff] == 1;
        if (remove) {
            auto const uuid = readField<PlayerUuid>(entry, a.playerListRemoveUuidOff);
            skinCache.stageRemove(batch, uuid);
            nameCache.stageRemove(names, uuid);
            continue;
        }
        auto const uuid = readField<PlayerUuid>(entry, a.playerListAddUuidOff);
        if (!scratch.sp.ptr) scratch.sp = rt.createNativePacket(core::protocol::PacketIds::PlayerSkin);
        auto* skin = static_cast<uint8_t*>(scratch.sp.ptr);
        if (!isSanePtr(skin)) return false;
        // Exchange complete owning references while serializing the entry for validation.
        auto* ref = entry + a.playerListAddSkinRefOff;
        auto exchange = [&] {
            std::swap_ranges(ref, ref + sizeof(AndroidGameRuntime::RawSharedPtr), skin + a.playerSkinRefOff);
        };
        bool usable = false;
        if (isSanePtr(readField<void*>(ref, 0))) {
            exchange();
            usable = usableScratchSkin();
            exchange();
        }
        if (!usable) {
            // Prefer the latest valid skin over a default. A pending Remove masks the cache.
            if (auto const* previous = skinCache.resolveFallback(uuid, batch)) {
                // Give the list its own reference and release the rejected skin.
                ScopedMcSharedPtr replacement(BorrowedSkinRef{previous->sp});
                std::swap_ranges(ref, ref + sizeof(replacement.sp), reinterpret_cast<uint8_t*>(&replacement.sp));
            } else {
                if (setPlayerSkinTrustedInPlaceStatus(skin, a, true) == Status::Invalid) return false;
                usable = usableScratchSkin();
                if (!usable) {
                    // Default 0x0 skin is unusable: skip without mutating entry or destroying original ref.
                    continue;
                }
                exchange();
                releaseMcSharedPtr(scratch.sp);
            }
        }
        if (!retainReplaySkin(batch, entry, a.playerListAddUuidOff, a.playerListAddSkinRefOff, anchors)) return false;
        // Stage name only after skin validation & retention succeed.
        if (a.playerListAddNameOff >= 0 && a.playerListAddNameOff <= stride - static_cast<int32_t>(sizeof(McLibcxxString))) {
            auto const name = viewMcLibcxxString(entry + a.playerListAddNameOff);
            if (core::protocol::isValidPlayerNametag(name)) nameCache.stageEmplace(names, uuid, name);
        }
    }
    return true;
}

bool isLocalReplayPlayer(void* player, void* ci, AndroidGameAnchors const& a) {
    if (!isSanePtr(player)) return false;
    uintptr_t vt{};
    if (!readProcessMemory(mc::stripTag(player), sizeof(vt), &vt)) return false;
    vt = mc::stripTag(vt);
    if (a.vtableLocalPlayer != 0 && vt == mc::stripTag(a.vtableLocalPlayer)) return true;
    if (isSanePtr(ci) && isCodePtrInImage(a.ciGetLocalPlayerVa, a)) {
        auto* local = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(a.ciGetLocalPlayerVa))(ci);
        if (isSanePtr(local) && mc::stripTag(player) == mc::stripTag(local)) return true;
    }
    return false;
}

std::optional<PlayerUuid> replayPlayerUuid(void* player, AndroidGameAnchors const& a) {
    if (!isSanePtr(player)) return {};
    uintptr_t vt{};
    if (!readProcessMemory(mc::stripTag(player), sizeof(vt), &vt)) return {};
    vt = mc::stripTag(vt);
    if (!vt || (a.vtableLocalPlayer != 0 && vt == mc::stripTag(a.vtableLocalPlayer))
        || (vt != mc::stripTag(a.vtableRemotePlayer) && vt != mc::stripTag(a.vtablePlayer))) return {};
    return playerUuid(player, a);
}

void applyReplaySkin(
    AndroidGameRuntime const& rt, void* player, ScopedMcSharedPtr const& skin, AndroidGameAnchors const& a
) {
    if (!skin.sp.ptr || !isCodePtrInImage(a.playerUpdateSkinVa, a)) return;
    using Update = void (*)(void*, AndroidGameRuntime::RawSharedPtr const&, int);
    reinterpret_cast<Update>(mc::stripTag(a.playerUpdateSkinVa))(player, skin.sp, readReplayClientSubId(rt, player));
}

struct LiveReplayPlayer {
    void*      player{};
    PlayerUuid uuid{};
    uint64_t   runtimeId{};
};

LiveReplayPlayer findLiveReplayRemotePlayer(
    AndroidGameRuntime& rt, void* level, void* ci, uint64_t runtimeId, AndroidGameAnchors const& a
) {
    if (!runtimeId || !isSanePtr(level) || !rt.isOnGameThread()) return {};
    auto get = resolveInstanceVtableFn(level, a.levelGetRuntimeEntitySlot, a.levelGetRuntimeEntityVa, a);
    if (!get) return {};
    auto player = reinterpret_cast<void* (*)(void*, uint64_t, bool)>(get)(level, runtimeId, false);
    auto uuid   = replayPlayerUuid(player, a);
    if (!uuid || isLocalReplayPlayer(player, ci, a)) return {};
    return {player, *uuid, runtimeId};
}

// Re-fetch live remote player by UUID from the client actor list so no raw Actor* is held across re-entrant calls.
// levelForEachPlayerVa is only a raw vtable/VA anchor with no AndroidGameRuntime wrapper.
LiveReplayPlayer findLiveReplayRemotePlayerByUuid(
    AndroidGameRuntime& rt, void* level, void* ci, PlayerUuid const& targetUuid, void* deleteFn,
    AndroidGameAnchors const& a
) {
    if (core::protocol::isZeroPlayerUuid(targetUuid) || !isSanePtr(level) || !deleteFn || !rt.isOnGameThread()
        || !isCodePtrInImage(a.levelGetRuntimeActorListVa, a)) return {};
    auto actors = reinterpret_cast<LevelGetRuntimeActorListFn>(mc::stripTag(a.levelGetRuntimeActorListVa))(level);
    if (!actors.begin && !actors.end && !actors.cap) return {};
    auto const begin = mc::stripTag(actors.begin);
    auto const end   = mc::stripTag(actors.end);
    auto const cap   = mc::stripTag(actors.cap);
    if (!isSanePtr(actors.begin) || !isSanePtr(actors.end) || !isSanePtr(actors.cap) || end < begin
        || end > cap || (end - begin) % sizeof(void*) != 0)
        return {};
    std::unique_ptr<void, DeleteVoidFn> storage(actors.begin, reinterpret_cast<DeleteVoidFn>(deleteFn));
    for (size_t i = 0; i < (end - begin) / sizeof(void*); ++i) {
        auto*      player = actors.begin[i];
        auto const uuid   = replayPlayerUuid(player, a);
        if (!uuid || *uuid != targetUuid || isLocalReplayPlayer(player, ci, a)) continue;
        auto const id = probeEnttActorComponent<uint64_t>(mc::stripTag(player), kRuntimeIdComponentId);
        return {player, *uuid, (id && *id && *id != UINT64_MAX) ? *id : 0};
    }
    return {};
}

template <class LevelFn, class CiFn>
void finishPlayerSpawn(
    AndroidGameRuntime& rt, LevelFn const& liveLevel, CiFn const& liveCi,
    core::protocol::AddPlayerHeader& spawn, uint64_t expectedGen, uint64_t expectedSession
) {
    if (!cacheStillCurrent(rt, expectedGen, expectedSession)) return;
    spawn.name = resolveReplayPlayerName(spawn.uuid, spawn.name);
    rememberReplayPlayerName(spawn.uuid, spawn.name);
    auto const& a = rt.anchors();
    {
        auto const live = findLiveReplayRemotePlayer(rt, liveLevel(), liveCi(), spawn.runtimeId, a);
        if (!live.player || live.uuid != spawn.uuid) return;
        bool const isLocalPlayer = isLocalReplayPlayer(live.player, liveCi(), a);
        auto const* skin         = skinCache.find(spawn.uuid);
        bool const isLivePersona = (skin != nullptr && !isLocalPlayer) ? isLivePersonaPlayer(rt, live.player) : false;
        if (core::replay::shouldApplyReplaySkin(skin != nullptr, isLocalPlayer, isLivePersona)) {
            applyReplaySkin(rt, live.player, *skin, a);
        }
    }
    if (!cacheStillCurrent(rt, expectedGen, expectedSession)) return;
    // Re-fetch before restoring nametag (never hold raw Actor* across native calls).
    {
        auto const live = findLiveReplayRemotePlayer(rt, liveLevel(), liveCi(), spawn.runtimeId, a);
        if (!live.player || live.uuid != spawn.uuid) return;
        game::world::restoreReplayNametag(rt, live.player, spawn);
    }
}

template <class LevelFn, class CiFn>
void finishPlayerBatch(
    AndroidGameRuntime& rt, LevelFn const& liveLevel, CiFn const& liveCi, void* deleteFn,
    AndroidGameAnchors const& a, SkinCache::Batch& batch, NameCache::Batch& names,
    uint64_t expectedGen, uint64_t expectedSession
) {
    if (!cacheStillCurrent(rt, expectedGen, expectedSession)) return;
    auto const skinKeys = batch.stagedAddKeys();
    auto const nameKeys = names.stagedAddKeys();
    // Commit skins -> commit names -> batch repair nametags (all) -> batch apply skins (all).
    skinCache.commitBatch(std::move(batch));
    nameCache.commitBatch(std::move(names));

    for (auto const& uuid : nameKeys) {
        if (!cacheStillCurrent(rt, expectedGen, expectedSession)) return;
        auto const* name = nameCache.find(uuid);
        if (!name || name->empty()) continue;
        core::protocol::AddPlayerHeader repair{};
        repair.name = *name;
        auto const live = findLiveReplayRemotePlayerByUuid(rt, liveLevel(), liveCi(), uuid, deleteFn, a);
        if (!live.player || !live.runtimeId) continue;
        repair.runtimeId = live.runtimeId;
        repair.uuid      = live.uuid;
        game::world::restoreReplayNametag(rt, live.player, repair);
    }

    for (auto const& uuid : skinKeys) {
        if (!cacheStillCurrent(rt, expectedGen, expectedSession)) return;
        auto const* skin = skinCache.find(uuid);
        if (!skin) continue;
        auto const live = findLiveReplayRemotePlayerByUuid(rt, liveLevel(), liveCi(), uuid, deleteFn, a);
        if (!live.player) continue;
        bool const isLocalPlayer = isLocalReplayPlayer(live.player, liveCi(), a);
        bool const isLivePersona = !isLocalPlayer ? isLivePersonaPlayer(rt, live.player) : false;
        if (!core::replay::shouldApplyReplaySkin(true, isLocalPlayer, isLivePersona)) continue;
        applyReplaySkin(rt, live.player, *skin, a);
    }
}
} // namespace

namespace detail {
void clearCachedReplaySkins() noexcept {
    cacheGeneration.fetch_add(1u, std::memory_order_acq_rel);
    skinCache.clear();
    nameCache.clear();
}

void storePacketRead(void const* pkt, ReadPacketCapture read) {
    auto&           cache = packetReads;
    std::lock_guard lock(cache.mutex);
    if (cache.entries.erase(pkt)) std::erase(cache.fifo, pkt);
    if (!read.valid && !read.decodedWithoutCapture) return;
    if (cache.fifo.size() >= 64) {
        cache.entries.erase(cache.fifo.front());
        cache.fifo.pop_front();
    }
    cache.fifo.push_back(pkt);
    cache.entries.emplace(pkt, std::move(read));
}
} // namespace detail

void AndroidGameRuntime::setPacketRecordCallback(PacketRecordCallback cb) {
    std::lock_guard lock(mPacketRecordCallbackMutex);
    mPacketRecordCallback = std::move(cb);
}

bool AndroidGameRuntime::publishPacket(
    uint16_t              id,
    game::PacketDirection direction,
    std::string_view      payload,
    void const*           packet
) {
    PacketRecordCallback cb;
    {
        std::lock_guard lock(mPacketRecordCallbackMutex);
        cb = mPacketRecordCallback;
    }
    if (!cb || !mRecordingPacketsActive.load(std::memory_order_acquire)) return false;
    std::string normalized;
    if (direction == game::PacketDirection::Inbound
        && (id == core::protocol::PacketIds::UpdateBlock || id == core::protocol::PacketIds::UpdateBlockSynced
            || id == core::protocol::PacketIds::UpdateSubChunkBlocks)) {
        if (normalizeBlockPayload(
                id, payload, mClientLevel.load(std::memory_order_acquire), mDetourAnchors, normalized
            )) {
            payload = normalized;
        }
    }
    auto const guard    = game::currentGuard(game::activeContext());
    bool       accepted = false;
    cb({
        .guard                 = guard,
        .connectionId          = ensureConnectionId(),
        .packetId              = id,
        .direction             = direction,
        .payload               = payload,
        .serializationMode     = getPacketSerializationMode(packet, mDetourAnchors),
        .replayRequestAccepted = direction == game::PacketDirection::Outbound && isOnGameThread() ? &accepted : nullptr,
    });
    return accepted;
}

void AndroidGameRuntime::setRecordingPacketsActive(bool active) {
    mRecordingPacketsActive.store(active, std::memory_order_release);
}

void AndroidGameRuntime::setReplayIsolation(bool active, bool worldJoined, bool suppressServerSubTick) {
    bool const wasActive = mReplayIsolationActive.load(std::memory_order_acquire);
    if (!active) {
        mReplayIsolationActive.store(false, std::memory_order_release);
        mReplayWorldJoined.store(false, std::memory_order_release);
        mSuppressServerSubTick.store(false, std::memory_order_release);
        mSubChunkRequestCount.store(0u, std::memory_order_release);
        mDroppedLocalFullChunkCount.store(0u, std::memory_order_release);
        mLoggedFirstInjectFullChunk.store(false, std::memory_order_release);
        mLoggedFirstInjectSubChunk.store(false, std::memory_order_release);
        mLoggedFirstSubChunkReqBytes.store(false, std::memory_order_release);
        return;
    }
    if (!wasActive) {
        mSubChunkRequestCount.store(0u, std::memory_order_release);
        mDroppedLocalFullChunkCount.store(0u, std::memory_order_release);
        mLoggedFirstInjectFullChunk.store(false, std::memory_order_release);
        mLoggedFirstInjectSubChunk.store(false, std::memory_order_release);
        mLoggedFirstSubChunkReqBytes.store(false, std::memory_order_release);
    }
    mReplayWorldJoined.store(worldJoined, std::memory_order_release);
    mSuppressServerSubTick.store(suppressServerSubTick, std::memory_order_release);
    mReplayIsolationActive.store(true, std::memory_order_release);
}

bool AndroidGameRuntime::isPacketCaptureReady() const noexcept {
    return mHasPacketReplayHooks.load(std::memory_order_acquire) && mCreatePacketHooked.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::hasRegistryBinding() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mDetourAnchors.hasRegistryAnchors() && isPacketCaptureReady();
}

bool AndroidGameRuntime::isPacketReplayReady() const noexcept {
    return isPacketCaptureReady() && isSanePtr(mClientNetworkHandler.load(std::memory_order_acquire))
        && mHasServerNetId.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::isPacketCodecReady() const noexcept {
    auto const& a = mDetourAnchors;
    return !mStopping.load(std::memory_order_acquire) && a.packets.hasAllPacketLayouts()
        && isSaneAddr(a.vtableBinaryStream) && isSaneAddr(a.vtableReadOnlyBinaryStream) && a.packetGetIdSlot >= 0
        && a.packetReadSlot >= 0 && a.packetWriteSlot >= 0
        && (loadOrigPtr(mOrigCreatePacket) != nullptr || isCodePtrInImage(a.mcPacketsCreatePacketVa, a));
}

AndroidGameRuntime::RawSharedPtr AndroidGameRuntime::createNativePacket(uint16_t packetId) const noexcept {
    TrampolineLease lease;
    if (mStopping.load(std::memory_order_acquire)) return {};
    auto const& a      = mDetourAnchors;
    auto        create = reinterpret_cast<CreatePacketFn>(loadOrigPtr(mOrigCreatePacket));
    if (!create) {
        if (!isCodePtrInImage(a.mcPacketsCreatePacketVa, a)) return {};
        create = reinterpret_cast<CreatePacketFn>(mc::stripTag(a.mcPacketsCreatePacketVa));
    }
    auto sp = create(static_cast<int>(packetId));
    if (getPacketId(sp.ptr, a) != static_cast<int>(packetId)) {
        releaseMcSharedPtr(sp);
        return {};
    }
    return sp;
}

void AndroidGameRuntime::releaseNativeSharedPtr(RawSharedPtr& sp) noexcept { releaseMcSharedPtr(sp); }

namespace {
// AAPCS64 passes the result storage in x8. Weak ownership is released explicitly via MC.
struct McWeakPtrSret {
    void* ptr{nullptr};
    void* ctrl{nullptr};
    ~McWeakPtrSret() noexcept {}
};
static_assert(sizeof(McWeakPtrSret) == 16 && !std::is_trivially_destructible_v<McWeakPtrSret>);

bool isLiveItemRegistry(void* ptr, void* ctrl) noexcept {
    if (!isSanePtr(ptr) || !isSanePtr(ctrl)) return false;
    // libc++ stores the strong count minus one after the control block's vptr.
    auto const* owners = reinterpret_cast<int64_t const*>(static_cast<uint8_t*>(ctrl) + 8);
    return __atomic_load_n(owners, __ATOMIC_ACQUIRE) >= 0;
}

void releaseRegistryWeak(void* ctrl, uintptr_t releaseVa) noexcept {
    if (isSanePtr(ctrl)) reinterpret_cast<void (*)(void*)>(mc::stripTag(releaseVa))(ctrl);
}

bool hasLiveRegistryScope(AndroidGameAnchors const& a) noexcept {
    if (!isCodePtrInImage(a.itemRegistryGetVa, a) || !isCodePtrInImage(a.weakPtrReleaseWeakVa, a)) return false;
    auto const weak = reinterpret_cast<McWeakPtrSret (*)()>(mc::stripTag(a.itemRegistryGetVa))();
    bool const live = isLiveItemRegistry(weak.ptr, weak.ctrl);
    releaseRegistryWeak(weak.ctrl, a.weakPtrReleaseWeakVa);
    return live;
}

// The native target ID starts the serialized abilities section after variable-length item and metadata fields.
// Require a complete AddPlayer suffix so an ID repeated in metadata cannot supply arbitrary flags.
std::optional<int32_t> addPlayerAbilityGameType(std::string_view payload, int64_t targetId) {
    using core::protocol::readVarUInt;
    std::string_view const target{reinterpret_cast<char const*>(&targetId), sizeof(targetId)};
    constexpr size_t layerBytes = 2 + 2 * sizeof(uint32_t) + 3 * sizeof(float);
    auto prefix = payload;
    while (!prefix.empty()) {
        auto const pos = prefix.rfind(target);
        if (pos == std::string_view::npos) break;
        prefix = prefix.substr(0, pos + target.size() - 1); // Repeated zero bytes can overlap the target.
        auto tail = payload.substr(pos + target.size());
        if (tail.size() < 3) continue;
        tail.remove_prefix(2); // Player and command permissions
        auto const count = readVarUInt(tail).value_or(0);
        if (!count || count > 6 || count > tail.size() / layerBytes) continue;
        uint32_t active = 0;
        for (size_t i = 0; i < count; ++i) {
            uint32_t mask, values;
            std::memcpy(&mask, tail.data() + 2, sizeof(mask));
            std::memcpy(&values, tail.data() + 6, sizeof(values));
            active |= mask & values;
            tail.remove_prefix(layerBytes);
        }
        auto links = readVarUInt(tail);
        if (!links || *links > tail.size() / 9) continue;
        while (*links && readVarUInt(tail) && readVarUInt(tail) && tail.size() >= 7) {
            tail.remove_prefix(7); // Type, immediate, rider initiated, angular velocity
            --*links;
        }
        if (*links || tail.empty() || tail.front() != 0) continue; // No PassengerOfBlockArguments
        tail.remove_prefix(1);
        auto const deviceLength = readVarUInt(tail);
        if (!deviceLength || tail.size() < 4 || *deviceLength != tail.size() - 4) continue;
        // Float speed settings alone do not imply Adventure. Windows requires an enabled boolean.
        constexpr uint32_t speedFlags = (1u << 13) | (1u << 14) | (1u << 19);
        if (!(active & ~speedFlags)) return std::nullopt;
        return core::protocol::inferGameTypeFromAbilityFlags(active, active);
    }
    return std::nullopt;
}

bool matchesReplayLaunch(std::mutex& dimensionMutex, std::string const& observedLevelId) {
    auto& progress = *game::activeContext().progress;
    std::scoped_lock lock(dimensionMutex, progress.mutex);
    auto const& launch = progress.launch;
    return (launch.progress == game::NativeProgress::Pending || launch.progress == game::NativeProgress::Ready)
        && core::replay::isReplayWorldId(observedLevelId) && observedLevelId == launch.levelId;
}

std::optional<int32_t> chunkDimension(uint16_t packetId, std::string_view bytes) {
    if (packetId == core::protocol::PacketIds::FullChunkData) {
        if (auto header = core::protocol::parseLevelChunkHeader(bytes)) return header->dimension;
    } else {
        core::protocol::DecodedSubChunkPacket decoded;
        if (core::protocol::parseSubChunkPacket(bytes, decoded)) return decoded.dimension;
    }
    return std::nullopt;
}
} // namespace

void AndroidGameRuntime::captureItemRegistryOnGameThread() noexcept {
    auto const& a = mDetourAnchors;
    if (!a.hasItemRegistryScopeAnchors()) return;
    auto const weak       = reinterpret_cast<McWeakPtrSret (*)()>(mc::stripTag(a.itemRegistryGetVa))();
    void*      release    = weak.ctrl;
    bool       logCapture = false;
    if (isLiveItemRegistry(weak.ptr, weak.ctrl)) {
        std::lock_guard lock(mItemRegistryMutex);
        if (!mStopping.load(std::memory_order_acquire)) {
            auto& current = mCapturedItemRegistry;
            if (current.ptr != weak.ptr || current.ctrl != weak.ctrl) {
                release = current.ctrl;
                current = {weak.ptr, weak.ctrl};
            }
            logCapture = !mLoggedItemRegistryCapture.exchange(true, std::memory_order_relaxed);
        }
    }
    releaseRegistryWeak(release, a.weakPtrReleaseWeakVa);
    if (logCapture) log::info(game::activeContext(), "AndroidGameRuntime: captured ItemRegistry on game thread");
}

void AndroidGameRuntime::releaseCapturedItemRegistry() noexcept {
    RawWeakPtr old;
    {
        std::lock_guard lock(mItemRegistryMutex);
        old = std::exchange(mCapturedItemRegistry, RawWeakPtr{});
    }
    releaseRegistryWeak(old.ctrl, mDetourAnchors.weakPtrReleaseWeakVa);
}

AndroidGameRuntime::ScopedCapturedItemRegistry::ScopedCapturedItemRegistry(AndroidGameRuntime const& runtime) noexcept {
    auto const& a = runtime.mDetourAnchors;
    if (hasLiveRegistryScope(a)) return;
    std::lock_guard lock(runtime.mItemRegistryMutex);
    auto const&     weak = runtime.mCapturedItemRegistry;
    if (!isLiveItemRegistry(weak.ptr, weak.ctrl)) return;
    if (!isCodePtrInImage(a.scopedItemRegistryCtorVa, a) || !isCodePtrInImage(a.scopedItemRegistryDtorVa, a)) {
        return;
    }
    using Ctor = void (*)(void*, RawWeakPtr const*);
    reinterpret_cast<Ctor>(mc::stripTag(a.scopedItemRegistryCtorVa))(mScopeBuf, &weak);
    mDtor = reinterpret_cast<void (*)(void*)>(mc::stripTag(a.scopedItemRegistryDtorVa));
}

AndroidGameRuntime::ScopedCapturedItemRegistry::~ScopedCapturedItemRegistry() noexcept {
    if (mDtor) mDtor(mScopeBuf);
}

bool AndroidGameRuntime::readNativePacket(void* pkt, std::string_view payload) const noexcept {
    ScopedCapturedItemRegistry registry(*this);
    auto const&                a = mDetourAnchors;
    if (mStopping.load(std::memory_order_acquire) || !isSaneAddr(a.vtableReadOnlyBinaryStream)) return false;
    if (getPacketId(pkt, a) == core::protocol::PacketIds::ItemRegistryPacket && !hasLiveRegistryScope(a)) return false;
    auto const readFnVa = resolveInstanceVtableFn(pkt, a.packetReadSlot, 0, a);
    if (!readFnVa) return false;
    McReadOnlyBinaryStream robs{};
    robs.vptr           = mc::stripTag(a.vtableReadOnlyBinaryStream);
    robs.mView          = payload.empty() ? std::string_view("", 0) : payload;
    RawResult const res = reinterpret_cast<PacketReadFn>(readFnVa)(pkt, &robs);
    return ((res.bytes[0x40] & 1u) != 0u) && !robs.mHasOverflowed && robs.mReadPointer == payload.size();
}

std::string AndroidGameRuntime::writeNativePacket(void const* pkt) const {
    ScopedCapturedItemRegistry registry(*this);
    return serializePacket(pkt, mDetourAnchors, mMcDeleteFn.load(std::memory_order_acquire));
}

void* AndroidGameRuntime::mcNewFn() const noexcept { return mMcNewFn.load(std::memory_order_acquire); }
void* AndroidGameRuntime::mcDeleteFn() const noexcept { return mMcDeleteFn.load(std::memory_order_acquire); }

bool AndroidGameRuntime::injectPacketOnGameThread(uint16_t packetId, std::string_view payload) {
    TrampolineLease lease;
    if (mStopping.load(std::memory_order_acquire) || !isPacketReplayReady()) {
        return false;
    }

    auto origCreatePacket = reinterpret_cast<CreatePacketFn>(loadOrigPtr(mOrigCreatePacket));
    if (!origCreatePacket) {
        return false;
    }

    void*                                        clientNetHandler = nullptr;
    std::array<uint8_t, kNetworkIdentifierBytes> netIdBuf{};
    {
        std::lock_guard lock(mNetCaptureMutex);
        if (!mHasServerNetId.load(std::memory_order_acquire)) {
            return false;
        }
        clientNetHandler = mClientNetworkHandler.load(std::memory_order_acquire);
        if (!isSanePtr(clientNetHandler)) {
            return false;
        }
        netIdBuf = mCapturedServerNetId;
    }

    AndroidGameAnchors const& a = mDetourAnchors;
    if (a.packetHandlerOff < 0 || a.packetReadSlot < 0 || a.dispatcherHandleSlot < 0
        || !isSaneAddr(a.vtableReadOnlyBinaryStream)) {
        return false;
    }

    ScopedMcSharedPtr pktGuard(origCreatePacket(static_cast<int>(packetId)));
    void*             pkt = pktGuard.sp.ptr;
    if (!isSanePtr(pkt)) {
        return false;
    }

    void const* origHandler = readField<void const*>(pkt, a.packetHandlerOff);
    if (!isSanePtr(origHandler)) {
        return false;
    }
    if (readField<void const*>(origHandler, 0) == static_cast<void const*>(kProxyDispatcherVtable)) {
        auto const* proxy = static_cast<ProxyDispatcher const*>(origHandler);
        origHandler       = proxy->origHandler;
        writeField<void const*>(pkt, a.packetHandlerOff, origHandler);
        if (!isSanePtr(origHandler)) {
            return false;
        }
    }

    uintptr_t const pktVt = readField<uintptr_t>(pkt, 0);
    if (!isSaneAddr(pktVt)) {
        return false;
    }
    uintptr_t const readFnVa =
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(pktVt)), a.packetReadSlot * 8);
    if (!isCodePtrInImage(readFnVa, a)) {
        return false;
    }

    uintptr_t const handlerVt = readField<uintptr_t>(origHandler, 0);
    if (!isSaneAddr(handlerVt)) {
        return false;
    }
    uintptr_t const handleFnVa =
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(handlerVt)), a.dispatcherHandleSlot * 8);
    if (!isCodePtrInImage(handleFnVa, a)) {
        return false;
    }

    McReadOnlyBinaryStream robs{};
    robs.vptr           = mc::stripTag(a.vtableReadOnlyBinaryStream);
    robs.mView          = payload.empty() ? std::string_view("", 0) : payload;
    robs.mReadPointer   = 0;
    robs.mHasOverflowed = false;

    ScopedCapturedItemRegistry registry(*this);
    if (packetId == core::protocol::PacketIds::ItemRegistryPacket && !hasLiveRegistryScope(a)) return false;
    RawResult const res = reinterpret_cast<PacketReadFn>(mc::stripTag(readFnVa))(pkt, &robs);
    bool const readOk   = ((res.bytes[0x40] & 1u) != 0u) && !robs.mHasOverflowed && robs.mReadPointer == payload.size();
    if (packetId == core::protocol::PacketIds::FullChunkData
        && !mLoggedFirstInjectFullChunk.exchange(true, std::memory_order_acq_rel)) {
        log::info(
            game::activeContext(),
            "AndroidGameRuntime: first inject FullChunkData id={} payload={} readOk={} readPtr={} overflow={}",
            packetId,
            payload.size(),
            readOk,
            robs.mReadPointer,
            robs.mHasOverflowed
        );
    } else if (packetId == core::protocol::PacketIds::SubChunkPacket
               && !mLoggedFirstInjectSubChunk.exchange(true, std::memory_order_acq_rel)) {
        log::info(
            game::activeContext(),
            "AndroidGameRuntime: first inject SubChunkPacket id={} payload={} readOk={} readPtr={} overflow={}",
            packetId,
            payload.size(),
            readOk,
            robs.mReadPointer,
            robs.mHasOverflowed
        );
    }
    if (!readOk) {
        uint64_t const failCount = mInjectReadFailCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (failCount <= 8u || (failCount % 100u) == 0u) {
            log::warn(
                game::activeContext(),
                "AndroidGameRuntime: injectPacket read failed id={} bytes={} readPtr={} overflow={} count={}",
                packetId,
                payload.size(),
                robs.mReadPointer,
                robs.mHasOverflowed,
                failCount
            );
        }
        return false;
    }

    auto* const    packetBase    = reinterpret_cast<uint8_t*>(pkt);
    auto const     startCacheGen = cacheGeneration.load(std::memory_order_acquire);
    auto const     startSession  = mWorldSessionId.load(std::memory_order_acquire);
    SkinCache::Batch skins;
    NameCache::Batch names;
    uint64_t metadataRuntimeId{};
    std::optional<core::protocol::AddPlayerHeader> spawn;
    if (packetId == core::protocol::PacketIds::SetActorData) {
        auto bytes = payload;
        metadataRuntimeId = core::protocol::readVarUInt(bytes).value_or(0);
    } else if (packetId == core::protocol::PacketIds::AddPlayer) {
        spawn = core::protocol::parseAddPlayerHeader(payload);
        if (!spawn && a.packets.addPlayerUuidOff >= 0 && a.packets.addPlayerRuntimeIdOff >= 0) {
            spawn.emplace().runtimeId = readField<uint64_t>(packetBase, a.packets.addPlayerRuntimeIdOff);
            if (a.packets.addPlayerNameOff >= 0) spawn->name = viewMcLibcxxString(packetBase + a.packets.addPlayerNameOff);
        }
        if (spawn && a.packets.addPlayerUuidOff >= 0)
            spawn->uuid = readField<PlayerUuid>(packetBase, a.packets.addPlayerUuidOff);
    }
    if (packetId == core::protocol::PacketIds::AddPlayer && a.packets.addPlayerGameTypeOff >= 0) {
        auto* const field = packetBase + a.packets.addPlayerGameTypeOff;
        int32_t gt;
        std::memcpy(&gt, field, sizeof(gt));
        if (!core::protocol::isExplicitPlayerGameType(gt)) {
            if (a.packets.addPlayerTargetUniqueIdOff >= 0) {
                auto const targetId = readField<int64_t>(packetBase, a.packets.addPlayerTargetUniqueIdOff);
                gt = addPlayerAbilityGameType(payload, targetId).value_or(gt);
            }
            gt = core::protocol::resolvePlayerGameType(gt, replayDefaultGameType());
            std::memcpy(field, &gt, sizeof(gt));
        }
    } else if (packetId == core::protocol::PacketIds::PlayerList) {
        if (!preparePlayerList(*this, packetBase, a, skins, names)) return false;
    } else if (packetId == core::protocol::PacketIds::PlayerSkin) {
        // Ignore a malformed update without replacing the previous valid skin.
        if (!hasUsableReplaySkin(payload, a)) return true;
        if (setPlayerSkinTrustedInPlaceStatus(packetBase, a.packets, true) == core::protocol::PacketTransformStatus::Invalid
            || !retainReplaySkin(skins, packetBase, a.packets.playerSkinUuidOff, a.packets.playerSkinRefOff, a))
            return false;
    } else if (packetId == core::protocol::PacketIds::PlayerEquipment) {
        // Pre-dispatch hotbar observation on the already-decoded packet (reuses TLS EquipmentObservation).
        auto const& p = a.packets;
        if (p.mobEquipmentRuntimeIdOff >= 0 && p.mobEquipmentSelectedSlotOff >= 0
            && p.mobEquipmentContainerIdOff >= 0) {
            auto const runtimeId    = readField<std::uint64_t>(packetBase, p.mobEquipmentRuntimeIdOff);
            auto const selectedSlot = readField<std::int32_t>(packetBase, p.mobEquipmentSelectedSlotOff);
            auto const containerId  = readField<std::uint8_t>(packetBase, p.mobEquipmentContainerIdOff);
            if (core::replay::shouldObserveReplayHotbarSlot(packetId, containerId, selectedSlot)) {
                core::replay::PacketStreamer::observeEntityHotbarSlot(
                    runtimeId,
                    static_cast<std::uint8_t>(selectedSlot)
                );
            }
        }
    }

    {
        ScopedAtomicPtr injectingGuard(mInjectingPacket, pkt);
        reinterpret_cast<DispatcherHandleFn>(mc::stripTag(handleFnVa))(
            origHandler,
            netIdBuf.data(),
            clientNetHandler,
            &pktGuard.sp
        );
    }
    auto liveLevel = [this] { return mClientLevel.load(std::memory_order_acquire); };
    auto liveCi    = [this] { return mClientInstance.load(std::memory_order_acquire); };
    if (spawn) {
        if (cacheStillCurrent(*this, startCacheGen, startSession)) {
            finishPlayerSpawn(*this, liveLevel, liveCi, *spawn, startCacheGen, startSession);
        }
    } else if (!skins.empty() || !names.empty()) {
        if (cacheStillCurrent(*this, startCacheGen, startSession)) {
            finishPlayerBatch(*this, liveLevel, liveCi, mcDeleteFn(), a, skins, names, startCacheGen, startSession);
        }
    } else if (metadataRuntimeId) {
        if (!cacheStillCurrent(*this, startCacheGen, startSession)) return true;
        auto const initial = findLiveReplayRemotePlayer(*this, liveLevel(), liveCi(), metadataRuntimeId, a);
        if (initial.player) {
            auto const targetUuid = initial.uuid;
            // SetActorData queues into AssignSynchedActorDataComponent, which stays stale while replay is paused.
            if (isCodePtrInImage(a.entitySetStatusFlagVa, a)) {
                auto const duplicate = [&]() noexcept -> std::optional<bool> {
                    // 0 = unknown, 1 = false, 2 = true. Game wire format is fixed per process.
                    static std::atomic<std::uint8_t> cached{0};
                    auto const                       state = cached.load(std::memory_order_acquire);
                    if (state != 0) return state == 2;
                    try {
                        bool const dup = game::world::internal::duplicateDataItemType(*this);
                        cached.store(dup ? 2u : 1u, std::memory_order_release);
                        return dup;
                    } catch (...) {
                        return std::nullopt;
                    }
                }();
                if (auto const flags = duplicate ? core::protocol::parseActorFlagsBoth(payload, *duplicate)
                                                 : std::nullopt) {
                    auto const setStatusFlag =
                        reinterpret_cast<void (*)(void*, int, bool)>(mc::stripTag(a.entitySetStatusFlagVa));
                    auto* const entity = static_cast<std::byte*>(initial.player) + sizeof(void*);
                    if (flags->low) {
                        auto const low = *flags->low;
                        setStatusFlag(
                            entity,
                            static_cast<int>(core::protocol::kActorFlagOnFire),
                            (low & (std::uint64_t{1} << core::protocol::kActorFlagOnFire)) != 0
                        );
                        setStatusFlag(
                            entity,
                            static_cast<int>(core::protocol::kActorFlagUsingItem),
                            (low & core::protocol::kActorFlagUsingItemMask) != 0
                        );
                        setStatusFlag(
                            entity,
                            static_cast<int>(core::protocol::kActorFlagSneaking),
                            (low & (std::uint64_t{1} << core::protocol::kActorFlagSneaking)) != 0
                        );
                        setStatusFlag(
                            entity,
                            static_cast<int>(core::protocol::kActorFlagSprinting),
                            (low & (std::uint64_t{1} << core::protocol::kActorFlagSprinting)) != 0
                        );
                        setStatusFlag(
                            entity,
                            static_cast<int>(core::protocol::kActorFlagSwimming),
                            (low & (std::uint64_t{1} << core::protocol::kActorFlagSwimming)) != 0
                        );
                        setStatusFlag(
                            entity,
                            static_cast<int>(core::protocol::kActorFlagGliding),
                            (low & (std::uint64_t{1} << core::protocol::kActorFlagGliding)) != 0
                        );
                    }
                    if (flags->high) {
                        auto const high = *flags->high;
                        setStatusFlag(
                            entity,
                            static_cast<int>(core::protocol::kActorFlagBlocking),
                            (high & (std::uint64_t{1} << (core::protocol::kActorFlagBlocking - 64))) != 0
                        );
                        setStatusFlag(
                            entity,
                            static_cast<int>(core::protocol::kActorFlagTransitionBlocking),
                            (high & (std::uint64_t{1} << (core::protocol::kActorFlagTransitionBlocking - 64))) != 0
                        );
                        bool const sleeping =
                            (high & (std::uint64_t{1} << (core::protocol::kActorFlagSleeping - 64))) != 0;
                        setStatusFlag(
                            entity,
                            static_cast<int>(core::protocol::kActorFlagSleeping),
                            sleeping
                        );
                        mc::syncPlayerSleepingState(*this, initial.player, sleeping);
                        setStatusFlag(
                            entity,
                            static_cast<int>(core::protocol::kActorFlagCrawling),
                            (high & (std::uint64_t{1} << (core::protocol::kActorFlagCrawling - 64))) != 0
                        );
                    }
                }
            }
            if (!cacheStillCurrent(*this, startCacheGen, startSession)) return true;
            // Re-fetch before restoring nametag (never hold raw Actor* across native calls).
            auto const refreshed = findLiveReplayRemotePlayer(*this, liveLevel(), liveCi(), metadataRuntimeId, a);
            if (!refreshed.player || refreshed.uuid != targetUuid) return true;
            core::protocol::AddPlayerHeader repair{};
            repair.runtimeId = metadataRuntimeId;
            repair.uuid      = refreshed.uuid;
            repair.name      = lookupReplayPlayerName(refreshed.uuid);
            game::world::restoreReplayNametag(*this, refreshed.player, repair);
        }
    }
    return true;
}

void AndroidGameRuntime::onLoopbackSend(void* sender, void* packet) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire)) {
        {
            std::lock_guard lock(mDimensionMutex);
            if (!mStopping.load()) mLoopbackSender = sender;
        }
        mObservedPackets.fetch_add(1u, std::memory_order_relaxed);
        mPacketsSinceTick.fetch_add(1u, std::memory_order_relaxed);

        bool const isolating   = mReplayIsolationActive.load(std::memory_order_acquire);
        bool const replayWorld = isolating && isSanePtr(packet)
                              && matchesReplayLaunch(mDimensionMutex, mObservedLevelId);
        if (replayWorld) {
            int const rawPacketId = getPacketId(packet, mDetourAnchors);
            if (rawPacketId >= 0 && rawPacketId <= 0xFFFF) {
                auto const packetId = static_cast<uint16_t>(rawPacketId);
                if (packetId == core::protocol::PacketIds::SubChunkRequestPacket) {
                    core::protocol::ReplayOutboundContext context;
                    uint64_t const n         = mSubChunkRequestCount.fetch_add(1u, std::memory_order_acq_rel) + 1u;
                    bool           oversized = false;
                    std::string    payload   = serializePacket(
                        packet,
                        mDetourAnchors,
                        mMcDeleteFn.load(std::memory_order_acquire),
                        &oversized
                    );
                    if (oversized) {
                        warnOversizedPacket(packetId);
                    } else if (!payload.empty()) {
                        if (!mLoggedFirstSubChunkReqBytes.exchange(true, std::memory_order_acq_rel)) {
                            static constexpr char kHex[]     = "0123456789abcdef";
                            std::size_t const     previewLen = std::min<std::size_t>(payload.size(), 20u);
                            std::string           hexPreview;
                            hexPreview.reserve(previewLen * 3u);
                            for (std::size_t i = 0; i < previewLen; ++i) {
                                if (i > 0) {
                                    hexPreview.push_back(' ');
                                }
                                auto const b = static_cast<uint8_t>(payload[i]);
                                hexPreview.push_back(kHex[(b >> 4) & 0x0Fu]);
                                hexPreview.push_back(kHex[b & 0x0Fu]);
                            }
                            log::info(
                                game::activeContext(),
                                "AndroidGameRuntime: first SubChunkRequestPacket bytes={} head=[{}]",
                                payload.size(),
                                hexPreview
                            );
                        }
                        if (publishPacket(packetId, game::PacketDirection::Outbound, payload, packet)) {
                            context.delivery = core::protocol::ReplayRequestDelivery::ServedByReplay;
                        }
                    }
                    if (n <= 5u || (n % 25u) == 0u) {
                        log::info(
                            game::activeContext(),
                            "AndroidGameRuntime: intercepted SubChunkRequestPacket #{} during replay",
                            n
                        );
                    }
                    auto& ctx = game::activeContext();
                    context.replayActive           = isolating;
                    context.worldJoined            = mReplayWorldJoined.load(std::memory_order_acquire);
                    context.matchesReplayWorld     = replayWorld;
                    context.waitingForDimensionAck = mLocalDimensionWaitingForAck.load(std::memory_order_acquire);
                    {
                        std::lock_guard lock(ctx.mutex);
                        context.dimensionTransitionPending = ctx.simulation.dimensionTransitionPending;
                    }
                    if (core::protocol::shouldDropClientToServerPacketDuringReplay(packetId, context)) return;
                }
                if (packetId == core::protocol::PacketIds::CommandRequest) {
                    bool        oversized = false;
                    std::string payload   = serializePacket(
                        packet,
                        mDetourAnchors,
                        mMcDeleteFn.load(std::memory_order_acquire),
                        &oversized
                    );
                    if (!oversized && !payload.empty()) {
                        if (auto const command = decodeCommandRequestCommand(payload)) {
                            auto&                             ctx = game::activeContext();
                            core::replay::ReplayCommandResult result;
                            {
                                std::lock_guard lock(ctx.mutex);
                                if (auto* editor = ctx.editorContext) {
                                    auto const state = editor->snapshot();
                                    if (state.replayVisible) {
                                        result = core::replay::dispatchReplayCommand(
                                            *command,
                                            buildReplayCommandTargets(state)
                                        );
                                        if (result.handled && result.ok) {
                                            if (result.showAll) {
                                                editor->submit({state::EditorActionType::ShowAllEntities});
                                            } else {
                                                state::EditorAction action{state::EditorActionType::SetEntityHidden};
                                                action.entityKeys = result.targetKeys;
                                                action.value      = result.setHidden;
                                                editor->submit(std::move(action));
                                            }
                                        }
                                    }
                                }
                            }
                            if (result.handled) {
                                log::info(
                                    ctx,
                                    "AndroidGameRuntime: replay command '{}' -> ok={} {}",
                                    *command,
                                    result.ok,
                                    result.message
                                );
                                std::string textPayload = encodeRawTextPacket(result.message);
                                if (isOnGameThread()) {
                                    (void)injectPacketOnGameThread(core::protocol::PacketIds::Text, textPayload);
                                } else {
                                    enqueueGameThreadCallback([this, textPayload = std::move(textPayload)] {
                                        (void)injectPacketOnGameThread(core::protocol::PacketIds::Text, textPayload);
                                    });
                                }
                                return;
                            }
                        }
                    }
                }
            }
        }
    }

    auto orig = reinterpret_cast<LoopbackSendFn>(loadOrigPtr(mOrigLoopbackSend));
    if (orig) {
        orig(sender, packet);
    }
}

void const* AndroidGameRuntime::getOrCreateProxyDispatcher(void const* origHandler) {
    if (!mProxyRegistry || !isSanePtr(origHandler)) {
        return nullptr;
    }

    {
        std::shared_lock readLock(mProxyRegistry->mutex);
        auto const       it = mProxyRegistry->byOriginal.find(origHandler);
        if (it != mProxyRegistry->byOriginal.end()) {
            return it->second;
        }
    }

    AndroidGameAnchors const& a = mDetourAnchors;
    if (a.packetHandlerOff < 0 || a.dispatcherHandleSlot < 0) {
        return nullptr;
    }
    uintptr_t const vt = readField<uintptr_t>(origHandler, 0);
    if (!isSaneAddr(vt)) {
        return nullptr;
    }
    uintptr_t const handleFnVa =
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(vt)), a.dispatcherHandleSlot * 8);
    if (!isCodePtrInImage(handleFnVa, a)) {
        return nullptr;
    }

    std::unique_lock writeLock(mProxyRegistry->mutex);
    auto const       it = mProxyRegistry->byOriginal.find(origHandler);
    if (it != mProxyRegistry->byOriginal.end()) {
        return it->second;
    }

    ProxyDispatcher& created = mProxyRegistry->storage.emplace_back(
        ProxyDispatcher{
            kProxyDispatcherVtable,
            origHandler,
            reinterpret_cast<DispatcherHandleFn>(mc::stripTag(handleFnVa)),
            a.packetHandlerOff,
        }
    );
    mProxyRegistry->byOriginal.emplace(origHandler, &created);
    return &created;
}

uintptr_t AndroidGameRuntime::getOrCreateProxyPacketVtable(uintptr_t origVtable) {
    auto const& a    = mDetourAnchors;
    int const   slot = a.packetReadWithCtxSlot;
    if (!mProxyRegistry || slot < 0 || slot >= ProxyPacketVtable::kCapacity || !isSaneAddr(origVtable)) return 0;

    auto& registry = *mProxyRegistry;
    {
        std::shared_lock lock(registry.mutex);
        auto const       it = registry.packetByOriginal.find(origVtable);
        if (it != registry.packetByOriginal.end()) return reinterpret_cast<uintptr_t>(it->second->slots);
        if (registry.packetVtables.contains(origVtable)) return 0;
    }

    auto const* origSlots = reinterpret_cast<uintptr_t const*>(mc::stripTag(origVtable));
    int         count     = 0;
    while (count < ProxyPacketVtable::kCapacity && isCodePtrInImage(origSlots[count], a)) ++count;
    if (count <= slot) return 0;

    std::unique_lock lock(registry.mutex);
    auto const       it = registry.packetByOriginal.find(origVtable);
    if (it != registry.packetByOriginal.end()) return reinterpret_cast<uintptr_t>(it->second->slots);

    auto& created             = registry.packetTables.emplace_back();
    created.origVtable        = origVtable;
    created.origReadWithCtxFn = reinterpret_cast<PacketReadWithCtxFn>(mc::stripTag(origSlots[slot]));
    created.offsetToTop       = origSlots[-2];
    created.typeInfo          = origSlots[-1];
    std::copy_n(origSlots, count, created.slots);
    created.slots[slot] = reinterpret_cast<uintptr_t>(&ProxyRegistry::proxyPacketReadWithCtx);
    auto const vt       = reinterpret_cast<uintptr_t>(created.slots);
    registry.packetByOriginal.emplace(origVtable, &created);
    registry.packetVtables.emplace(vt);
    return vt;
}

void AndroidGameRuntime::clearCapturedNetworkState() {
    {
        std::lock_guard lock(packetReads.mutex);
        packetReads.entries.clear();
        packetReads.fifo.clear();
    }
    {
        std::lock_guard lock(mNetCaptureMutex);
        mHasServerNetId.store(false, std::memory_order_release);
        mClientNetworkHandler.store(nullptr, std::memory_order_release);
        mCapturedServerNetId.fill(0);
    }
    clearBlockPickState();
    mc::clearPlayerSleepingStateCache();
}

AndroidGameRuntime::RawSharedPtr AndroidGameRuntime::onCreatePacket(int packetId) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto orig = reinterpret_cast<CreatePacketFn>(loadOrigPtr(mOrigCreatePacket));
    if (!orig) {
        return {};
    }

    RawSharedPtr sp = orig(packetId);
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(sp.ptr)) {
        return sp;
    }

    // A new allocation may reuse the address of an abandoned read.
    packetReads.take(sp.ptr);
    int32_t const handlerOff = mDetourAnchors.packetHandlerOff;
    if (handlerOff < 0) {
        return sp;
    }

    void const* origHandler = readField<void const*>(sp.ptr, handlerOff);
    if (!isSanePtr(origHandler)) {
        return sp;
    }
    if (readField<void const*>(origHandler, 0) == static_cast<void const*>(kProxyDispatcherVtable)) {
        return sp;
    }

    void const* proxy = getOrCreateProxyDispatcher(origHandler);
    if (proxy != nullptr) {
        writeField<void const*>(sp.ptr, handlerOff, proxy);
        // Install before dispatch so the original wire bytes survive native decoding.
        if (auto const proxyVt = getOrCreateProxyPacketVtable(readField<uintptr_t>(sp.ptr, 0))) {
            writeField(sp.ptr, 0, proxyVt);
        }
    }
    return sp;
}

void AndroidGameRuntime::onProxyHandle(void const* dispatcher, void const* netId, void* callback, RawSharedPtr* pktSp) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!isSanePtr(dispatcher)) {
        return;
    }
    auto const* self = static_cast<ProxyDispatcher const*>(dispatcher);
    void*       pkt  = (isSanePtr(pktSp) && isSanePtr(pktSp->ptr)) ? pktSp->ptr : nullptr;

    // Packets dispatched without a read still have the temporary vtable.
    if (pkt && mProxyRegistry) {
        auto const       vt = readField<uintptr_t>(pkt, 0);
        std::shared_lock lock(mProxyRegistry->mutex);
        if (mProxyRegistry->packetVtables.contains(vt)) {
            if (auto const* proxy = ProxyRegistry::fromSlots(vt)) writeField(pkt, 0, proxy->origVtable);
        }
    }
    auto read = packetReads.take(pkt);

    // Always restore the original handler first so downstream code observes the real singleton.
    if (pkt != nullptr && self->handlerOff >= 0) {
        writeField<void const*>(pkt, self->handlerOff, self->origHandler);
    }

    auto forward = [&]() {
        if (self->origHandleFn != nullptr) {
            self->origHandleFn(self->origHandler, netId, callback, pktSp);
        }
    };

    if (mStopping.load(std::memory_order_acquire) || pkt == nullptr || !isSanePtr(callback)) {
        forward();
        return;
    }

    AndroidGameAnchors const& a        = mDetourAnchors;
    uintptr_t const           cbVtable = readField<uintptr_t>(callback, 0);
    bool const                isClientHandler =
        (a.vtableClientNetworkHandler != 0) && (mc::stripTag(cbVtable) == mc::stripTag(a.vtableClientNetworkHandler));
    if (!isClientHandler) {
        forward();
        return;
    }

    if (isSanePtr(netId)
        && (mClientNetworkHandler.load(std::memory_order_acquire) != callback
            || !mHasServerNetId.load(std::memory_order_acquire))) {
        std::lock_guard lock(mNetCaptureMutex);
        std::memcpy(mCapturedServerNetId.data(), netId, kNetworkIdentifierBytes);
        mClientNetworkHandler.store(callback, std::memory_order_release);
        mHasServerNetId.store(true, std::memory_order_release);
    }

    bool const isInjected = (pkt == mInjectingPacket.load(std::memory_order_acquire));
    bool const isolating  = mReplayIsolationActive.load(std::memory_order_acquire);
    bool const recording  = mRecordingPacketsActive.load(std::memory_order_acquire);

    bool const observeIdentity = a.packets.hasStartGameWorldIdentity();
    if (!isInjected) {
        int const rawPacketId = getPacketId(pkt, a);
        if (rawPacketId >= 0 && rawPacketId <= 0xFFFF) {
            auto const packetId = static_cast<uint16_t>(rawPacketId);

            // StartGame can arrive before recording or replay isolation is enabled.
            if (observeIdentity && packetId == core::protocol::PacketIds::StartGame) {
                auto const* bytes              = static_cast<uint8_t const*>(pkt);
                auto const  levelId            = viewMcLibcxxString(bytes + a.packets.startGameLevelIdOff);
                auto const  worldName          = viewMcLibcxxString(bytes + a.packets.startGameLevelNameOff);
                auto        truncatedLevelId   = core::utils::truncateUtf8Bytes(levelId, 256);
                auto        truncatedWorldName = core::utils::truncateUtf8Bytes(worldName, 256);
                std::lock_guard lock(mDimensionMutex);
                mObservedLevelId   = std::move(truncatedLevelId);
                mObservedWorldName = std::move(truncatedWorldName);
            }

            // The pack handshake precedes StartGame, so there is no observed replay level ID yet.
            bool const infoPacket = packetId == core::protocol::PacketIds::ResourcePacksInfo;
            if (isolating && !mReplayWorldJoined.load(std::memory_order_acquire)
                && (infoPacket || packetId == core::protocol::PacketIds::ResourcePackStack)) {
                std::shared_ptr<ReplayPackSnapshot const> packs;
                std::shared_ptr<ScopedMcSharedPtr> stack;
                {
                    std::lock_guard lock(mReplayLaunchMutex);
                    if (mReplayLaunchActive && mReplayEnableServerResourcePacks && mReplayPacks
                        && mReplayPacks->generation == mReplayLaunchGeneration) {
                        packs = mReplayPacks;
                        stack = std::move(mPendingReplayStack);
                    }
                }
                if (packs && self->origHandleFn && isSanePtr(self->origHandler)) {
                    ScopedMcSharedPtr info{RawSharedPtr{}};
                    if (infoPacket) {
                        // Decode both before advertising any packs. A new info invalidates any previous stack.
                        stack.reset();
                        auto decode = [&](uint16_t id, std::string_view bytes, ScopedMcSharedPtr& out) {
                            out.sp = createNativePacket(id);
                            return isSanePtr(out.sp.ptr) && readNativePacket(out.sp.ptr, bytes);
                        };
                        std::string_view failure;
                        try {
                            stack = std::make_shared<ScopedMcSharedPtr>(RawSharedPtr{});
                            if (!isPacketCodecReady()) failure = "packet codec unavailable";
                            else if (!decode(packetId, packs->info, info)) failure = "ResourcePacksInfo decode failed";
                            else if (!decode(core::protocol::PacketIds::ResourcePackStack, packs->stack, *stack))
                                failure = "ResourcePackStack decode failed";
                        } catch (...) {
                            failure = "resource pack pair decode threw";
                        }
                        if (!failure.empty()) {
                            log::warn(
                                game::activeContext(),
                                "AndroidGameRuntime: {}; forwarding original pack handshake (generation {})",
                                failure,
                                packs->generation
                            );
                            stack.reset();
                        }
                    }
                    if (stack) {
                        bool current;
                        {
                            std::lock_guard lock(mReplayLaunchMutex);
                            current = mReplayPacks == packs && mReplayIsolationActive.load(std::memory_order_acquire)
                                && !mReplayWorldJoined.load(std::memory_order_acquire);
                            if (current && infoPacket) mPendingReplayStack = stack;
                        }
                        if (current) {
                            auto& replacement = infoPacket ? info.sp : stack->sp;
                            ScopedAtomicPtr injectingGuard(mInjectingPacket, replacement.ptr);
                            self->origHandleFn(self->origHandler, netId, callback, &replacement);
                            return;
                        }
                    }
                }
            }

            if (isolating && matchesReplayLaunch(mDimensionMutex, mObservedLevelId)) {
                bool const customRuntime = packetId == core::protocol::PacketIds::CustomRuntimePacket;
                bool const worldJoined   = mReplayWorldJoined.load(std::memory_order_acquire);
                if (!worldJoined) {
                    if (packetId == core::protocol::PacketIds::StartGame) {
                        // Nested packets must not take the late-isolation path during native setup.
                        uint64_t generation;
                        {
                            std::lock_guard lock(mReplayLaunchMutex);
                            generation = mReplayLaunchGeneration;
                            mStartGameDispatchBlocked = true;
                        }
                        if (!self->origHandleFn || !isSanePtr(self->origHandler)) {
                            log::warn(
                                game::activeContext(),
                                "AndroidGameRuntime: cannot forward StartGame: invalid original handler"
                            );
                            return;
                        }
                        self->origHandleFn(self->origHandler, netId, callback, pktSp);
                        {
                            std::lock_guard lock(mReplayLaunchMutex);
                            if (generation != mReplayLaunchGeneration) return;
                            mStartGameDispatchBlocked = false;
                        }
                        beginRecordedCustomBlocks();
                        applyRecordedCustomBlocks(nullptr);
                        return;
                    }
                    if (!hasPendingCustomBlocks() && hasRecordedStartGame()) {
                        beginRecordedCustomBlocks();
                    }
                    if (hasPendingCustomBlocks()) {
                        applyRecordedCustomBlocks(nullptr);
                    }
                }
                if (customRuntime && worldJoined && (!read.valid || read.bytes.empty()) && !read.oversized) {
                    read.bytes =
                        serializePacket(pkt, a, mMcDeleteFn.load(std::memory_order_acquire), &read.oversized);
                    if (!read.oversized && !read.bytes.empty()) {
                        read.valid = true;
                    }
                }
                bool nonSpectator = false;
                if (packetId == core::protocol::PacketIds::MovePlayer
                    || packetId == core::protocol::PacketIds::CorrectPlayerMovePredictionPacket) {
                    auto& ctx = game::activeContext();
                    auto const session = game::client::sessionState(ctx);
                    std::lock_guard lock(ctx.mutex);
                    nonSpectator = playback::core::replay::isNonSpectatorInteractiveSession(session, ctx.simulation);
                }
                core::protocol::ReplayPacketIsolationContext context;
                context.replayActive                  = isolating;
                context.worldJoined                   = worldJoined;
                context.dimensionTransitionPending    = mLocalDimensionWaitingForAck.load(std::memory_order_acquire);
                context.injected                      = isInjected;
                context.customRuntimeRegistration     = customRuntime && !read.oversized
                                                     && playback::packet::isLeviLaminaRegisterPacket(read.bytes);
                context.recordedItemRegistryAvailable = hasRecordedItemRegistry();
                context.filterMovementPackets         = !nonSpectator;
                context.dropLocalServerWorldPackets   = true;
                if (packetId == core::protocol::PacketIds::FullChunkData
                    || packetId == core::protocol::PacketIds::SubChunkPacket) {
                    auto& ctx = game::activeContext();
                    auto const liveSession = worldSessionId();
                    core::protocol::ReplayTransitionChunkTarget target;
                    {
                        std::scoped_lock lock(ctx.mutex, ctx.progress->mutex);
                        target = core::protocol::replayTransitionChunkTarget(
                            ctx.progress->dimension,
                            liveSession,
                            ctx.simulation.dimensionTransitionPending,
                            context.dimensionTransitionPending
                        );
                    }
                    // Decode outside the state locks and only while a matching transition needs terrain.
                    if (target.dimension && !read.valid && !read.oversized && !read.decodedWithoutCapture) {
                        read.bytes =
                            serializePacket(pkt, a, mMcDeleteFn.load(std::memory_order_acquire), &read.oversized);
                        read.valid = !read.bytes.empty() && !read.oversized;
                    }
                    context.transitionChunkAllowed = target.dimension && read.valid && !read.oversized
                        && target.allows(chunkDimension(packetId, read.bytes)) && worldSessionId() == liveSession;
                }
                if (packetId == core::protocol::PacketIds::ContainerClose) {
                    if (a.packets.hasContainerClosePacketLayout()) {
                        context.containerCloseIsAck =
                            readField<uint8_t>(pkt, a.packets.containerCloseServerInitiatedOff) == 0;
                    } else if (read.valid && !read.oversized) {
                        auto const close = core::protocol::parseContainerCloseHeader(read.bytes);
                        context.containerCloseIsAck = close && !close->serverInitiatedClose;
                    } else {
                        static std::atomic<uint64_t> unverifiedCloses{0};
                        auto const n = unverifiedCloses.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        if (n <= 8u || (n % 100u) == 0u) {
                            log::warn(
                                game::activeContext(),
                                "AndroidGameRuntime: dropping ContainerClose(47) #{}: cannot verify ACK (no layout, {})",
                                n,
                                read.oversized ? "oversized payload" : "missing payload"
                            );
                        }
                    }
                }
                auto const decision = core::protocol::decideReplayPacketIsolation(context, packetId);
                if (decision == core::protocol::ReplayPacketIsolation::ReplaceWithRecorded) {
                    auto warnOnce = [&](std::string_view reason) {
                        if (!mLoggedItemRegistrySubWarning.exchange(true, std::memory_order_acq_rel)) {
                            log::warn(
                                game::activeContext(),
                                "AndroidGameRuntime: forwarding original ItemRegistryPacket ({})",
                                reason
                            );
                        }
                    };
                    if (auto pending = claimPendingItemRegistry()) {
                        ScopedCapturedItemRegistry registry(*this);
                        ScopedMcSharedPtr replacement{RawSharedPtr{}};
                        std::string validateError;
                        auto const decode = [&]() -> std::string_view {
                            if (!hasLiveRegistryScope(a)) return "ItemRegistry scope inactive";
                            if (!isPacketCodecReady() || !self->origHandleFn || !isSanePtr(self->origHandler))
                                return "packet construction or handler unavailable";
                            if (!core::protocol::validateItemRegistryPacket(pending->bytes, &validateError)) {
                                if (validateError.empty()) return "invalid recorded ItemRegistryPacket";
                                return validateError;
                            }
                            replacement.sp = createNativePacket(core::protocol::PacketIds::ItemRegistryPacket);
                            if (!isSanePtr(replacement.sp.ptr)) return "createNativePacket failed";
                            if (!readNativePacket(replacement.sp.ptr, pending->bytes)) return "ItemRegistryPacket::read failed";
                            if (a.itemRegistryPacketItemsOff > 0) {
                                auto const begin = readField<uintptr_t>(replacement.sp.ptr, a.itemRegistryPacketItemsOff);
                                auto const end = readField<uintptr_t>(
                                    replacement.sp.ptr, a.itemRegistryPacketItemsOff + sizeof(void*)
                                );
                                if (!isSaneAddr(begin) || end <= begin) return "decoded items vector empty or invalid";
                            }
                            return {};
                        };
                        std::string_view error;
                        try {
                            error = decode();
                        } catch (...) {
                            error = "recorded ItemRegistryPacket decode threw";
                        }
                        if (error.empty()) {
                            log::info(
                                game::activeContext(),
                                "AndroidGameRuntime: replaced ItemRegistryPacket with recorded payload ({}B)",
                                pending->bytes.size()
                            );
                            ScopedAtomicPtr injectingGuard(mInjectingPacket, replacement.sp.ptr);
                            self->origHandleFn(self->origHandler, netId, callback, &replacement.sp);
                            return;
                        }
                        restorePendingItemRegistry(std::move(*pending));
                        warnOnce(error);
                    } else {
                        warnOnce("pending recorded payload already consumed");
                    }
                } else if (decision == core::protocol::ReplayPacketIsolation::Drop) {
                    if (packetId == core::protocol::PacketIds::FullChunkData) {
                        uint64_t const n = mDroppedLocalFullChunkCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        if (n <= 3u) {
                            log::info(
                                game::activeContext(),
                                "AndroidGameRuntime: dropped local server FullChunkData #{} during replay",
                                n
                            );
                        }
                    }
                    return;
                }
            }

            if (recording && !read.decodedWithoutCapture) {
                auto const semantics = packet::describePacketLifecycle(packetId);
                if (semantics.lifecycle != packet::PacketLifecycle::Ignore
                    || packet::isEntityMovementPacket(packetId)) {
                    // Decoding can consume recipe state required by write(). Prefer the original wire bytes.
                    if (!read.valid) {
                        read.bytes =
                            serializePacket(pkt, a, mMcDeleteFn.load(std::memory_order_acquire), &read.oversized);
                    }
                    if (read.oversized) {
                        warnOversizedPacket(packetId);
                    } else {
                        publishPacket(packetId, game::PacketDirection::Inbound, read.bytes, pkt);
                    }
                }
            }
        }
    }

    forward();
}

} // namespace playback::platform::android

namespace playback::platform::android::mc::detail {

game::LocalPlayerRemapResult remapNativeLocalPlayerPacket(
    game::Context&,
    uint16_t                          packetId,
    std::string_view                  payload,
    game::LocalPlayerRemapSpec const& gameSpec,
    std::optional<uint32_t>           serializationMode
) {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (core::recording::isNativeLocalPlayerRemapPacket(packetId)) {
        core::protocol::LocalPlayerRemapSpec const spec{
            gameSpec.sourceUniqueId,
            gameSpec.sourceRuntimeId,
            gameSpec.sourceUuid,
            gameSpec.targetUniqueId,
            gameSpec.targetRuntimeId,
            gameSpec.targetUuid,
        };
        auto result = platform::android::AndroidNativePacketCodec{}.remapLocalPlayerPacket(
            packetId, payload, spec, serializationMode
        );
        auto toGameStatus = [](core::protocol::LocalPlayerRemapStatus s) {
            using S = core::protocol::LocalPlayerRemapStatus;
            switch (s) {
            case S::NotApplicable: return game::LocalPlayerRemapStatus::NotApplicable;
            case S::SourceUnresolved: return game::LocalPlayerRemapStatus::SourceUnresolved;
            case S::NotMatched: return game::LocalPlayerRemapStatus::NotMatched;
            case S::Remapped: return game::LocalPlayerRemapStatus::Remapped;
            case S::Unsupported: return game::LocalPlayerRemapStatus::Unsupported;
            case S::Failed: return game::LocalPlayerRemapStatus::Failed;
            }
            return game::LocalPlayerRemapStatus::Failed;
        };
        return {toGameStatus(result.status), std::move(result.payload)};
    }
#else
    (void)packetId;
    (void)payload;
    (void)gameSpec;
    (void)serializationMode;
#endif
    return {game::LocalPlayerRemapStatus::Unsupported, {}};
}

} // namespace playback::platform::android::mc::detail
