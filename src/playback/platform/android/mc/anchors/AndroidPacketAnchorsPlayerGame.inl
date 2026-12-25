// Included in AndroidGameAnchors.cpp, after RuntimeImage and the A64 decoders.
namespace playerGame {
struct Access {
    uintptr_t pc;
    char      kind; // a = address, p = pair, upper case = store
    int       base, reg, off, imm;
};
using Fields = std::vector<Access>;

uint32_t word(RuntimeImage const& img, uintptr_t pc) {
    auto [p, n] = img.getInsns(pc, 1);
    return n ? *p : 0;
}

// Track copies of the object argument, including addresses of nested payloads.
// With no argument, retain the original base for matching local instruction groups.
Fields fields(RuntimeImage const& img, uintptr_t fn, int arg = -1, std::set<uintptr_t> const* roots = nullptr) {
    Fields               result;
    constexpr int        unknown = -0x40000000;
    std::array<int, 32>  bias, imm{};
    std::array<bool, 32> saved{};
    bias.fill(unknown);
    size_t until = 0;
    if (arg >= 0) bias[arg] = 0;
    auto [p, n] = img.getInsns(fn, img.funcSize(fn) / 4);
    for (size_t i = 0; i < n; ++i) {
        auto w  = p[i];
        auto pc = fn + i * 4;
        int  d = w & 31, r = (w >> 5) & 31;
        auto emit = [&](char k, int off) {
            bool raw = arg < 0 && !roots;
            if (r != 31 && (raw || (bias[r] != unknown && (!roots || i <= until))))
                result.push_back({pc, k, r, d, off + (raw ? 0 : bias[r]), imm[d]});
        };
        auto kill = [&](int reg) {
            bias[reg] = unknown;
            imm[reg]  = 0;
        };
        if (auto m = decMovXReg(w)) {
            bias[d] = bias[m->src];
            imm[d]  = imm[m->src];
            if (arg >= 0 && !roots && d >= 19 && d <= 28 && bias[d] == 0) saved[d] = true;
        } else if (auto a = decAddXUimm(w)) {
            emit('a', a->imm);
            bias[d] = bias[r] == unknown ? unknown : bias[r] + int(a->imm);
            imm[d]  = 0;
        } else if ((w & 0x3a000000u) == 0x28000000u || (w & 0x3b000000u) == 0x39000000u
                   || (w & 0x3b200000u) == 0x38000000u) {
            bool pair = !(w & (1u << 28)), vec = w & (1u << 26), load = w & (1u << 22);
            bool scaled = !pair && (w & (1u << 24));
            int  mode = scaled ? 0 : (w >> (pair ? 23 : 10)) & 3, size = w >> 30;
            int  scale = pair ? (vec ? size + 2 : 2 + (size >> 1)) : vec && (w & (1u << 23)) ? 4 : size;
            int  delta = pair   ? int(signExt((w >> 15) & 127, 7)) * (1 << scale)
                       : scaled ? int((w >> 10) & 4095) << scale
                                : int(signExt((w >> 12) & 511, 9));
            char k     = (vec ? "bhsdq" : "bhwx")[scale];
            if (!vec && pair && scale == 3 && load) k = 'p';
            if (!vec && !pair && !size && mode == 3 && load) k = 'n';
            if (pair || vec || !(w & (1u << 23))) emit(load ? k : char(k - 'a' + 'A'), mode == 1 ? 0 : delta);
            if ((mode & 1) && bias[r] != unknown) bias[r] += delta;
            if (!vec && load) {
                auto restore = [&](int t) {
                    if ((r != 31 && r != 29) || t < 19) kill(t);
                };
                restore(d);
                if (pair) restore((w >> 10) & 31);
            }
        } else if ((w & 0xfc000000u) == 0x94000000u || (w & 0xfffffc1fu) == 0xd63f0000u) {
            for (int t = 0; t < 19; ++t) kill(t);
        } else if (auto z = decMovzW(w)) {
            kill(d);
            imm[d] = z->imm16;
        } else if (decMovWReg(w)) {
            bias[d] = unknown;
            imm[d]  = imm[(w >> 16) & 31];
        } else if ((w & 0x1f000000u) == 0x10000000u || decSubXUimm(w) || (w & 0xffe08000u) == 0x9b000000u) kill(d);
        else if (arg >= 0 && !roots) {
            auto b  = decBBl(w, pc);
            auto br = decBrBlr(w);
            if (w == kInsnRet || (b && !b->isBl) || (br && !br->isBlr))
                for (int t = 19; t <= 28; ++t)
                    if (saved[t]) bias[t] = imm[t] = 0;
        }
        if (roots && roots->count(pc)) {
            bias.fill(unknown);
            bias[(w & 0xfc000000u) == 0x94000000u ? 0 : d] = 0;
            until                                          = i + 40;
        }
        kill(31);
    }
    return result;
}

bool has(Fields const& f, std::string_view kinds, int off) {
    return off >= 0 && std::any_of(f.begin(), f.end(), [&](Access const& a) {
               return a.off == off && kinds.find(a.kind) != kinds.npos;
           });
}

uintptr_t address(RuntimeImage const& img, uintptr_t pc) {
    auto w = word(img, pc);
    if ((w & 0x9f000000u) == 0x10000000u) return pc + signExt(((w >> 3) & 0x1ffffc) | ((w >> 29) & 3), 21);
    if (auto a = decAddXUimm(w)) {
        for (int i = 1; i <= 12; ++i) {
            auto prev = pc - i * 4;
            if (auto page = decAdrp(word(img, prev), prev); page && page->rd == a->rn) return page->page + a->imm;
        }
    }
    return 0;
}

// Cereal installs a reader/writer pair after the field label. Only accept a
// transfer from the decoded value or a string assignment on a saved object.
int callback(RuntimeImage const& img, uintptr_t ref, char kind, bool allowSetter = false) {
    if (!ref) return -1;
    auto end = std::min(img.funcBounds(ref).second, ref + 64 * 4);
    for (auto pc = ref; pc < end; pc += 4) {
        auto fn = address(img, pc);
        if (!img.isText(fn) || (fn & 3) || img.funcBounds(fn).first != fn) continue;
        for (auto a : fields(img, fn)) {
            bool pair = kind == 'Q' && a.kind == 'X' && decStpXSigned(word(img, a.pc));
            if ((!pair && a.kind != kind) || a.base < 19 || a.base > 28) continue;
            for (int j = 1; j <= 12 && a.pc >= fn + j * 4; ++j) {
                auto w = word(img, a.pc - j * 4);
                if (kind == 'a') {
                    if (a.reg || a.off <= 0 || a.off % 8) break;
                    if (auto m = decMovXReg(w); m && m->dst == 1 && !m->src) return a.off;
                    if (auto q = decLdrQUimm(w); q && !q->rn && !q->off) return a.off;
                    if (auto l = decLdpXSigned(w); l && !l->rn && l->off == 8) return a.off;
                    continue;
                }
                if (auto l = decLdpXSigned(w); (pair || kind == 'X') && l && !l->rn && !l->off && l->rt1 == a.reg)
                    return a.off;
                if (pair) continue;
                auto load = kind == 'S' ? decLdrSUimm(w)
                          : kind == 'W' ? decLdrWUimm(w)
                          : kind == 'X' ? decLdrXUimm(w)
                          : kind == 'B' ? decLdrbUimm(w)
                                        : decLdrQUimm(w);
                if (load && load->rn == 0 && load->rt == a.reg && !load->off) return a.off;
            }
        }
        // Some readers pass the decoded scalar to a setter instead of storing it inline.
        if (!allowSetter) continue;
        auto [ins, count] = img.getInsns(fn, img.funcSize(fn) / 4);
        for (size_t i = 0; i < count; ++i) {
            auto call = decBBl(ins[i], fn + i * 4);
            if (!call || !call->isBl) continue;
            auto w     = word(img, img.resolveCallTarget(call->target));
            auto store = kind == 'X' ? decStrXUimm(w) : kind == 'W' ? decStrWUimm(w) : decStrbUimm(w);
            if (store && store->rn == 0 && store->rt == 1) return store->off;
        }
    }
    return -1;
}

void launchCtorFields(RuntimeImage const& img, AndroidGameAnchors& out) {
    auto& p = out.packets;
    if (out.levelSettingsDefaultCtorVa) {
        auto const ctor           = out.levelSettingsDefaultCtorVa;
        auto const [insns, count] = img.getInsns(ctor, img.funcSize(ctor) / 4);
        size_t     retIdx         = 0;
        while (retIdx < count && insns[retIdx] != kInsnRet) ++retIdx;
        auto const ctorEnd       = ctor + retIdx * 4;
        auto const defaultFields = fields(img, ctor, 0);
        int        force         = -1;
        for (auto a : defaultFields) {
            if (a.kind == 'B' && a.reg == 31 && decStrbUimm(word(img, a.pc)) && p.levelSettingsGameTypeOff >= 0
                && a.off > p.levelSettingsGameTypeOff && a.off < p.levelSettingsGeneratorOff)
                force = a.off;
            if (a.kind == 'W' && a.off == p.levelSettingsGeneratorOff && decStrWUimm(word(img, a.pc)))
                p.levelSettingsForceGameTypeOff = force;

            // The upper byte of the zeroed flag pair can also be cleared separately.
            if (a.reg != 31 || p.levelSettingsDayCycleStopTimeOff < 0 || a.off <= p.levelSettingsDayCycleStopTimeOff)
                continue;
            if (a.kind == 'H' && a.off + 1 == p.levelSettingsRainLevelOff - 3)
                p.levelSettingsImmutableWorldOff = a.off + 1;
            if (a.kind == 'B' && a.off == p.levelSettingsRainLevelOff - 3) p.levelSettingsImmutableWorldOff = a.off;
        }
        if (out.levelSettingsCommandsEnabledOff > 0 && p.levelSettingsDefaultSpawnOff > 0) {
            uint32_t permOff   = 0;
            int      permCount = 0;
            for (auto a : defaultFields) {
                if (a.pc >= ctorEnd) break;
                if (a.kind != 'a' || a.reg != 0 || a.off <= static_cast<int>(out.levelSettingsCommandsEnabledOff)
                    || a.off >= p.levelSettingsDefaultSpawnOff)
                    continue;
                bool followedByBl = false;
                for (int i = 1; i <= 6; ++i) {
                    auto pc = a.pc + i * 4;
                    if (pc >= ctorEnd) break;
                    if (auto b = decBBl(word(img, pc), pc)) {
                        followedByBl = b->isBl;
                        break;
                    }
                }
                if (!followedByBl) continue;
                auto const off = static_cast<uint32_t>(a.off);
                if (permCount == 0 || off != permOff) {
                    permOff = off;
                    ++permCount;
                }
            }
            if (permCount == 1) out.levelSettingsDefaultPermissionsOff = permOff;
        }
    }
    if (!out.levelSettingsFromLevelDataCtorVa || p.levelSettingsLanBroadcastIntentOff < 0) return;
    auto const fromDataFields = fields(img, out.levelSettingsFromLevelDataCtorVa, 0);
    for (size_t i = 0; i < fromDataFields.size(); ++i) {
        auto const& a = fromDataFields[i];
        if (a.kind != 'B' || a.reg == 31 || !decStrbUimm(word(img, a.pc))) continue;
        if (a.off > p.levelSettingsLanBroadcastIntentOff && a.off + 1 == p.levelSettingsDisablePlayerInteractionsOff)
            p.levelSettingsDaylightCycleOff = a.off;
        if (p.levelSettingsDisablePlayerInteractionsOff >= 0 && out.levelSettingsCommandsEnabledOff > 0
            && a.off == p.levelSettingsDisablePlayerInteractionsOff + 1
            && static_cast<uint32_t>(a.off + 2) == out.levelSettingsCommandsEnabledOff) {
            for (size_t j = i + 1; j < fromDataFields.size(); ++j) {
                auto const& next = fromDataFields[j];
                if (next.kind != 'B') continue;
                if (next.reg != 31 && decStrbUimm(word(img, next.pc)) && next.off > 0
                    && static_cast<uint32_t>(next.off) == out.levelSettingsCommandsEnabledOff)
                    out.levelSettingsCheatsEnabledOff = static_cast<uint32_t>(a.off);
                break;
            }
        }
    }
}

void rules(RuntimeImage const& img, AndroidGameAnchors& out, uintptr_t vt, uintptr_t registration) {
    auto& p = out.packets;
    if (!vt || !registration) return;
    auto installs = [&](uintptr_t fn, Fields const& accesses) {
        for (auto a : accesses) {
            if (a.kind != 'X') continue;
            for (int i = 1; i <= 32 && a.pc >= fn + i * 4; ++i) {
                auto pc = a.pc - i * 4;
                if (int(word(img, pc) & 31) == a.reg && address(img, pc) == vt) return a.off;
            }
        }
        return -1;
    };
    auto ctor = out.levelSettingsDefaultCtorVa;
    // Unwind cleanup after RET calls the destructor, which installs the same
    // vtable but uses a saved base whose writeback bias was reset at RET.
    auto [ctorIns, ctorCount] = img.getInsns(ctor, img.funcSize(ctor) / 4);
    size_t end                = 0;
    while (end < ctorCount && ctorIns[end] != kInsnRet) ++end;
    auto ctorEnd  = ctor + end * 4;
    auto accesses = fields(img, ctor, 0);
    std::erase_if(accesses, [&](Access const& a) { return a.pc >= ctorEnd; });
    p.levelSettingsGameRulesOff = installs(ctor, accesses);
    for (auto a : accesses) {
        if (a.kind != 'a' || a.reg != 0 || a.off <= 0) continue;
        for (int i = 1; i <= 6; ++i) {
            auto pc = a.pc + i * 4;
            if (pc >= ctorEnd) break;
            auto b = decBBl(word(img, pc), pc);
            if (!b || !b->isBl) continue;
            auto target = img.resolveCallTarget(b->target);
            if (installs(target, fields(img, target, 0)) == 0) p.levelSettingsGameRulesOff = a.off;
            break;
        }
    }
    // Follow the registration helpers and adjacent GameRules accessors. MADD's
    // accumulator must be the vector begin loaded by the same function.
    std::set<uintptr_t> methods{registration}, helpers, calls;
    struct Product {
        uintptr_t fn, pc;
        int       stride;
    };
    std::vector<Product> products;
    auto                 it = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), registration);
    for (int i = 0; i < 64 && it != img.ehStarts.end(); ++i, ++it) methods.insert(*it);
    auto [code, count] = img.getInsns(registration, img.funcSize(registration) / 4);
    for (size_t i = 0; i < count; ++i)
        if (auto b = decBBl(code[i], registration + i * 4); b && b->isBl && img.isText(b->target))
            methods.insert(b->target);
    for (auto fn : methods) {
        auto [ins, n] = img.getInsns(fn, img.funcSize(fn) / 4);
        for (size_t i = 0; i < n; ++i) {
            auto w = ins[i];
            if ((w & 0xffe08000u) != 0x9b000000u) continue;
            int acc = (w >> 10) & 31, dst = w & 31, stride = -1, vec = -1;
            for (size_t j = i; j && i - j < 24;) {
                auto prev = ins[--j];
                if (auto m = decMovzW(prev); stride < 0 && m && (m->rd == ((w >> 16) & 31) || m->rd == ((w >> 5) & 31)))
                    stride = m->imm16;
                if (auto l = decLdrXUimm(prev); vec < 0 && l && l->rt == acc && l->rn != 31) vec = l->off;
                if (auto l = decLdpXSigned(prev); vec < 0 && l && l->rt1 == acc && l->rn != 31) vec = l->off;
            }
            if (stride <= 0 || stride % 8 || acc == 31) continue;
            products.push_back({fn, fn + i * 4, stride});
            if (p.gameRuleStride < 0 && vec >= 0 && dst == 0 && has(fields(img, fn, 0), "xp", vec)) {
                p.gameRuleStride  = stride;
                p.gameRulesVecOff = vec;
            }
        }
    }
    if (p.gameRuleStride <= 0) return;
    Fields members;
    for (auto fn : methods) {
        std::set<uintptr_t> roots;
        for (auto m : products)
            if (m.fn == fn && m.stride == p.gameRuleStride) roots.insert(m.pc);
        if (roots.empty()) continue;
        helpers.insert(fn);
        for (auto a : fields(img, fn))
            if (a.kind == 'n' && a.off > 0 && a.off + 24 <= p.gameRuleStride)
                for (auto pc : roots)
                    if (pc < a.pc && a.pc <= pc + 16 * 4 && int(word(img, pc) & 31) == a.base)
                        p.gameRuleNameOff = a.off;
        for (auto a : fields(img, fn, -1, &roots)) members.push_back(a);
    }
    for (size_t i = 0; i < count; ++i) {
        auto pc = registration + i * 4;
        if (auto b = decBBl(code[i], pc); b && b->isBl && helpers.count(b->target)) calls.insert(pc);
    }
    auto writes = fields(img, registration, -1, &calls);
    writes.insert(writes.end(), members.begin(), members.end());
    std::set<int> ones, twos;
    for (auto a : writes)
        if (a.kind == 'B' && a.off >= 0 && a.off < p.gameRuleNameOff) {
            if (a.imm == 1) ones.insert(a.off);
            if (a.imm == 2) twos.insert(a.off);
        }
    for (int t : twos)
        if (ones.count(t) && ones.count(t - 1)) {
            p.gameRuleEnabledOff = t - 1;
            p.gameRuleTypeOff    = t;
            for (int v = t + 1; v < p.gameRuleNameOff; ++v)
                if (!(v % 4) && has(writes, "B", v) && has(writes, "W", v)) {
                    p.gameRuleValueOff = v;
                    break;
                }
            break;
        }
}
} // namespace playerGame

void resolvePhase1PlayerGamePacketAnchors(RuntimeImage const& img, AndroidGameAnchors& out) {
    using namespace playerGame;
    auto& p = out.packets;
    enum LaunchLabel {
        Seed = 12,
        GameType,
        Generator,
        Spawn,
        Multiplayer,
        Lan,
        DisableInteractions,
        CommandsEnabled,
        LegacyMultiplayer,
        LegacyLan,
        LegacyDisableInteractions,
        LevelId,
        LevelName
    };
    std::vector<std::string_view> const names{
        "15StartGamePacket",
        "15AddPlayerPacket",
        "16PlayerListPacket",
        "9GameRules",
        "Day Cycle Stop Time",
        "Rain Level",
        "Lightning Level",
        "doDayLightCycle",
        "doWeatherCycle",
        "UUID",
        "Actor Unique ID",
        "Player Name",
        "Seed",
        "Game Type",
        "Generator Type",
        "Default Spawn Block Position",
        "Multiplayer Game Intent",
        "LAN Broadcast Intent",
        "Disable Player Interactions",
        "Commands Enabled",
        "Was Multiplayer intended to be enabled?",
        "Was LAN broadcasting intended to be enabled?",
        "DisablePlayerInteractions ?",
        "Level ID",
        "Level Name"
    };
    auto cache = img.findRodataCstrExactBatch(names);
    auto table = [&](int i) {
        auto v = img.resolvePrimaryVtable(names[i], &cache);
        return v.size() == 1 ? v.front() : VtableCandidate{};
    };
    auto slot = [&](VtableCandidate const& v, int i) -> uintptr_t {
        return i >= 0 && size_t(i) < v.slots.size() ? img.resolveVeneer(v.slots[i]) : 0;
    };
    auto                   start = table(0), add = table(1), list = table(2);
    std::vector<uintptr_t> targets;
    for (size_t i = 4; i < names.size(); ++i)
        for (auto va : cache[names[i]]) targets.push_back(va);
    auto                                xrefs = img.findAdrpAddXrefsBatch(targets);
    std::vector<std::vector<uintptr_t>> refs(names.size());
    for (size_t i = 4; i < names.size(); ++i)
        for (auto va : cache[names[i]])
            for (auto pc : xrefs[va]) refs[i].push_back(pc);
    auto related = [&](uintptr_t pc, int label) -> uintptr_t {
        auto [lo, hi] = img.funcBounds(pc);
        for (auto ref : refs[label])
            if (ref >= lo && ref < hi) return ref;
        return 0;
    };
    for (auto ref : refs[7])
        if (related(ref, 8)) {
            rules(img, out, table(3).vtable, img.funcBounds(ref).first);
            break;
        }
    for (auto ref : refs[4]) {
        auto rain = related(ref, 5), lightning = related(ref, 6);
        if (!rain || !lightning) continue;
        auto lsFn  = img.funcBounds(ref).first;
        auto spawn = related(ref, Spawn), disable = related(ref, DisableInteractions);
        int  day = callback(img, ref, 'W'), r = callback(img, rain, 'S'), l = callback(img, lightning, 'S');
        if (spawn && disable && day >= 0 && r > day && l == r + 4) {
            p.levelSettingsSeedOff         = callback(img, related(ref, Seed), 'X', true);
            p.levelSettingsGameTypeOff     = callback(img, related(ref, GameType), 'W');
            p.levelSettingsGeneratorOff    = callback(img, related(ref, Generator), 'W');
            p.levelSettingsDefaultSpawnOff = callback(img, spawn, 'X');
            if (p.levelSettingsDefaultSpawnOff < 0) p.levelSettingsDefaultSpawnOff = callback(img, spawn, 'W');
            p.levelSettingsMultiplayerIntentOff         = callback(img, related(ref, Multiplayer), 'B');
            p.levelSettingsLanBroadcastIntentOff        = callback(img, related(ref, Lan), 'B');
            p.levelSettingsDisablePlayerInteractionsOff = callback(img, disable, 'B');
            if (int cmdOff = callback(img, related(ref, CommandsEnabled), 'B'); cmdOff > 0)
                out.levelSettingsCommandsEnabledOff = static_cast<uint32_t>(cmdOff);
        } else {
            // Preserve weather-only matches while looking for a complete launch schema or writer.
            if (day >= 0 && r > day && l == r + 4) {
                p.levelSettingsDayCycleStopTimeOff = day;
                p.levelSettingsRainLevelOff        = r;
                p.levelSettingsLightningLevelOff   = l;
            }
            day = -1;
            // BinaryStream labels and their scalar loads/stores share the same object.
            auto direct = fields(img, lsFn, 0);
            // All offsets are this-relative, including Seed read through X0 before the saved copy.
            auto nearest = [&](uintptr_t label, char kind) {
                if (!label) return -1;
                uintptr_t distance = 32 * 4;
                int       off      = -1;
                for (auto a : direct) {
                    auto delta = a.pc > label ? a.pc - label : label - a.pc;
                    if (a.kind == kind && delta < distance) {
                        distance = delta;
                        off      = a.off;
                    }
                }
                return off;
            };
            for (auto a : direct) {
                if ((a.kind != 'w' && a.kind != 'W') || a.base < 19 || a.base > 28) continue;
                if (a.off != nearest(ref, a.kind)) continue;
                char scalar = a.kind == 'w' ? 's' : 'S';
                int  first = nearest(rain, scalar), second = nearest(lightning, scalar);
                if (first <= a.off || second != first + 4) continue;
                if (a.kind == 'W') {
                    p.levelSettingsDayCycleStopTimeOff = a.off;
                    p.levelSettingsRainLevelOff        = first;
                    p.levelSettingsLightningLevelOff   = second;
                    continue;
                }
                day                         = a.off;
                r                           = first;
                l                           = second;
                auto read                   = [&](int label, char kind) { return nearest(related(ref, label), kind); };
                p.levelSettingsSeedOff      = read(Seed, 'x');
                p.levelSettingsGameTypeOff  = read(GameType, 'w');
                p.levelSettingsGeneratorOff = read(Generator, 'w');
                p.levelSettingsMultiplayerIntentOff         = read(LegacyMultiplayer, 'b');
                p.levelSettingsLanBroadcastIntentOff        = read(LegacyLan, 'b');
                p.levelSettingsDisablePlayerInteractionsOff = read(LegacyDisableInteractions, 'b');
                if (int cmdOff = read(CommandsEnabled, 'b'); cmdOff > 0)
                    out.levelSettingsCommandsEnabledOff = static_cast<uint32_t>(cmdOff);
                // BlockPos is serialized as three consecutive word reads before GameRules.
                int start = -1, count = 0;
                for (auto v : direct) {
                    if (v.base != a.base || v.kind != 'w') continue;
                    if (p.levelSettingsDisablePlayerInteractionsOff < 0
                        || v.off <= p.levelSettingsDisablePlayerInteractionsOff || v.off >= p.levelSettingsGameRulesOff)
                        continue;
                    if (!count || v.off != start + count * 4) {
                        start = v.off;
                        count = 0;
                    }
                    if (++count == 3) {
                        p.levelSettingsDefaultSpawnOff = start;
                        break;
                    }
                }
                break;
            }
        }
        if (day >= 0 && r > day && l == r + 4) {
            p.levelSettingsDayCycleStopTimeOff = day;
            p.levelSettingsRainLevelOff        = r;
            p.levelSettingsLightningLevelOff   = l;
            break;
        }
    }
    launchCtorFields(img, out);
    auto writers = [&](auto const& v) {
        std::set<uintptr_t> fns;
        for (int i : {int(out.packetWriteSlot), int(out.packetWriteWithModeSlot)})
            if (auto fn = slot(v, i); fn && img.funcSize(fn) > 0x20) fns.insert(fn);
        return fns;
    };
    auto written = [&](auto const& v) {
        Fields all;
        for (auto fn : writers(v)) {
            auto f = fields(img, fn, 0);
            all.insert(all.end(), f.begin(), f.end());
        }
        return all;
    };
    auto sw = written(start);
    auto sh = fields(img, out.cnhHandleStartGameVa, 2);
    for (auto a : sh)
        if (a.kind == 'a' && a.off > 0 && has(sw, "a", a.off))
            if (p.startGameSettingsOff < 0 || a.off < p.startGameSettingsOff) p.startGameSettingsOff = a.off;
    for (auto f : {&sh, &sw})
        for (auto a : *f) {
            if (p.startGamePosOff >= 0 || a.kind != 'x' || !has(*f, "x", a.off + 8) || !has(*f, "w", a.off + 16))
                continue;
            int pos = a.off + 20;
            if (f == &sh ? !(has(sh, "a", pos) && has(sh, "a", pos + 12))
                         : !(has(sw, "s", pos) && has(sw, "s", pos + 4) && has(sw, "s", pos + 8)
                             && has(sw, "s", pos + 12) && has(sw, "s", pos + 16)))
                continue;
            p.startGameEntityIdOff       = a.off;
            p.startGameRuntimeIdOff      = a.off + 8;
            p.startGamePlayerGameTypeOff = a.off + 16;
            p.startGamePosOff            = pos;
            p.startGameRotOff            = pos + 12;
        }
    if (p.startGameSettingsOff >= 0) {
        for (auto idRef : refs[LevelId]) {
            auto nameRef = related(idRef, LevelName);
            if (!nameRef) continue;
            int idOff   = callback(img, idRef, 'a');
            int nameOff = callback(img, nameRef, 'a');
            if (idOff > 0 && nameOff > idOff
                && (p.startGameRotOff < 0 || p.startGameSettingsOff + idOff > p.startGameRotOff)) {
                p.startGameLevelIdOff   = p.startGameSettingsOff + idOff;
                p.startGameLevelNameOff = p.startGameSettingsOff + nameOff;
                break;
            }
        }
    }
    if (p.startGameLevelIdOff < 0 || p.startGameLevelNameOff < 0) {
        auto startWriters  = writers(start);
        auto nearestString = [&](uintptr_t fn, uintptr_t ref, int minOff, int maxOff) {
            uintptr_t bestPc  = 0;
            int       bestOff = -1;
            for (auto a : sw) {
                if (a.pc < fn || a.pc >= ref || ref - a.pc > 32 * 4) continue;
                if (a.kind != 'b' || a.off <= 0 || (minOff >= 0 && a.off <= minOff) || (maxOff >= 0 && a.off > maxOff)
                    || a.off % 8)
                    continue;
                if (!has(sw, "a", a.off + 1) || !has(sw, "x", a.off + 8)) continue;
                if (a.pc > bestPc) {
                    bestPc  = a.pc;
                    bestOff = a.off;
                }
            }
            return bestOff;
        };
        for (auto idRef : refs[LevelId]) {
            auto fn = img.funcBounds(idRef).first;
            if (!startWriters.count(fn)) continue;
            auto nameRef = related(idRef, LevelName);
            if (!nameRef) continue;
            int idOff = nearestString(fn, idRef, p.startGameRotOff, -1);
            if (idOff < 0) continue;
            int nameOff = nearestString(fn, nameRef, idOff, idOff + 48);
            if (nameOff < 0) continue;
            p.startGameLevelIdOff   = idOff;
            p.startGameLevelNameOff = nameOff;
            break;
        }
    }
    auto legacy = [](Fields const& f) {
        int uuid = -1, name = -1, last = -1;
        for (auto a : f) {
            if (a.kind == 'x') {
                if (uuid < 0 && last >= 0 && a.off == last + 8) uuid = last;
                last = a.off;
            }
            if (name < 0 && (a.kind == 'b' || a.kind == 'n') && has(f, "a", a.off + 1) && has(f, "p", a.off + 8))
                name = a.off;
        }
        return std::pair{uuid, name};
    };
    auto aw = written(add);
    auto ah = fields(img, out.cnhHandleAddPlayerVa, 2);
    for (auto a : ah) {
        if (a.kind == 'a' && a.reg == 0)
            for (int i = 1; i <= 6; ++i) {
                auto pc = a.pc + i * 4;
                auto b  = decBBl(word(img, pc), pc);
                if (!b || !b->isBl) continue;
                auto fn = img.resolveCallTarget(b->target);
                auto x  = decLdrXUimm(word(img, fn));
                if (x && !x->rt && !x->rn && word(img, fn + 4) == kInsnRet && p.addPlayerTargetUniqueIdOff < 0)
                    p.addPlayerTargetUniqueIdOff = a.off + x->off;
                break;
            }
        if ((a.kind == 'p' || a.kind == 'a' || a.kind == 'q') && has(aw, "apq", a.off) && has(ah, "a", a.off + 16)
            && has(ah, "x", a.off + 40)) {
            p.addPlayerUuidOff      = a.off;
            p.addPlayerNameOff      = a.off + 16;
            p.addPlayerRuntimeIdOff = p.addPlayerNameOff + 24;
            for (auto t : ah)
                if (t.kind == 'w' && t.pc + 6 * 4 >= a.pc && t.pc <= a.pc + 6 * 4) p.addPlayerGameTypeOff = t.off;
        }
        if (a.kind == 'd' && has(ah, "s", a.off + 8)) {
            for (auto pos : ah)
                if (pos.kind == 'a' && pos.reg == 1 && pos.pc > a.pc && pos.pc < a.pc + 6 * 4) {
                    p.addPlayerPosOff     = pos.off;
                    p.addPlayerRotOff     = a.off;
                    p.addPlayerHeadYawOff = a.off + 8;
                }
        }
    }
    if (has(aw, "sd", p.addPlayerPosOff) && has(aw, "sd", p.addPlayerRotOff) && has(aw, "s", p.addPlayerHeadYawOff)) {
        auto [u, name]               = legacy(aw);
        p.addPlayerUuidOff           = u;
        p.addPlayerNameOff           = name;
        p.addPlayerTargetUniqueIdOff = -1;
        bool named = false, yaw = false;
        int  abilities = -1;
        for (auto a : aw) {
            if (a.kind == 'h' && (word(img, a.pc) & 0xffe00c00u) == 0x78400c00u) abilities = a.base;
            if (a.kind == 'p' && a.off == name + 8) named = true;
            if (a.kind == 's' && a.off == p.addPlayerHeadYawOff) yaw = true;
            if (named && a.kind == 'x' && a.off != u && a.off != u + 8) {
                p.addPlayerRuntimeIdOff = a.off;
                named                   = false;
            }
            if (yaw && a.kind == 'w') {
                p.addPlayerGameTypeOff = a.off;
                yaw                    = false;
            }
            if (a.kind == 'x' && a.base == abilities && a.off != u && a.off != u + 8 && p.addPlayerTargetUniqueIdOff < 0
                && (word(img, a.pc) & 0xfff00c00u) == 0xf8500000u)
                p.addPlayerTargetUniqueIdOff = a.off;
        }
    }

    auto dtor     = slot(list, 0);
    auto df       = fields(img, dtor, 0);
    auto raw      = fields(img, dtor);
    auto [ins, n] = img.getInsns(dtor, img.funcSize(dtor) / 4);
    for (auto a : df) {
        if (a.kind != 'p' && !(a.kind == 'x' && has(df, "x", a.off - 8))) continue;
        int end = a.kind == 'p' ? int((word(img, a.pc) >> 10) & 31) : a.reg;
        for (size_t i = 0; i < n; ++i) {
            auto sub = decSubXUimm(ins[i]);
            if (!sub || sub->rn != end || !sub->imm || sub->imm % 8) continue;
            int stride = sub->imm;
            if (stride <= p.playerListEntryStride) continue;
            p.playerListEntriesVecOff = a.kind == 'p' ? a.off : a.off - 8;
            p.playerListEntryStride   = stride;
            for (auto t : raw) {
                if (t.kind != 'w' || (t.base != end && t.base != sub->rd)) continue;
                int tag = t.off < 0 ? stride + t.off : t.off;
                if (tag <= 0 || tag + 4 > stride) continue;
                int  dispatch = -1;
                bool cmn      = false;
                for (int j = 1; j <= (cmn ? 16 : 8); ++j) {
                    auto w = word(img, t.pc + j * 4);
                    if ((w & 0xfffffc1fu) == 0x3100041fu && int((w >> 5) & 31) == t.reg && t.off < 0) cmn = true;
                    if (cmn && (w & 0xffe0fc00u) == 0xf8607800u && int((w >> 16) & 31) == t.reg) dispatch = w & 31;
                    bool call = (w & 0xfffffc1fu) == 0xd63f0000u && int((w >> 5) & 31) == dispatch;
                    bool cmp  = (w & 0xfffffc1fu) == 0x7100041fu && int((w >> 5) & 31) == t.reg;
                    bool zero = (w & 0x7e000000u) == 0x34000000u && int(w & 31) == t.reg;
                    auto cond = word(img, t.pc + (j + 1) * 4);
                    if (!call && (j > 8 || (!zero && !(cmp && (cond & 0xff00001eu) == 0x54000000u)))) continue;
                    p.playerListIsVariantLayout  = true;
                    p.playerListVariantTagOff    = tag;
                    p.playerListVariantAddTag    = 1;
                    p.playerListVariantRemoveTag = 0;
                }
            }
        }
    }
    if (p.playerListIsVariantLayout) {
        for (auto id : refs[10]) {
            auto [lo, hi]  = img.funcBounds(id);
            uintptr_t uuid = 0, earlier = 0, name = hi;
            for (auto ref : refs[9])
                if (ref >= lo && ref < id) uuid = std::max(uuid, ref);
            for (auto ref : refs[11])
                if (ref > id && ref < name) name = ref;
            if (!uuid || name == hi) continue;
            int u = callback(img, uuid, 'Q'), x = callback(img, id, 'X'), s = callback(img, name, 'a');
            if (u < 0 || x != u + 16 || s != x + 8 || s + 24 > p.playerListVariantTagOff) continue;
            p.playerListAddUuidOff     = u;
            p.playerListAddUniqueIdOff = x;
            p.playerListAddNameOff     = s;
            for (auto ref : refs[9])
                if (ref >= lo && ref < uuid) earlier = std::max(earlier, ref);
            p.playerListRemoveUuidOff = earlier ? std::max(0, callback(img, earlier, 'Q')) : 0;
            break;
        }
    } else {
        auto rf = fields(img, slot(list, out.packetReadImplSlot), 0);
        for (auto a : written(list))
            if (a.kind == 'b' && has(rf, "bB", a.off)) p.playerListActionOff = a.off;
        auto                                   seen = writers(list);
        std::vector<std::pair<uintptr_t, int>> queue;
        for (auto fn : seen) queue.emplace_back(fn, 0);
        for (size_t i = 0; i < queue.size(); ++i) {
            auto [fn, depth] = queue[i];
            auto wf          = fields(img, fn, 0);
            auto [u, name]   = legacy(wf);
            if (u >= 0 && name >= 0 && name + 24 <= p.playerListEntryStride)
                for (auto x : wf) {
                    if (x.kind != 'x' || x.off < 0 || x.off == u || x.off == u + 8 || x.off >= u + 24) continue;
                    p.playerListRemoveUuidOff = p.playerListAddUuidOff = u;
                    p.playerListAddUniqueIdOff                         = x.off;
                    p.playerListAddNameOff                             = name;
                    return;
                }
            if (depth == 3) continue;
            for (uintptr_t pc = fn, end = fn + img.funcSize(fn); pc < end; pc += 4) {
                auto b      = decBBl(word(img, pc), pc);
                auto target = b ? img.resolveCallTarget(b->target) : address(img, pc);
                if (depth < 2 && img.isText(target) && word(img, target) == 0xaa0203e0u) { // mov x0,x2
                    auto tail = decBBl(word(img, target + 4), target + 4);
                    if (tail && !tail->isBl && seen.insert(tail->target).second)
                        queue.emplace_back(tail->target, depth + 2);
                }
                if (img.isText(target) && !(target & 3) && img.funcBounds(target).first == target
                    && seen.insert(target).second)
                    queue.emplace_back(target, depth + 1);
            }
        }
    }
}
