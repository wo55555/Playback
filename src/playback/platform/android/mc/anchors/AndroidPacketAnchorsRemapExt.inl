// Included after the core remap resolver in AndroidGameAnchors.cpp.
namespace remapExt {
using namespace remapCore;
using Packet = AndroidPacketAnchors;
enum class Layout { Runtime, Unique, FirstRuntime, FirstUnique, Take, Emote, Vector, Abilities, Location };
struct Rule {
    std::string_view name;
    int32_t Packet::* field;
    Layout            layout = Layout::Runtime;
};

constexpr Rule rules[]{
    {"19TakeItemActorPacket", &Packet::takeItemActorItemIdOff, Layout::Take},
    {"16ActorEventPacket", &Packet::actorEventRuntimeIdOff},
    {"15MobEffectPacket", &Packet::mobEffectRuntimeIdOff},
    {"22UpdateAttributesPacket", &Packet::updateAttributesRuntimeIdOff},
    {"18MobEquipmentPacket", &Packet::mobEquipmentRuntimeIdOff, Layout::FirstRuntime},
    {"23MobArmorEquipmentPacket", &Packet::mobArmorEquipmentRuntimeIdOff},
    {"18SetActorDataPacket", &Packet::setActorDataRuntimeIdOff, Layout::FirstRuntime},
    {"20SetActorMotionPacket", &Packet::setActorMotionRuntimeIdOff},
    {"13AnimatePacket", &Packet::animateRuntimeIdOff, Layout::FirstRuntime},
    {"13RespawnPacket", &Packet::respawnRuntimeIdOff},
    {"15BossEventPacket", &Packet::bossEventBossIdOff, Layout::FirstUnique},
    {"25SpawnParticleEffectPacket", &Packet::spawnParticleEffectActorIdOff, Layout::Unique},
    {"21LevelSoundEventPacket", &Packet::levelSoundEventActorIdOff, Layout::Unique},
    {"11EmotePacket", &Packet::emoteRuntimeIdOff, Layout::Emote},
    {"26UpdatePlayerGameTypePacket", &Packet::updatePlayerGameTypeTargetOff, Layout::Unique},
    {"15EmoteListPacket", &Packet::emoteListRuntimeIdOff},
    {"27MotionPredictionHintsPacket", &Packet::motionPredictionHintsRuntimeIdOff},
    {"19AnimateEntityPacket", &Packet::animateEntityRuntimeIdsVecOff, Layout::Vector},
    {"21UpdateAbilitiesPacket", &Packet::updateAbilitiesTargetPlayerOff, Layout::Abilities},
    {"20MovementEffectPacket", &Packet::movementEffectRuntimeIdOff},
    {"33PlayerUpdateEntityOverridesPacket", &Packet::playerUpdateEntityOverridesIdOff, Layout::FirstUnique},
    {"20PlayerLocationPacket", &Packet::playerLocationIdOff, Layout::Location},
};

bool labeled(Writer const& w, std::string_view name) {
    return std::any_of(w.labels.begin(), w.labels.end(), [&](auto const& entry) { return entry.second == name; });
}

// Legacy location delegates both coordinates and hide to visitors capturing the packet.
// SerializedAbilitiesData receives the adjusted payload in x0, so a zero displacement is valid.
int nestedId(RuntimeImage const& img, uintptr_t fn, bool location, int base) {
    std::set<int> offsets;
    for (auto pc = fn, end = fn + img.funcSize(fn); pc < end; pc += 4) {
        auto target = materialized(img, fn, pc);
        if (auto branch = decBBl(word(img, pc), pc)) target = img.resolveCallTarget(branch->target);
        if (!img.isText(target) || img.funcBounds(target).first != target || target == fn) continue;
        Writer visitor(img, target);
        if (location) {
            if (!labeled(visitor, "Actor Unique ID")) continue;
            visitor.reads = fields(img, target);
            if (auto id = visitor.actor({}); id.pc) offsets.insert(id.off);
        } else if (labeled(visitor, "Target Player Raw Id")) {
            for (auto a : visitor.reads)
                if (a.kind == 'x' && a.reg == 1 && a.off >= 0) offsets.insert(base + a.off);
        }
    }
    return offsets.size() == 1 ? *offsets.begin() : -1;
}

int resolveField(RuntimeImage const& img, uintptr_t fn, Writer const& w, Layout layout, Packet& p) {
    int base = payload(img, w.reads);
    if (layout == Layout::Abilities) return base > 0 ? nestedId(img, fn, false, base) : -1;
    if (layout == Layout::Location && labeled(w, "PlayerLocationCoordinates")) return nestedId(img, fn, true, 0);
    if (layout == Layout::Vector) {
        // The vector is captured at the payload address before the first libc++ string.
        auto animation = w.nearLabel("mAnimation", "bn");
        return base > 0 && labeled(w, "mRuntimeIds") && animation.off == base + 3 * int(sizeof(uintptr_t)) ? base : -1;
    }
    if (layout == Layout::Take) {
        // A shared label address may be materialized only once for both writes.
        if (!labeled(w, "Actor Runtime ID")) return -1;
        int item = -1;
        for (auto a : w.reads) {
            if (a.kind != 'x' || a.off <= 0 || a.reg != 1) continue;
            if (item < 0) item = a.off;
            else if (a.off != item) {
                p.takeItemActorActorIdOff = a.off;
                return item;
            }
        }
        return -1;
    }
    if (layout == Layout::Emote) {
        auto id       = w.nearLabel("Actor Runtime ID", "x");
        auto xuid     = w.nearLabel("Xuid", "bn");
        auto platform = w.nearLabel("PlatformId", "bn", xuid);
        if (!id.pc || !xuid.pc || platform.off != xuid.off + stringSize) return -1;
        p.emoteXuidOff       = xuid.off;
        p.emotePlatformIdOff = platform.off;
        return id.off;
    }
    if (layout == Layout::Unique || layout == Layout::FirstUnique) {
        if (auto id = w.actor({}); id.pc) return id.off;
        if (auto id = w.nearLabel("Actor Unique Id", "x"); id.pc) return id.off;
    } else if (auto id = w.nearLabel("Actor Runtime ID", "x"); id.pc) return id.off;

    // Only these Cereal schemas begin with the ID. Require a forwarded payload
    // address and reject legacy writers with additional direct field accesses.
    if (layout != Layout::FirstRuntime && layout != Layout::FirstUnique && layout != Layout::Location) return -1;
    if (base <= 0 || !has(w.reads, "a", base)) return -1;
    for (auto a : w.reads)
        if (a.off > 0 && a.off != base) return -1;
    return base;
}

uintptr_t resolveCodeTarget(RuntimeImage const& img, uintptr_t ownerFn, uintptr_t pc) {
    uint32_t const w = word(img, pc);
    if ((w & 0x9F000000u) == 0x10000000u) {
        int64_t const disp   = signExt((((w >> 5) & 0x7FFFFu) << 2) | ((w >> 29) & 3u), 21);
        auto const    target = static_cast<uintptr_t>(static_cast<int64_t>(pc) + disp);
        if (img.isText(target)) return img.resolveVeneer(target);
    }
    if (auto const va = materialized(img, ownerFn, pc); va && img.isText(va)) return img.resolveVeneer(va);
    return 0;
}

int decodeSetterPayloadOff(RuntimeImage const& img, uintptr_t leaf, bool selectedSlot) {
    if (!leaf || !img.isText(leaf)) return -1;
    auto [lo, hi] = img.funcBounds(leaf);
    if (lo != leaf || hi <= lo || hi - lo > 8u * 4u) return -1;
    std::set<int> hits;
    for (auto pc = lo; pc + 4 < hi; pc += 4) {
        uint32_t const lw = word(img, pc);
        int            rt = -1;
        if (selectedSlot) {
            // ldrsb wRt, [x1]
            if ((lw & 0xFFFFFFE0u) == 0x39C00020u && (lw & 0x1Fu) < 31u) rt = int(lw & 0x1Fu);
        } else {
            // ldrb wRt, [x1]
            if (auto ld = decLdrbUimm(lw); ld && ld->rn == 1 && ld->off == 0 && ld->rt < 31) rt = ld->rt;
        }
        if (rt < 0) continue;
        uint32_t const sw = word(img, pc + 4);
        if (selectedSlot) {
            // str wRt, [x0, #off]
            if (auto st = decStrWUimm(sw); st && st->rn == 0 && st->rt == rt && st->off >= 0) hits.insert(st->off);
        } else {
            // strb wRt, [x0, #off]
            if (auto st = decStrbUimm(sw); st && st->rn == 0 && st->rt == rt && st->off >= 0) hits.insert(st->off);
        }
    }
    return hits.size() == 1 ? *hits.begin() : -1;
}

int resolveSetterPayloadOff(
    RuntimeImage const& img,
    uintptr_t           fn,
    uintptr_t           fnEnd,
    uintptr_t           ref,
    uintptr_t           stopRef,
    bool                selectedSlot
) {
    if (!ref) return -1;
    uintptr_t limit = std::min(fnEnd, ref + 48u * 4u);
    if (stopRef > ref && stopRef < limit) limit = stopRef;
    std::set<int>       matches;
    std::set<uintptr_t> visited;
    for (auto pc = ref; pc < limit; pc += 4) {
        auto const cb = resolveCodeTarget(img, fn, pc);
        if (!cb || cb == fn || !visited.insert(cb).second) continue;
        auto [cbLo, cbHi] = img.funcBounds(cb);
        if (cbLo != cb || cbHi <= cbLo) continue;
        if (int off = decodeSetterPayloadOff(img, cb, selectedSlot); off >= 0) {
            matches.insert(off);
            continue;
        }
        uintptr_t const cbLimit = std::min(cbHi, cbLo + 64u * 4u);
        for (auto cbPc = cbLo; cbPc < cbLimit; cbPc += 4) {
            auto const leaf = resolveCodeTarget(img, cbLo, cbPc);
            if (!leaf || leaf == cbLo || leaf == fn) continue;
            if (int off = decodeSetterPayloadOff(img, leaf, selectedSlot); off >= 0) matches.insert(off);
        }
    }
    return matches.size() == 1 ? *matches.begin() : -1;
}

void resolveMobEquipmentExtraOffsets(RuntimeImage const& img, Packet& p) {
    if (p.mobEquipmentRuntimeIdOff < 0) return;
    auto const exact = img.findRodataCstrExactBatch({"MobEquipmentPacketPayload", "Selected Slot", "Container ID"});
    auto const payloadIt = exact.find("MobEquipmentPacketPayload");
    if (payloadIt == exact.end() || payloadIt->second.empty()) return;
    std::vector<uintptr_t> targets;
    for (auto const& [name, vas] : exact)
        for (auto va : vas) targets.push_back(va);
    auto refs = img.findAdrpAddXrefsBatch(targets);

    std::set<uintptr_t> payloadFns;
    for (auto va : payloadIt->second) {
        for (auto pc : refs[va]) {
            if (!img.isText(pc)) continue;
            auto [lo, hi] = img.funcBounds(pc);
            if (lo && hi > lo) payloadFns.insert(lo);
        }
    }
    if (payloadFns.size() != 1) return;
    auto [fn, fnEnd] = img.funcBounds(*payloadFns.begin());

    auto uniqueRefInFn = [&](std::string_view key) -> uintptr_t {
        auto const it = exact.find(key);
        if (it == exact.end()) return 0;
        std::set<uintptr_t> hits;
        for (auto va : it->second) {
            for (auto pc : refs[va]) {
                if (pc >= fn && pc < fnEnd) hits.insert(pc);
            }
        }
        return hits.size() == 1 ? *hits.begin() : 0;
    };

    uintptr_t const selectedRef  = uniqueRefInFn("Selected Slot");
    uintptr_t const containerRef = uniqueRefInFn("Container ID");
    int const       selectedOff  = resolveSetterPayloadOff(img, fn, fnEnd, selectedRef, containerRef, true);
    int const       containerOff = resolveSetterPayloadOff(img, fn, fnEnd, containerRef, selectedRef, false);
    int const       selectedAbs  = selectedOff >= 0 ? p.mobEquipmentRuntimeIdOff + selectedOff : -1;
    int const       containerAbs = containerOff >= 0 ? p.mobEquipmentRuntimeIdOff + containerOff : -1;
    if (selectedAbs >= 0 && containerAbs >= 0 && selectedAbs == containerAbs) return;
    if (selectedAbs >= 0 && (selectedAbs % int(sizeof(int32_t))) == 0) p.mobEquipmentSelectedSlotOff = selectedAbs;
    if (containerAbs >= 0) p.mobEquipmentContainerIdOff = containerAbs;
}
} // namespace remapExt

void resolveRemapExtPacketAnchors(RuntimeImage const& img, AndroidGameAnchors& out) {
    std::vector<std::string_view> names;
    for (auto const& rule : remapExt::rules) names.push_back(rule.name);
    auto          cache = img.findRodataCstrExactBatch(names);
    std::set<int> slots{out.packetWriteSlot, out.packetWriteWithCtxSlot, out.packetWriteWithModeSlot};
    for (auto const& rule : remapExt::rules) {
        auto tables = img.resolvePrimaryVtable(rule.name, &cache);
        if (tables.size() != 1) continue;
        auto const& entries = tables.front().slots;
        for (int slot : slots) {
            if (slot < 0 || size_t(slot) >= entries.size()) continue;
            auto              fn = img.resolveVeneer(entries[slot]);
            remapCore::Writer writer(img, fn);
            if (writer.reads.empty()) continue;
            int off = remapExt::resolveField(img, fn, writer, rule.layout, out.packets);
            if (off <= 0 || off % remapCore::idSize) continue;
            out.packets.*rule.field = off;
            break;
        }
    }
    remapExt::resolveMobEquipmentExtraOffsets(img, out.packets);
}
