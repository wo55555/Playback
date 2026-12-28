// Included after the phase 2 packet resolvers in AndroidGameAnchors.cpp.
namespace remapCore {
using namespace phase2EnvActor;
using chunk_move::alignTo;
using phase2UiContainer::Writer;
constexpr int idSize     = sizeof(int64_t);
constexpr int stringSize = 3 * sizeof(uintptr_t); // Android libc++

// Cereal either installs callbacks locally or passes the label to an outlined binder.
template <typename Match>
int binding(RuntimeImage const& img, uintptr_t ref, Match match) {
    if (!ref) return -1;
    if (int off = match(ref); off >= 0) return off;
    for (auto pc = ref; pc < ref + 12 * 4; pc += 4) {
        auto helper = call(img, pc);
        if (helper && img.isText(helper)) return match(helper);
    }
    return -1;
}

int links(RuntimeImage const& img, uintptr_t ref) {
    return binding(img, ref, [&](uintptr_t at) {
        auto [fn, end] = img.funcBounds(at);
        for (auto pc = at; pc < end && pc < at + 64 * 4; pc += 4) {
            auto cb = materialized(img, fn, pc);
            if (!img.isText(cb) || img.funcBounds(cb).first != cb) continue;
            auto f = fields(img, cb);
            // Move assignment reads old begin, replaces begin/end, then capacity.
            for (auto a : f) {
                if (a.kind != 'x' || a.base < 19 || a.base > 28 || a.off <= 0) continue;
                auto stored = [&](char k, int delta) {
                    for (auto b : f)
                        if (b.base == a.base && b.kind == k && b.off == a.off + delta) return true;
                    return false;
                };
                if (stored('X', 2 * idSize) && (stored('Q', 0) || stored('X', idSize))) return a.off;
            }
        }
        return -1;
    });
}

// TrustedSkinFlag compares the referenced byte with True. Check the adjacent
// reference getter and both primary-user accessors before accepting the pair.
void skinAccessors(RuntimeImage const& img, AndroidPacketAnchors& p) {
    auto [w, n] = img.getInsns(img.textRange.start, (img.textRange.end - img.textRange.start) / 4);
    for (size_t i = 0; i + 17 < n; ++i) {
        if (w[i] != 0xf9400008u || w[i + 2] != 0x7100091fu || w[i + 4] != kInsnRet || w[i + 5] != w[i]
            || w[i + 12] != w[i] || w[i + 15] != w[i] || w[i + 17] != kInsnRet)
            continue;
        auto t = decLdrbUimm(w[i + 1]), u = decLdrbUimm(w[i + 13]), s = decStrbUimm(w[i + 16]);
        auto addr = decAddXUimm(w[i + 6]);
        if (!t || !addr || !u || !s || t->off != addr->imm || u->off != s->off || u->off <= t->off) continue;
        p.serializedSkinTrustedOff     = t->off;
        p.serializedSkinPrimaryUserOff = u->off;
        return;
    }
}

std::optional<uintptr_t> decAdrX8X9(uint32_t w, uintptr_t pc) noexcept {
    if ((w & 0x9F000000u) != 0x10000000u) return std::nullopt;
    uint32_t const rd = w & 0x1Fu;
    if (rd != 8u && rd != 9u) return std::nullopt;
    int64_t const disp = signExt((((w >> 5) & 0x7FFFFu) << 2) | ((w >> 29) & 3u), 21);
    return static_cast<uintptr_t>(static_cast<int64_t>(pc) + disp);
}

int matchSkinBoolSetter(RuntimeImage const& img, uintptr_t setter) {
    if (!setter || !img.isText(setter) || (setter & 3u) != 0) return -1;
    auto [ins, n] = img.getInsns(setter, 3);
    if (!ins || n < 3) return -1;
    auto ld = decLdrXUimm(ins[0]);
    auto st = decStrbUimm(ins[1]);
    if (!ld || ld->rt != 8 || ld->rn != 0 || ld->off != 0) return -1;
    if (!st || st->rt != 1 || st->rn != 8 || st->off < 0) return -1;
    if (ins[2] != kInsnRet) return -1;
    return st->off;
}

// Anchored on the unique Cereal "IsPersona" binding xref across all supported Android versions.
void skinPersona(RuntimeImage const& img, std::vector<uintptr_t> const& personaRefs, AndroidPacketAnchors& p) {
    if (personaRefs.size() != 1) return;
    if (p.serializedSkinTrustedOff < 0 && p.serializedSkinPrimaryUserOff < 0) return;
    auto isValidPersonaOff = [&](int off) -> bool {
        return off >= 0 && (p.serializedSkinTrustedOff < 0 || off == p.serializedSkinTrustedOff + 2)
            && (p.serializedSkinPrimaryUserOff < 0 || off == p.serializedSkinPrimaryUserOff - 2);
    };
    auto scanWindow = [&](uintptr_t start) -> int {
        auto const      hi  = img.funcBounds(start).second;
        uintptr_t const end = (hi > start) ? std::min(hi, start + size_t(90) * 4) : start + size_t(90) * 4;
        for (uintptr_t pc = start; pc < end && img.isText(pc); pc += 4) {
            auto cb = decAdrX8X9(word(img, pc), pc);
            if (!cb || !img.isText(*cb) || (*cb & 3u) != 0) continue;
            // Form C/D (1.26.50-66): at cb - 8, ldrb w1, [x1]; b setter; setter: ldr x8, [x0]; strb w1, [x8, #off]; ret.
            if (*cb >= img.textRange.start + 8 && img.isText(*cb - 8)) {
                auto [pre, pn] = img.getInsns(*cb - 8, 2);
                if (pre && pn >= 2) {
                    auto ld = decLdrbUimm(pre[0]);
                    auto br = decBBl(pre[1], *cb - 4);
                    if (ld && ld->rt == 1 && ld->rn == 1 && ld->off == 0 && br && !br->isBl) {
                        if (int off = matchSkinBoolSetter(img, img.resolveCallTarget(br->target));
                            isValidPersonaOff(off))
                            return off;
                    }
                }
            }
            // Form A/B (1.26.10-45): callback function bounds have size 0x1dc; scan [fn + 0x140, end).
            auto [cbLo, cbHi] = img.funcBounds(*cb);
            if (cbLo == *cb && cbHi > cbLo && (cbHi - cbLo) == 0x1dc) {
                for (uintptr_t fnPc = cbLo + 0x140; fnPc < cbHi; fnPc += 4) {
                    if (auto callee = call(img, fnPc)) {
                        if (int off = matchSkinBoolSetter(img, callee); isValidPersonaOff(off)) return off;
                    }
                    if (auto st = decStrbUimm(word(img, fnPc));
                        st && st->rn != 31 && st->off > 0 && isValidPersonaOff(st->off))
                        return st->off;
                }
            }
        }
        return -1;
    };
    uintptr_t const ref    = personaRefs.front();
    auto const      refEnd = img.funcBounds(ref).second;
    // Form D (1.26.60-66): bl to an outlined binder within 6 insns after xref.
    uintptr_t const blEnd  = (refEnd > ref) ? std::min(refEnd, ref + size_t(8) * 4) : ref + size_t(8) * 4;
    for (uintptr_t pc = ref + 4; pc < blEnd && img.isText(pc); pc += 4) {
        if (auto helper = call(img, pc); helper && img.isText(helper)) {
            if (int off = scanWindow(helper); off >= 0) {
                p.serializedSkinPersonaOff = off;
                return;
            }
        }
    }
    if (int off = scanWindow(ref); off >= 0) p.serializedSkinPersonaOff = off;
}

void scoreVector(RuntimeImage const& img, uintptr_t dtor, AndroidPacketAnchors& p) {
    auto reads = fields(img, dtor, 0), raw = fields(img, dtor);
    for (auto end : reads) {
        if (end.kind != 'x' || !has(reads, "x", end.off - idSize)) continue;
        for (auto pc = end.pc; pc < dtor + img.funcSize(dtor); pc += 4) {
            auto sub = decSubXUimm(word(img, pc));
            if (!sub || sub->rn != end.reg || !sub->imm || sub->imm % idSize) continue;
            p.setScoreEntriesVecOff = end.off - idSize;
            p.setScoreEntryStride   = sub->imm;
            for (auto tag : raw) {
                if (tag.kind != 'w' || tag.base != end.reg || tag.off >= 0) continue;
                int off = p.setScoreEntryStride + tag.off;
                // The discriminator is accessed relative to the end iterator, so
                // its signed displacement is negative until normalized by stride.
                if (off < stringSize
                    || !std::any_of(
                        raw.begin(),
                        raw.end(),
                        [&](Access const& store) {
                            return store.kind == 'W' && store.base == tag.base && store.off == tag.off;
                        }
                    ))
                    continue;
                p.setScoreIsVariantLayout = true;
                p.setScoreVariantTagOff   = off;
                // The largest alternative is FakePlayer's string. Both ID alternatives share its storage.
                p.setScorePlayerIdOff = p.setScoreEntityIdOff = off - stringSize;
                enum Alternative { Remove, Player, Entity, FakePlayer };
                p.setScoreVariantPlayerTag = Player;
                p.setScoreVariantEntityTag = Entity;
            }
            return;
        }
    }
}
} // namespace remapCore

void resolveRemapCorePacketAnchors(RuntimeImage const& img, AndroidGameAnchors& out) {
    using namespace remapCore;
    auto& p = out.packets;
    enum Packet { Player, Actor, Link, Skin, Score, Identity, Count };
    std::vector<std::string_view> names{
        "15AddPlayerPacket",
        "14AddActorPacket",
        "18SetActorLinkPacket",
        "16PlayerSkinPacket",
        "14SetScorePacket",
        "27SetScoreboardIdentityPacket"
    };
    auto exactQueries = names;
    exactQueries.push_back("IsPersona");
    auto                   cache = img.findRodataCstrExactBatch(exactQueries);
    std::array<int, Count> base;
    base.fill(-1);
    for (int i = 0; i < Count; ++i) {
        auto tables = img.resolvePrimaryVtable(names[i], &cache);
        if (tables.size() != 1 || tables.front().slots.empty()) continue;
        auto const& slots = tables.front().slots;
        auto        dtor  = img.resolveVeneer(slots.front());
        if (i == Score) scoreVector(img, dtor, p);
        if (i == Identity) {
            auto f = fields(img, dtor, 0);
            for (auto a : f)
                if (a.kind == 'x' && a.off > 0 && has(f, "X", a.off + idSize))
                    p.setScoreboardIdentityEntriesVecOff = a.off;
        }
        for (int slot : std::set<int>{out.packetWriteSlot, out.packetWriteWithCtxSlot, out.packetWriteWithModeSlot}) {
            if (slot < 0 || size_t(slot) >= slots.size()) continue;
            auto   fn = img.resolveVeneer(slots[slot]);
            Writer w(img, fn);
            if (w.reads.empty()) continue;
            if (int b = payload(img, w.reads); b > 0 && base[i] < 0) base[i] = b;
            if (i == Player || i == Actor) {
                auto vec = w.nearLabel("Actor Links", "a");
                if (!vec.pc) continue;
                if (i == Player) {
                    p.addPlayerLinksVecOff         = vec.off;
                    p.addPlayerPlatformOnlineIdOff = w.nearLabel("Platform Chat Id", "bn").off;
                    p.addPlayerDeviceIdOff         = w.nearLabel("Device Id", "bn").off;
                } else p.addActorLinksVecOff = vec.off;
            } else if (i == Link) {
                auto type = w.nearLabel("Type", "bn");
                if (!type.pc) continue;
                p.setActorLinkOff = type.off;
                for (auto a : w.reads)
                    if (a.kind == 'x' && a.off > type.off) {
                        if (p.actorLinkAOff < 0) p.actorLinkAOff = a.off - type.off;
                        else if (a.off - type.off != p.actorLinkAOff) {
                            p.actorLinkBOff = a.off - type.off;
                            break;
                        }
                    }
                auto velocity = w.nearLabel("Vehicle Angular Velocity", "s");
                if (velocity.pc) p.actorLinkStride = alignTo(velocity.off - type.off + sizeof(float), idSize);
            } else if (i == Skin) {
                auto ref = w.nearLabel("Whether skin is trusted marketplace content", "x");
                if (!ref.pc) continue;
                p.playerSkinRefOff  = ref.off;
                p.playerSkinUuidOff = w.nearLabel("Most Significant Bits", "x").off;
                std::set<uintptr_t> roots{ref.pc};
                for (auto a : fields(img, fn, -1, &roots))
                    if (a.kind == 'b' && a.off > 0) {
                        p.serializedSkinTrustedOff = a.off;
                        break;
                    }
            } else if (i == Score && !p.setScoreIsVariantLayout) {
                if (auto type = w.nearLabel("Score Packet Type", "bn"); type.pc) p.setScoreTypeOff = type.off;
            } else if (i == Identity) {
                if (auto type = w.nearLabel("Scoreboard Identity Packet Type", "bn"); type.pc)
                    p.setScoreboardIdentityTypeOff = type.off;
            }
        }
    }

    auto strings = img.findRodataCstrTailBatch(
        {"Actor Links",
         "Device Id",
         "Platform Chat Id",
         "Target A",
         "Target B",
         "XBL XUID",
         "Platform Online ID",
         "Serialized Skin",
         "Build Platform",
         "Is Teacher?",
         "Is Primary User",
         "Identity Definition Type",
         "Player Unique Id",
         "Scoreboard Identity Info"}
    );
    std::vector<uintptr_t> targets;
    for (auto const& entry : strings)
        for (auto va : entry.second) targets.push_back(va);
    if (auto it = cache.find("IsPersona"); it != cache.end())
        for (auto va : it->second) targets.push_back(va);
    auto                                                         refs = img.findAdrpAddXrefsBatch(targets);
    std::unordered_map<std::string_view, std::vector<uintptr_t>> byName;
    for (auto const& [name, vas] : strings)
        for (auto va : vas)
            for (auto pc : refs[va]) byName[name].push_back(pc);
    std::vector<uintptr_t> personaRefs;
    if (auto it = cache.find("IsPersona"); it != cache.end())
        for (auto va : it->second)
            if (auto rit = refs.find(va); rit != refs.end())
                for (auto pc : rit->second) personaRefs.push_back(pc);
    auto related = [&](uintptr_t pc, std::string_view key) -> uintptr_t {
        auto [lo, hi] = img.funcBounds(pc);
        for (auto ref : byName[key])
            if (ref >= lo && ref < hi) return ref;
        return 0;
    };
    auto field = [&](uintptr_t ref, char kind) {
        return binding(img, ref, [&](uintptr_t at) { return callback(img, at, kind); });
    };
    for (auto ref : byName["Actor Links"]) {
        auto device = related(ref, "Device Id");
        int  b      = base[device ? Player : Actor];
        if (b <= 0) continue;
        int vec = links(img, ref);
        if (vec < 0) continue;
        if (device) {
            p.addPlayerLinksVecOff = b + vec;
            int chat = field(related(ref, "Platform Chat Id"), 'a'), id = field(device, 'a');
            if (chat >= 0) p.addPlayerPlatformOnlineIdOff = b + chat;
            if (id >= 0) p.addPlayerDeviceIdOff = b + id;
        } else p.addActorLinksVecOff = b + vec;
    }
    if (p.setActorLinkOff < 0 && base[Link] > 0)
        for (auto ref : byName["Target A"]) {
            auto second = related(ref, "Target B");
            if (!second) continue;
            p.setActorLinkOff = base[Link];
            p.actorLinkAOff   = field(ref, 'X');
            p.actorLinkBOff   = field(second, 'X');
            // Immediate and PassengerInitiated precede the aligned angular velocity.
            if (p.actorLinkAOff < 0 || p.actorLinkBOff != p.actorLinkAOff + idSize) continue;
            int velocity      = alignTo(p.actorLinkBOff + idSize + 2 * sizeof(bool), alignof(float));
            p.actorLinkStride = alignTo(velocity + sizeof(float), idSize);
        }
    for (auto ref : byName["XBL XUID"]) {
        if (p.playerListIsVariantLayout) {
            auto online = related(ref, "Platform Online ID");
            if (!online) continue;
            p.playerListAddXuidOff             = field(ref, 'a');
            p.playerListAddPlatformOnlineIdOff = field(online, 'a');
            if (p.playerListAddSkinRefOff < 0 && p.playerListAddPlatformOnlineIdOff >= 0
                && p.playerListEntryStride >= idSize) {
                if (auto skin = related(ref, "Serialized Skin")) {
                    int off = binding(img, skin, [&](uintptr_t at) {
                        auto [fn, end] = img.funcBounds(at);
                        for (auto pc = at; pc < end && pc < at + 64 * 4; pc += 4) {
                            auto cb = materialized(img, fn, pc);
                            if (!img.isText(cb) || img.funcBounds(cb).first != cb) continue;
                            auto [cbLo, cbHi] = img.funcBounds(cb);
                            for (auto a : fields(img, cb)) {
                                if (a.kind != 'a' || a.reg != 0 || a.base < 19 || a.base > 28
                                    || a.off <= p.playerListAddPlatformOnlineIdOff
                                    || a.off > p.playerListEntryStride - idSize || (a.off % idSize) != 0)
                                    continue;
                                bool hasStackArg = false;
                                for (int d = -8; d <= 8; d += 4) {
                                    auto scanPc = a.pc + d;
                                    if (scanPc < cbLo || scanPc >= cbHi) continue;
                                    auto add = decAddXUimm(word(img, scanPc));
                                    if (add && add->rd == 1 && add->rn == 31) {
                                        hasStackArg = true;
                                        break;
                                    }
                                }
                                if (!hasStackArg) continue;
                                for (int d = 4; d <= 12; d += 4) {
                                    auto scanPc = a.pc + d;
                                    if (scanPc >= cbLo && scanPc < cbHi && arm64decode::isBl(word(img, scanPc)))
                                        return a.off;
                                }
                            }
                        }
                        return -1;
                    });
                    if (off >= 0) p.playerListAddSkinRefOff = off;
                }
            }
        } else if (auto chat = related(ref, "Platform Chat Id")) {
            auto f                             = fields(img, img.funcBounds(ref).first, 0);
            p.playerListAddXuidOff             = nearest(f, ref, "bn");
            p.playerListAddPlatformOnlineIdOff = nearest(f, chat, "bn");
            if (p.playerListAddSkinRefOff < 0 && p.playerListAddPlatformOnlineIdOff >= 0
                && p.playerListEntryStride >= idSize) {
                auto buildPlat = related(ref, "Build Platform");
                auto teacher   = related(ref, "Is Teacher?");
                if (buildPlat && teacher && buildPlat < teacher) {
                    for (auto pc = buildPlat; pc < teacher && p.playerListAddSkinRefOff < 0; pc += 4) {
                        if (!arm64decode::isBl(word(img, pc))) continue;
                        for (int back = 1; back <= 4 && pc >= buildPlat + uintptr_t(back * 4); ++back) {
                            auto ld = decLdrXUimm(word(img, pc - uintptr_t(back * 4)));
                            if (ld && ld->rt == 0 && ld->rn >= 19 && ld->rn <= 28
                                && ld->off > p.playerListAddPlatformOnlineIdOff
                                && ld->off <= p.playerListEntryStride - idSize && (ld->off % idSize) == 0) {
                                p.playerListAddSkinRefOff = ld->off;
                                break;
                            }
                        }
                    }
                }
            }
        }
    }
    if (p.playerSkinRefOff < 0 && base[Skin] > 0) {
        p.playerSkinUuidOff = base[Skin];
        p.playerSkinRefOff  = base[Skin] + 2 * idSize;
        skinAccessors(img, p);
    } else
        for (auto ref : byName["Is Primary User"]) {
            int off = nearest(fields(img, img.funcBounds(ref).first, 0), ref, "bn");
            if (off > 0) p.serializedSkinPrimaryUserOff = off;
        }
    skinPersona(img, personaRefs, p);

    if (!p.setScoreIsVariantLayout) {
        for (auto ref : byName["Identity Definition Type"]) {
            auto fn   = img.funcBounds(ref).first;
            int  type = nearest(fields(img, fn), ref, "b");
            if (type <= 0) continue;
            p.setScoreIdentityTypeOff = type;
            for (auto pc = ref; pc < ref + 48 * 4; pc += 4) {
                auto cb = materialized(img, fn, pc);
                if (!img.isText(cb) || img.funcBounds(cb).first != cb) continue;
                Writer visitor(img, cb);
                visitor.reads = fields(img, cb);
                if (auto id = visitor.nearLabel("Player Unique Id", "x"); id.pc) p.setScorePlayerIdOff = id.off;
                if (auto id = visitor.nearLabel("Actor Unique ID", "x"); id.pc) p.setScoreEntityIdOff = id.off;
            }
        }
    }
    if (p.setScoreboardIdentityTypeOff >= 0) {
        for (auto ref : byName["Player Unique Id"]) {
            int off = nearest(fields(img, img.funcBounds(ref).first), ref, "x");
            if (off > 0 && off != p.setScorePlayerIdOff) {
                p.setScoreboardIdentityPlayerIdOff = off;
                p.setScoreboardIdentityEntryStride = off + idSize;
            }
        }
    } else if (base[Identity] > 0 && p.setScoreboardIdentityEntriesVecOff > base[Identity]) {
        p.setScoreboardIdentityTypeOff             = base[Identity];
        p.setScoreboardIdentityHasOptionalPlayerId = true;
        for (auto ref : byName["Scoreboard Identity Info"]) {
            auto [fn, end] = img.funcBounds(ref);
            for (auto pc = ref; pc < end && pc < ref + 64 * 4; pc += 4) {
                auto cb = materialized(img, fn, pc);
                if (!img.isText(cb) || img.funcBounds(cb).first != cb) continue;
                auto f = fields(img, cb);
                // Vector move loop copies the optional as a Q register then advances the iterator.
                for (auto q : f)
                    if (q.kind == 'q' && q.off > 0 && has(f, "Q", q.off)) {
                        for (auto step : f)
                            if (step.kind == 'a' && step.base == q.base && step.off == q.off + 2 * idSize) {
                                p.setScoreboardIdentityEntryStride       = step.off;
                                p.setScoreboardIdentityPlayerIdOff       = q.off;
                                p.setScoreboardIdentityPlayerIdHasValOff = q.off + idSize;
                            }
                    }
            }
        }
    }
}
