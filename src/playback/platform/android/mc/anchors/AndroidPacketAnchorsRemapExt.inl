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
    if (lo != leaf || hi <= lo) return -1;
    if (hi - lo <= 8u * 4u) {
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
        if (hits.size() == 1) return *hits.begin();
    }
    if (hi - lo > 0x300u) return -1;
    // Fallback for inlined entt::meta setter wrappers:
    // ldrsb/ldrb wRt, [x0] followed within 1..4 insns by str/strb wRt, [xRn, #off].
    std::set<int> hits;
    for (auto pc = lo; pc + 4 < hi; pc += 4) {
        uint32_t const lw = word(img, pc);
        int            rt = -1;
        if (selectedSlot) {
            // ldrsb wRt, [x0]
            if ((lw & 0xFFFFFFE0u) == 0x39C00000u && (lw & 0x1Fu) < 31u) rt = int(lw & 0x1Fu);
        } else {
            // ldrb wRt, [x0]
            if (auto ld = decLdrbUimm(lw); ld && ld->rn == 0 && ld->off == 0 && ld->rt < 31) rt = ld->rt;
        }
        if (rt < 0) continue;
        for (uintptr_t step = 1; step <= 4 && pc + step * 4 < hi; ++step) {
            uintptr_t const spc = pc + step * 4;
            uint32_t const  sw  = word(img, spc);
            if (sw == kInsnRet || decBBl(sw, spc) || decBrBlr(sw)) break;
            if (selectedSlot) {
                if (auto st = decStrWUimm(sw); st && st->rt == rt && st->rn != 0 && st->rn < 31 && st->off >= 0) {
                    hits.insert(st->off);
                    break;
                }
            } else {
                if (auto st = decStrbUimm(sw); st && st->rt == rt && st->rn != 0 && st->rn < 31 && st->off >= 0) {
                    hits.insert(st->off);
                    break;
                }
            }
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
    uintptr_t limit = std::min(fnEnd, ref + 96u * 4u);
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

bool isSelfReg(int reg) { return reg == 0 || (reg >= 19 && reg <= 28); }

bool writesGpr(uint32_t w, int reg) {
    if (reg < 0 || reg >= 31) return false;
    if (auto const m = decMovXReg(w); m && m->dst == reg) return true;
    if (auto const m = decMovWReg(w); m && m->dst == reg) return true;
    if (auto const m = decMovzW(w); m && m->rd == reg) return true;
    if (auto const a = decAddXUimm(w); a && a->rd == reg) return true;
    if (auto const s = decSubXUimm(w); s && s->rd == reg) return true;
    if (auto const l = decLdrXUimm(w); l && l->rt == reg) return true;
    if (auto const l = decLdrWUimm(w); l && l->rt == reg) return true;
    if (auto const l = decLdrbUimm(w); l && l->rt == reg) return true;
    if ((w & 0xFFC00000u) == 0x39C00000u && int(w & 0x1Fu) == reg) return true; // ldrsb Wt, [Xn, #uimm12]
    return false;
}

int findWireByteOffNearRef(RuntimeImage const& img, uintptr_t fn, uintptr_t fnEnd, uintptr_t ref) {
    if (!ref || ref < fn || ref >= fnEnd) return -1;
    auto isStop = [](uint32_t w) {
        return w == kInsnRet || arm64decode::isBl(w) || decBrBlr(w).has_value();
    };
    auto matchDir = [&](bool backward, bool requireW1) -> int {
        std::set<int> hits;
        for (int step = 1; step <= 8; ++step) {
            uintptr_t const pc = backward ? (ref - uintptr_t(step * 4)) : (ref + uintptr_t(step * 4));
            if (pc < fn || pc >= fnEnd) break;
            uint32_t const w = word(img, pc);
            if (isStop(w)) break;
            if (auto const ld = decLdrbUimm(w); ld && isSelfReg(ld->rn) && ld->rt < 31 && ld->off >= 0) {
                if (!requireW1 || ld->rt == 1) hits.insert(ld->off);
                if (requireW1 && ld->rt == 1) break;
            }
        }
        return hits.size() == 1 ? *hits.begin() : -1;
    };
    if (int off = matchDir(true, true); off >= 0) return off;
    if (int off = matchDir(true, false); off >= 0) return off;
    if (int off = matchDir(false, true); off >= 0) return off;
    return matchDir(false, false);
}

void resolveLegacyMobEquipmentExtraOffsets(
    RuntimeImage const& img,
    AndroidGameAnchors& out,
    std::vector<uintptr_t> const& mobEqSlots,
    int wireSelOff,
    int wireContOff
) {
    auto& p = out.packets;
    if (wireSelOff <= p.mobEquipmentRuntimeIdOff || wireContOff <= p.mobEquipmentRuntimeIdOff
        || wireSelOff == wireContOff) {
        return;
    }
    if (out.packetReadImplSlot < 0 || size_t(out.packetReadImplSlot) >= mobEqSlots.size()) return;
    uintptr_t const readFn = img.resolveVeneer(mobEqSlots[size_t(out.packetReadImplSlot)]);
    auto [fn, fnEnd]       = img.funcBounds(readFn);
    if (!fn || fnEnd <= fn) return;

    auto isStop = [](uint32_t w) {
        return w == kInsnRet || arm64decode::isBl(w) || decBrBlr(w).has_value();
    };

    std::set<int> selectedCandidates;
    int           selfReg = -1;
    for (uintptr_t pc = fn; pc < fnEnd; pc += 4) {
        uint32_t const w = word(img, pc);
        // ldrsb wRt, [xSelf, #wireSelOff]
        if ((w & 0xFFC00000u) != 0x39C00000u) continue;
        int const rt  = int(w & 0x1Fu);
        int const rn  = int((w >> 5) & 0x1Fu);
        int const off = int((w >> 10) & 0xFFFu);
        if (rt >= 31 || !isSelfReg(rn) || off != wireSelOff) continue;
        for (int step = 1; step <= 16; ++step) {
            uintptr_t const spc = pc + uintptr_t(step * 4);
            if (spc >= fnEnd) break;
            uint32_t const sw = word(img, spc);
            if (isStop(sw)) break;
            if (auto const st = decStrWUimm(sw); st && st->rn == rn && st->rt == rt && st->off >= 0) {
                selectedCandidates.insert(st->off);
                selfReg = rn;
                break;
            }
            if (auto const stp = decStpWSigned(sw); stp && stp->rn == rn && stp->off >= 0) {
                if (stp->rt1 == rt) {
                    selectedCandidates.insert(stp->off);
                    selfReg = rn;
                    break;
                }
                if (stp->rt2 == rt) {
                    selectedCandidates.insert(stp->off + int(sizeof(int32_t)));
                    selfReg = rn;
                    break;
                }
            }
            if (writesGpr(sw, rt) || writesGpr(sw, rn)) break;
        }
    }

    std::set<int> containerCandidates;
    auto          matchSelf = [&](int rn) { return selfReg >= 0 ? rn == selfReg : isSelfReg(rn); };
    // Primary legacy pattern: `_read()` writes the decoded wire byte to both the shadow field and mContainerId.
    for (uintptr_t pc = fn; pc < fnEnd; pc += 4) {
        auto const st = decStrbUimm(word(img, pc));
        if (!st || st->rt >= 31 || !matchSelf(st->rn) || st->off != wireContOff) continue;
        for (int dir : {1, -1}) {
            for (int step = 1; step <= 4; ++step) {
                uintptr_t const spc = dir > 0 ? pc + uintptr_t(step * 4) : pc - uintptr_t(step * 4);
                if (spc < fn || spc >= fnEnd) break;
                uint32_t const sw = word(img, spc);
                if (isStop(sw) || decBBl(sw, spc).has_value()) break;
                if (auto const st2 = decStrbUimm(sw);
                    st2 && st2->rn == st->rn && st2->rt == st->rt && st2->off >= 0 && st2->off != wireContOff) {
                    containerCandidates.insert(st2->off);
                }
                if (writesGpr(sw, st->rt) || writesGpr(sw, st->rn)) break;
            }
        }
    }
    // Secondary legacy pattern: `ldrb wRt, [xSelf, #wireContOff]` copied to `strb wRt, [xSelf, #mContainerId]`.
    if (containerCandidates.empty()) {
        for (uintptr_t pc = fn; pc < fnEnd; pc += 4) {
            auto const ld = decLdrbUimm(word(img, pc));
            if (!ld || ld->rt >= 31 || !matchSelf(ld->rn) || ld->off != wireContOff) continue;
            for (int step = 1; step <= 12; ++step) {
                uintptr_t const spc = pc + uintptr_t(step * 4);
                if (spc >= fnEnd) break;
                uint32_t const sw = word(img, spc);
                if (isStop(sw)) break;
                if (auto const st = decStrbUimm(sw);
                    st && st->rn == ld->rn && st->rt == ld->rt && st->off >= 0 && st->off != wireContOff) {
                    containerCandidates.insert(st->off);
                    break;
                }
                if (writesGpr(sw, ld->rt) || writesGpr(sw, ld->rn)) break;
            }
        }
    }

    int const selectedAbs  = selectedCandidates.size() == 1 ? *selectedCandidates.begin() : -1;
    int const containerAbs = containerCandidates.size() == 1 ? *containerCandidates.begin() : -1;
    if (selectedAbs <= p.mobEquipmentRuntimeIdOff || containerAbs <= p.mobEquipmentRuntimeIdOff) return;
    if ((selectedAbs % int(sizeof(int32_t))) != 0 || selectedAbs == containerAbs) return;
    p.mobEquipmentSelectedSlotOff = selectedAbs;
    p.mobEquipmentContainerIdOff  = containerAbs;
}

void resolveMobEquipmentExtraOffsets(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& mobEqSlots
) {
    auto& p = out.packets;
    if (p.mobEquipmentRuntimeIdOff < 0) return;
    auto const exact = img.findRodataCstrExactBatch({"MobEquipmentPacketPayload", "Selected Slot", "Container ID"});
    auto const payloadIt = exact.find("MobEquipmentPacketPayload");
    std::vector<uintptr_t> targets;
    for (auto const& [name, vas] : exact)
        for (auto va : vas) targets.push_back(va);
    auto refs = img.findAdrpAddXrefsBatch(targets);

    auto uniqueRefInRange = [&](std::string_view key, uintptr_t fn, uintptr_t fnEnd) -> uintptr_t {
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

    if (payloadIt == exact.end() || payloadIt->second.empty()) {
        std::set<int> writeSlots{out.packetWriteSlot, out.packetWriteWithCtxSlot, out.packetWriteWithModeSlot};
        for (int slot : writeSlots) {
            if (slot < 0 || size_t(slot) >= mobEqSlots.size()) continue;
            uintptr_t const writeFn = img.resolveVeneer(mobEqSlots[size_t(slot)]);
            auto [fn, fnEnd]        = img.funcBounds(writeFn);
            if (!fn || fnEnd <= fn) continue;
            uintptr_t const selRef  = uniqueRefInRange("Selected Slot", fn, fnEnd);
            uintptr_t const contRef = uniqueRefInRange("Container ID", fn, fnEnd);
            if (!selRef || !contRef) continue;
            int const wireSelOff  = findWireByteOffNearRef(img, fn, fnEnd, selRef);
            int const wireContOff = findWireByteOffNearRef(img, fn, fnEnd, contRef);
            resolveLegacyMobEquipmentExtraOffsets(img, out, mobEqSlots, wireSelOff, wireContOff);
            if (p.mobEquipmentSelectedSlotOff >= 0 && p.mobEquipmentContainerIdOff >= 0) return;
        }
        return;
    }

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

    uintptr_t const selectedRef  = uniqueRefInRange("Selected Slot", fn, fnEnd);
    uintptr_t const containerRef = uniqueRefInRange("Container ID", fn, fnEnd);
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
    auto                   cache = img.findRodataCstrExactBatch(names);
    std::set<int>          slots{out.packetWriteSlot, out.packetWriteWithCtxSlot, out.packetWriteWithModeSlot};
    std::vector<uintptr_t> mobEqSlots;
    for (auto const& rule : remapExt::rules) {
        auto tables = img.resolvePrimaryVtable(rule.name, &cache);
        if (tables.size() != 1) continue;
        auto const& entries = tables.front().slots;
        if (rule.name == "18MobEquipmentPacket") mobEqSlots = entries;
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
    remapExt::resolveMobEquipmentExtraOffsets(img, out, mobEqSlots);
}
