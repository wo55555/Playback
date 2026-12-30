#include "playback/platform/android/drivers/WorldInternal.h"

namespace playback::game::world {
using namespace internal;

namespace internal {
// VarIntDataOutput writes network NBT. The archive and StringByteInput use fixed-width little endian.
void appendNbtString(std::string& out, std::string_view text) {
    if (text.size() > UINT16_MAX) throw BadUpdate{};
    appendFixed(out, static_cast<uint16_t>(text.size()));
    out.append(text);
}
void transcodeTag(UpdateReader& in, std::string& out, uint8_t type, bool network, unsigned depth) {
    if (depth > 64) throw BadUpdate{};
    auto string = [&] { appendNbtString(out, in.take(network ? in.word() : in.fixed<uint16_t>())); };
    switch (type) {
    case 1: out.append(in.take(1)); break;
    case 2: out.append(in.take(2)); break;
    case 3: appendFixed(out, network ? in.integer() : in.fixed<int32_t>()); break;
    case 4: {
        auto n = network ? in.wide() : in.fixed<uint64_t>();
        appendFixed(out, network ? (n >> 1) ^ (uint64_t{0} - (n & 1u)) : n);
        break;
    }
    case 5: out.append(in.take(4)); break;
    case 6: out.append(in.take(8)); break;
    case 8: string(); break;
    case 7:
    case 9:
    case 11:
    case 12: {
        uint8_t child = type == 11 ? 3 : 4;
        if (type == 9) {
            child = in.fixed<uint8_t>();
            if (child > 12) throw BadUpdate{};
            appendFixed(out, child);
        }
        auto n = network ? in.integer() : in.fixed<int32_t>();
        if (n < 0 || static_cast<size_t>(n) > in.bytes.size()) throw BadUpdate{};
        appendFixed(out, n);
        if (type == 7) out.append(in.take(n));
        else for (int32_t i = 0; i < n; ++i) transcodeTag(in, out, child, network, depth + 1);
        break;
    }
    case 10:
        for (;;) {
            auto child = in.fixed<uint8_t>();
            appendFixed(out, child);
            if (!child) break;
            string();
            transcodeTag(in, out, child, network, depth + 1);
        }
        break;
    default: throw BadUpdate{};
    }
}
void compoundHeader(UpdateReader& in, bool network) {
    if (in.fixed<uint8_t>() != 10) throw BadUpdate{};
    in.take(network ? in.word() : in.fixed<uint16_t>());
}
std::string saveCompound(Runtime& rt, void const* tag) {
    auto const& a = rt.anchors();
    if (!isSanePtr(tag) || mc::stripTag(readField<uintptr_t>(tag, 0)) != mc::stripTag(a.vtableCompoundTag))
        return {};
    PersistentOutput buffer(rt);
    bool const bodyOnly = isCodePtrInImage(a.compoundTagWriteVa, a);
    using Write = void (*)(void const*, McVarIntDataOutput*);
    reinterpret_cast<Write>(mc::stripTag(bodyOnly ? a.compoundTagWriteVa : a.nbtIoWriteVa))(tag, &buffer.output);
    auto bytes = buffer.take();
    UpdateReader in{bytes};
    if (!bodyOnly) compoundHeader(in, true);
    std::string out("\x0a\x00\x00", 3);
    transcodeTag(in, out, 10, true);
    if (!in.bytes.empty()) return {};
    return out;
}
std::string saveBlock(Runtime& rt, void* level, uint32_t runtimeId) {
    auto const& a       = rt.anchors();
    auto        palette = readField<void*>(level, a.levelBlockPaletteOff);
    if (!isSanePtr(palette)) return {};
    bool hashed = false;
    if (a.blockPaletteIsHashedSlot >= 0) {
        using IsHashed = bool (*)(void const*);
        if (auto const fn = resolveInstanceVtableFn(palette, a.blockPaletteIsHashedSlot, 0, a))
            hashed = reinterpret_cast<IsHashed>(fn)(palette);
    }
    using Lookup = core::format::PersistentRuntimeLookup;
    auto const plan = [&](size_t count, bool paletteTried, bool sequentialTried) {
        return core::format::planPersistentRuntimeLookup(
            hashed, a.blockPaletteIsHashedSlot >= 0, runtimeId, count, paletteTried, sequentialTried,
            a.blockSerializationIdHashForNetworkOff >= 0
        );
    };
    void const* block = nullptr;
    if (plan(0, false, false) == Lookup::PaletteHash) {
        using GetBlock = void const* (*)(void const*, uint32_t const*);
        auto const fn  = resolveInstanceVtableFn(palette, a.blockPaletteGetBlockSlot, a.blockPaletteGetBlockVa, a);
        if (fn) {
            auto const* candidate = reinterpret_cast<GetBlock>(fn)(palette, &runtimeId);
            if (isSanePtr(candidate)
                && (a.blockSerializationIdHashForNetworkOff < 0
                    || readField<uint32_t>(candidate, a.blockSerializationIdHashForNetworkOff) == runtimeId)) {
                block = candidate;
            }
        }
    }
    uintptr_t beginAddr = 0;
    size_t    count     = 0;
    if (a.blockPaletteSeqVecOff >= 0) {
        auto const begin = mc::stripTag(readField<uintptr_t>(palette, a.blockPaletteSeqVecOff));
        auto const end =
            mc::stripTag(readField<uintptr_t>(palette, a.blockPaletteSeqVecOff + static_cast<int32_t>(sizeof(uintptr_t))));
        if (isSaneAddr(begin) && isSaneAddr(end) && end >= begin && (end - begin) % sizeof(void*) == 0) {
            auto const n = static_cast<size_t>((end - begin) / sizeof(void*));
            if (n <= (size_t{1} << 20)) {
                beginAddr = begin;
                count     = n;
            }
        }
    }
    if (!block && plan(count, true, false) == Lookup::Sequential) {
        block = reinterpret_cast<void const* const*>(beginAddr)[runtimeId];
    }
    if (!isSanePtr(block) && plan(count, true, true) == Lookup::ScanHash) {
        auto const* const entries = reinterpret_cast<void const* const*>(beginAddr);
        for (size_t i = 0; i < count; ++i) {
            auto const* candidate = entries[i];
            if (isSanePtr(candidate)
                && readField<uint32_t>(candidate, a.blockSerializationIdHashForNetworkOff) == runtimeId) {
                block = candidate;
                break;
            }
        }
    }
    bool const resolved = isSanePtr(block);
    std::string nbt;
    if (resolved) nbt = saveCompound(rt, static_cast<uint8_t const*>(block) + a.blockSerializationIdOff);
    if (!core::format::persistentBlockRecordable(resolved, nbt)) return {};
    return nbt;
}
} // namespace internal

namespace {
// Bedrock 1.26.6x CerealOnly MobEquipment/MobArmorEquipment serialize NetworkItemStackDescriptor
// unconditionally (int16 id + uint16 count + uvarint32 aux + optional netId + uvarint32 blockId + extra,
// 8 zero bytes for an empty slot) instead of early-returning after a single zero varint32 id.
bool usesCerealEquipmentDescriptor(Runtime& rt, uint16_t packetId) {
    static std::atomic<int> cachedHand{-1};
    static std::atomic<int> cachedArmor{-1};
    auto& slot = (packetId == ids::PlayerEquipment) ? cachedHand : cachedArmor;
    int const cached = slot.load(std::memory_order_acquire);
    if (cached >= 0) return cached != 0;
    auto sp = rt.createNativePacket(packetId);
    if (!isSanePtr(sp.ptr)) return false;
    auto const empty = rt.writeNativePacket(sp.ptr);
    rt.releaseNativeSharedPtr(sp);
    // ManualOnly empty packet: MobEquipment=5B (1+1+3), MobArmorEquipment=6B (1+5*1).
    // CerealOnly empty packet: MobEquipment=12B (1+8+3), MobArmorEquipment=41B (1+5*8).
    bool const cereal = (packetId == ids::PlayerEquipment) ? (empty.size() >= 12) : (empty.size() >= 41);
    slot.store(cereal ? 1 : 0, std::memory_order_release);
    return cereal;
}

// Reconstruct the descriptor from this packet, even if the actor has since changed equipment.
// A disengaged result denotes an empty source slot, distinct from a failed save of a non-empty item.
std::optional<std::string> saveEquipment(
    Context& c, WorldGuard g, Runtime& rt, void* level, UpdateReader& in, bool cereal
) {
    int32_t id = 0;
    uint16_t count = 0;
    uint32_t damage = 0;
    uint32_t blockId = 0;
    UpdateReader extra{{}};
    if (cereal) {
        id = static_cast<int32_t>(in.fixed<int16_t>());
        count = in.fixed<uint16_t>();
        damage = in.word();
        auto const hasStackNetworkId = in.fixed<uint8_t>();
        if (hasStackNetworkId > 1) throw BadUpdate{};
        if (hasStackNetworkId) in.integer(); // Stack network IDs are session-local.
        blockId = in.word();
        extra = UpdateReader{in.take(in.word())};
        if (!id) return {};
    } else {
        id = in.integer();
        if (!id) return {};
        count = in.fixed<uint16_t>();
        damage = in.word();
        auto const hasStackNetworkId = in.fixed<uint8_t>();
        if (hasStackNetworkId > 1) throw BadUpdate{};
        if (hasStackNetworkId) in.integer(); // Stack network IDs are session-local.
        blockId = static_cast<uint32_t>(in.integer());
        extra = UpdateReader{in.take(in.word())};
    }
    auto name = itemName(c, g, id);
    if (name.empty() || !count || count > UINT8_MAX || damage > UINT16_MAX) throw BadUpdate{};
    std::string bytes("\x0a\x00\x00", 3);
    auto field = [&](uint8_t type, std::string_view key) {
        appendFixed(bytes, type);
        appendNbtString(bytes, key);
    };
    field(8, "Name");
    appendNbtString(bytes, name);
    field(1, "Count");
    appendFixed(bytes, static_cast<uint8_t>(count));
    field(2, "Damage");
    appendFixed(bytes, static_cast<uint16_t>(damage));
    if (blockId) {
        auto block = saveBlock(rt, level, blockId);
        if (block.size() < 4) throw BadUpdate{};
        field(10, "Block");
        bytes.append(block, 3);
    }
    if (!extra.bytes.empty()) {
        auto marker = extra.fixed<uint16_t>();
        if (marker) {
            if (marker == UINT16_MAX && extra.fixed<uint8_t>() != 1) throw BadUpdate{};
            compoundHeader(extra, false);
            field(10, "tag");
            transcodeTag(extra, bytes, 10, false);
        }
        for (auto key : {"CanPlaceOn", "CanDestroy"}) {
            auto n = extra.fixed<uint32_t>();
            if (!n) continue;
            if (n > extra.bytes.size() / 2) throw BadUpdate{};
            field(9, key);
            appendFixed(bytes, uint8_t{8});
            appendFixed(bytes, n);
            while (n--) appendNbtString(bytes, extra.take(extra.fixed<uint16_t>()));
        }
    }
    bytes.push_back('\0');
    auto const& a = rt.anchors();
    auto source = readPersistentTag(a, bytes);
    if (!source) throw BadUpdate{};
    using FromTag = McItemStackSret (*)(void const*);
    using Save = McCompoundTagSret (*)(void const*, uint8_t const*);
    auto stack = reinterpret_cast<FromTag>(mc::stripTag(a.itemStackFromTagVa))(source.get());
    McTagOwner destroyStack(stack.bytes, reinterpret_cast<McDestructor>(mc::stripTag(a.itemStackDtorVa)));
    if (!stack.bytes[0x23] || (!readField<void*>(stack.bytes, 8) && !stack.bytes[0x22])) throw BadUpdate{};
    constexpr uint8_t clone = 2;
    auto saved = reinterpret_cast<Save>(mc::stripTag(a.itemStackBaseSaveVa))(stack.bytes, &clone);
    if (!isSanePtr(saved.ptr)) throw BadUpdate{};
    McTagOwner tag(saved.ptr, reinterpret_cast<McDestructor>(mc::stripTag(a.compoundTagDeletingDtorVa)));
    return saveCompound(rt, tag.get());
}
} // namespace

} // namespace playback::game::world

namespace playback::platform::android::drivers {
using namespace game;
using namespace game::world;
using namespace game::world::internal;

class AndroidWorldPersistentDriver final : public game::IPersistentWorldCap {
    game::Context& mContext;

public:
    explicit AndroidWorldPersistentDriver(game::Context& c) : mContext(c) {}

    Result<PersistentUpdates> readPersistentUpdates(WorldGuard, std::uint16_t id, std::string_view payload) override;
    Result<PersistentBlockApplyOutcome>
    applyPersistentBlockUpdates(WorldGuard, std::span<core::format::PersistentBlockUpdateEntry const>) override;
    Status applyPersistentItemUpdate(WorldGuard, core::format::PersistentItemUpdateEntry const&) override;
};

Result<PersistentUpdates> AndroidWorldPersistentDriver::readPersistentUpdates(
    WorldGuard g, std::uint16_t id, std::string_view payload
) try {
    auto& c = mContext;
    return onGameThread<PersistentUpdates>(c, "readPersistentUpdates", g, [&](Runtime& rt) -> Result<PersistentUpdates> {
        using Kind = core::format::PersistentPacketKind;
        auto const kind = core::format::classifyPersistentPacket(id);
        if (kind == Kind::Ignore) return PersistentUpdates{};
        bool const equipment = kind == Kind::ItemUpdate;
        if (equipment ? !mc::persistentItemExtractionReady(rt) : !mc::persistentBlockExtractionReady(rt))
            return unavailable("readPersistentUpdates");
        auto level = liveLevel(g);
        if (!isSanePtr(level)) return failed("readPersistentUpdates");
        UpdateReader in{payload};
        PersistentUpdates out;
        try {
            if (equipment) {
                using Slot = core::format::PersistentItemSlotKind;
                bool const cereal = usesCerealEquipmentDescriptor(rt, id);
                auto actor = in.wide();
                auto emit = [&](Slot slot) {
                    using Action = core::format::PersistentItemCaptureAction;
                    auto       saved  = saveEquipment(c, g, rt, level, in, cereal);
                    auto const action = core::format::planPersistentItemCapture(
                        saved.has_value(), saved ? std::string_view(*saved) : std::string_view{}
                    );
                    if (action == Action::Invalid) throw BadUpdate{};
                    auto& entry = out.items.emplace_back();
                    entry.actorRuntimeId = actor;
                    entry.slot           = slot;
                    entry.wasNonEmpty    = action == Action::EmitNonEmpty;
                    if (entry.wasNonEmpty) entry.itemNbt = std::move(*saved);
                };
                if (id == ids::PlayerEquipment) {
                    if (in.bytes.size() < 4) throw BadUpdate{};
                    auto const container = static_cast<uint8_t>(in.bytes.back());
                    auto const slot = core::format::mapEquipmentContainerToPersistentSlot(container);
                    if (!slot) return out;
                    emit(*slot);
                    in.take(3); // Inventory slot, hotbar slot, container ID.
                } else {
                    for (auto slot : core::format::kPersistentArmorSlots) emit(slot);
                }
            } else {
                bool const batch = id == ids::UpdateSubChunkBlocks;
                bool const signedY = core::format::persistentUsesSignedBlockY(playback::game::system::protocolVersion(c));
                auto readBlock = [&](uint32_t layer) {
                    core::format::PersistentBlockUpdateEntry entry{};
                    entry.x = in.integer();
                    entry.y = signedY ? in.integer() : static_cast<int32_t>(in.word());
                    entry.z = in.integer();
                    auto runtimeId = in.word();
                    in.word(); // Update flags.
                    entry.layer = batch ? layer : in.word();
                    if (batch || id == ids::UpdateBlockSynced) {
                        in.wide(); // Synchronised actor ID and transition type.
                        in.wide();
                    }
                    entry.blockNbt = saveBlock(rt, level, runtimeId);
                    if (entry.blockNbt.empty()) return;
                    out.blocks.push_back(std::move(entry));
                };
                if (batch) {
                    for (int i = 0; i < 3; ++i) in.integer(); // Subchunk origin.
                    for (uint32_t layer : {0u, 1u}) {
                        auto n = in.word();
                        if (!core::format::persistentBlockBatchValid(n, in.bytes.size())) throw BadUpdate{};
                        while (n--) readBlock(layer);
                    }
                } else readBlock(0);
            }
            if (!in.bytes.empty()) {
                log::warn(c, "readPersistentUpdates failed: packetId={} len={} rem={}", id, payload.size(), in.bytes.size());
                return invalid("readPersistentUpdates");
            }
            return out;
        } catch (BadUpdate const&) {
            log::warn(c, "readPersistentUpdates failed: packetId={} len={} rem={}", id, payload.size(), in.bytes.size());
            return invalid("readPersistentUpdates");
        }
    });
} catch (BadUpdate const&) {
    return invalid("readPersistentUpdates");
} catch (...) {
    return failed("readPersistentUpdates");
}
Result<PersistentBlockApplyOutcome> AndroidWorldPersistentDriver::applyPersistentBlockUpdates(
    WorldGuard                                                g,
    std::span<core::format::PersistentBlockUpdateEntry const> entries
) {
    return onGameThread<PersistentBlockApplyOutcome>(
        mContext,
        "applyPersistentBlockUpdates",
        g,
        [&](Runtime& rt) -> Result<PersistentBlockApplyOutcome> {
            if (!rt.hasPersistentBlockHooks()) return unavailable("applyPersistentBlockUpdates");
            core::format::PersistentBlockUpdates batch{
                g.dimensionId,
                {entries.begin(), entries.end()}
            };
            // Versionless compounds must reach mc/Chunks.cpp intact for live layer/palette recovery.
            static_assert(
                core::format::planBlockNbtVersion(true, false, std::nullopt, std::nullopt, std::nullopt).action
                == core::format::BlockNbtVersionAction::Defer
            );
            auto result = rt.applyPersistentBlockUpdatesOnGameThread(batch);
            PersistentBlockApplyOutcome outcome{};
            // The runtime combines writes and idempotent updates before returning.
            outcome.applied  = result.applied;
            outcome.failed   = static_cast<std::size_t>(result.dropped) + result.wrongDimension;
            outcome.deferred = std::move(result.deferred);
            return outcome;
        }
    );
}
Status AndroidWorldPersistentDriver::applyPersistentItemUpdate(
    WorldGuard g, core::format::PersistentItemUpdateEntry const& entry
) {
    return onGameThread(mContext, "applyPersistentItemUpdate", g, [&](Runtime& rt) {
        return applied(rt.applyPersistentItemUpdateOnGameThread(entry), "applyPersistentItemUpdate");
    });
}

std::unique_ptr<game::IPersistentWorldCap> makeWorldPersistentDriver(game::Context& c) {
    return std::make_unique<AndroidWorldPersistentDriver>(c);
}
} // namespace playback::platform::android::drivers
