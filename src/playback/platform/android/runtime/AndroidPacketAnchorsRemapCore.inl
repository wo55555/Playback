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
    auto                   cache = img.findRodataCstrExactBatch(names);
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
    auto                                                         refs = img.findAdrpAddXrefsBatch(targets);
    std::unordered_map<std::string_view, std::vector<uintptr_t>> byName;
    for (auto const& [name, vas] : strings)
        for (auto va : vas)
            for (auto pc : refs[va]) byName[name].push_back(pc);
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
