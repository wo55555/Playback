// Included after AndroidPacketAnchorsPlayerGame.inl in AndroidGameAnchors.cpp.
namespace phase2EnvActor {
using namespace playerGame;
using Labels = std::unordered_map<std::string, uintptr_t>;

// A saved page register can serve several labels across calls in a binder.
uintptr_t materialized(RuntimeImage const& img, uintptr_t fn, uintptr_t pc) {
    auto add = decAddXUimm(word(img, pc));
    if (!add || add->rn < 19 || add->rn > 28) return address(img, pc);
    for (auto at = pc; at > fn;) {
        at -= 4;
        auto w = word(img, at);
        if ((w & 31) != add->rn) continue;
        if (auto page = decAdrp(w, at)) return page->page + add->imm;
        if (decMovXReg(w) || decAddXUimm(w) || decLdrXUimm(w) || decMovzW(w)) break;
    }
    return 0;
}

Labels labels(RuntimeImage const& img, uintptr_t fn) {
    Labels result;
    for (auto pc = fn, end = fn + img.funcSize(fn); pc < end; pc += 4) {
        auto va = materialized(img, fn, pc);
        if (va && img.isRodata(va)) if (auto s = img.readRodataCstr(va, 48)) result.emplace(*s, pc);
    }
    return result;
}

int nearest(Fields const& f, uintptr_t ref, std::string_view kinds, int base = -1) {
    int off = -1;
    uintptr_t best = 24 * 4;
    for (auto a : f) {
        if (a.off <= 0 || (base >= 0 && a.base != base) || kinds.find(a.kind) == kinds.npos) continue;
        auto distance = a.pc > ref ? a.pc - ref : ref - a.pc;
        if (distance < best) { best = distance; off = a.off; }
    }
    return off;
}

// The vptr access can advance a copy of this directly to the payload.
int payload(RuntimeImage const& img, Fields const& f, bool store = false) {
    std::set<int> offsets;
    for (auto a : f) {
        if (!a.off && a.kind == (store ? 'X' : 'x')) {
            auto w = word(img, a.pc);
            if ((w & 0xffa00c00u) == 0xf8000400u && signExt((w >> 12) & 511, 9) > 0)
                return int(signExt((w >> 12) & 511, 9));
        }
        if (!store && a.kind == 'a' && a.off > 0 && !(a.off % 4)) offsets.insert(a.off);
    }
    return offsets.size() == 1 ? *offsets.begin() : -1;
}

uintptr_t call(RuntimeImage const& img, uintptr_t pc) {
    auto b = decBBl(word(img, pc), pc);
    return b && b->isBl ? img.resolveCallTarget(b->target) : 0;
}

// A payload destructor may be inlined or called with the adjusted object.
int actorString(RuntimeImage const& img, uintptr_t fn, int base) {
    std::set<int> offsets;
    auto scan = [&](Fields const& f, int bias) {
        for (auto a : f) if ((a.kind == 'b' || a.kind == 'n') && a.off + bias >= base
                              && has(f, "x", a.off + 2 * int(sizeof(uintptr_t))))
            offsets.insert(a.off + bias);
    };
    auto d = fields(img, fn, 0);
    scan(d, 0);
    for (auto a : d) {
        if (!(a.kind == 'a' && !a.reg && a.off == base) && !(a.kind == 'X' && !a.base && payload(img, {a}, true) == base)) continue;
        for (auto pc = a.pc + 4; pc < std::min(fn + img.funcSize(fn), a.pc + 12 * 4); pc += 4)
            if (auto b = decBBl(word(img, pc), pc)) { scan(fields(img, img.resolveCallTarget(b->target), 0), base); break; }
    }
    return offsets.size() == 1 ? *offsets.begin() : -1;
}

// Vec2/Vec3 copies may use D, X or individual scalar transfers. Match the
// first component against the decoded value before considering the next label.
int transferOff(RuntimeImage const& img, uintptr_t ref, char kind, uintptr_t limit = 0, int minOff = 0) {
    if (!ref) return -1;
    if (kind == 'a') return callback(img, ref, kind);
    auto [start, stop] = img.funcBounds(ref);
    auto end = std::min(stop, ref + 64 * 4);
    if (limit) end = std::min(end, limit);
    for (auto pc = ref; pc < end; pc += 4) {
        auto fn = materialized(img, start, pc);
        if (!img.isText(fn) || (fn & 3) || img.funcBounds(fn).first != fn) continue;
        auto raw = fields(img, fn);
        for (auto a : raw) {
            if (a.base < 19 || a.base > 28 || a.off < 0) continue;
            if (kind == 'V' ? std::string_view("XDSW").find(a.kind) == std::string_view::npos : a.kind != kind) continue;
            for (auto src : raw) if (!src.base && src.pc < a.pc && src.pc + 12 * 4 >= a.pc && src.reg == a.reg
                && (src.kind == a.kind + ('a' - 'A') || (src.kind == 'p' && a.kind == 'X'))
                && (!src.off || (kind == 'V' && src.off > 0 && src.off <= 2 * int(sizeof(float))))
                && a.off - src.off >= minOff)
                return a.off - src.off;
        }
    }
    return -1;
}

void actor(RuntimeImage const& img, AndroidPacketAnchors& p, Labels l, Fields const& f, int base, int str) {
    auto member = [&](char const* key, std::string_view kinds, char transfer) {
        if (!l[key]) return -1;
        if (!base) return nearest(f, l[key], kinds);
        auto ref = l[key];
        auto end = img.funcBounds(ref).second;
        for (auto next : {"Target Runtime ID", "Actor Runtime ID", "Actor Type", "Position", "Velocity",
                          "Rotation", "Y Head Rotation", "Y Body Rotation", "Attributes List"}) {
            auto it = l.find(next);
            if (it != l.end() && it->second > ref) end = std::min(end, it->second);
        }
        // Generic schema callbacks also copy values at offset zero. Actor vectors
        // must follow the two IDs and the destructor-confirmed libc++ string.
        int minOff = transfer == 'V' ? str - base + 3 * int(sizeof(uintptr_t)) : 0;
        int rel = transferOff(img, ref, transfer, end, minOff);
        // Outlined binders install the reader/writer pair in a per-field helper.
        if (rel < 0 && transfer != 'a') {
            for (auto pc = ref; pc < end && pc < ref + 12 * 4; pc += 4) {
                auto helper = call(img, pc);
                if (!helper || !img.isText(helper)) continue;
                rel = transferOff(img, helper, transfer, 0, minOff);
                if (rel >= 0) break;
            }
        }
        return rel < 0 ? -1 : base + rel;
    };
    int id = member("Target Actor ID", "x", 'X'), runtime = member("Target Runtime ID", "x", 'X');
    int type = member("Actor Type", "bn", 'a'), pos = member("Position", "ads", 'V');
    int rot = member("Rotation", "ads", 'V'), head = member("Y Head Rotation", "s", 'S');
    int body = member("Y Body Rotation", "s", 'S');
    if (id < 0) id = member("Actor Unique ID", "x", 'X');
    if (runtime < 0) runtime = member("Actor Runtime ID", "x", 'X');
    if (base) {
        if (str <= base || (type >= 0 && type != str)) return;
        type = str;
        // Some schemas serialize the first two IDs through typed wrappers.
        // Only infer those wrappers when they fill the entire prefix before SSO.
        if (str - base == 2 * int(sizeof(int64_t))) {
            if (id < 0) id = base;
            if (runtime < 0) runtime = str - int(sizeof(int64_t));
        }
        if (rot < 0 && head > 0) rot = head - 2 * int(sizeof(float));
        if (pos < 0 && l["Position"] && rot - type == 3 * int(sizeof(uintptr_t)) + 6 * int(sizeof(float)))
            pos = type + 3 * int(sizeof(uintptr_t)); // libc++ string, position and velocity
        if (id != base || runtime != id + int(sizeof(int64_t)) || runtime >= type || pos <= type || rot <= pos) return;
    } else {
        if (type < 0) type = member("Actor Type", "a", 'a');
        if (type > 0 && has(f, "bn", type - 1)) --type;
        // BinaryStream reuses X/Y/Z for position, velocity and rotation.
        // Require the complete scalar sequence ending at both named yaws.
        std::vector<int> components;
        for (auto a : f) if (a.kind == 's' && a.pc > l["Actor Type"] && a.pc <= l["Y Body Rotation"])
            components.push_back(a.off);
        constexpr size_t rotation = 3 + 3, yaw = rotation + 2;
        if (components.size() == yaw + 2 && components[yaw] == head && components.back() == body) {
            for (size_t i = 1; i < components.size(); ++i)
                if (components[i] != components[i - 1] + int(sizeof(float))) return;
            pos = components.front();
            rot = components[rotation];
        }
        if (rot != head - 2 * int(sizeof(float)) && l["Rotation"] && has(f, "ads", head - 2 * int(sizeof(float))))
            rot = head - 2 * int(sizeof(float));
    }
    if (id <= 0 || runtime <= 0 || id == runtime || type <= 0 || pos <= 0 || rot <= 0 || head != rot + 8 || body != head + 4) return;
    p.addActorEntityIdOff = id; p.addActorRuntimeIdOff = runtime; p.addActorTypeStrOff = type;
    p.addActorPosOff = pos; p.addActorRotOff = rot; p.addActorHeadYawOff = head; p.addActorBodyYawOff = body;
}

void levelEvent(RuntimeImage const& img, AndroidPacketAnchors& p, Labels l, Fields const& f, int base) {
    auto member = [&](char const* key, char kind) {
        if (!l[key]) return -1;
        if (!base) return nearest(f, l[key], std::string_view(&kind, 1));
        int off = transferOff(img, l[key], kind == 'w' ? 'W' : 'S');
        return off < 0 ? -1 : base + off;
    };
    int id = member("Event Id", 'w'), data = member("Data", 'w'), x = member("X", 's');
    if (base && l["Position"]) {
        int pos = transferOff(img, l["Position"], 'V');
        if (pos >= 0) x = base + pos;
        else if (id == base && data - id == 4 * int(sizeof(float))) x = data - 3 * int(sizeof(float));
    } else if (member("Y", 's') != x + 4 || member("Z", 's') != x + 8) return;
    if (id > 0 && x == id + 4 && data == x + 12) {
        p.levelEventIdOff = id; p.levelEventPosOff = x; p.levelEventDataOff = data;
    }
}

void changeDimension(RuntimeImage const& img, AndroidPacketAnchors& p, Labels& l, Fields const& f, int base) {
    constexpr int step = sizeof(float);
    if (base > 0) {
        if (!l["Dimension ID"] || !l["Position"] || !l["Respawn"]) return;
        int rel = transferOff(img, l["Position"], 'V', l["Respawn"], sizeof(int32_t));
        if (rel < 0 && callback(img, l["Respawn"], 'B', true) == int(sizeof(int32_t)) + 3 * step)
            rel = sizeof(int32_t);
        if (rel != int(sizeof(int32_t))) return;
        p.changeDimensionDimOff = base;
        p.changeDimensionPosOff = base + rel;
        return;
    }
    // A typed dimension accessor can take the adjusted payload pointer instead of loading a word.
    int dim = nearest(f, l["Dimension ID"], "w");
    if (dim < 0) {
        for (auto a : f) if (a.kind == 'w' && a.off > 0 && has(f, "as", a.off + int(sizeof(int32_t)))) {
            if (dim > 0 && dim != a.off) return;
            dim = a.off;
        }
    }
    if (dim < 0) dim = payload(img, f);
    if (dim <= 0) return;
    int pos = dim + int(sizeof(int32_t));
    if (!has(f, "a", pos)) {
        int components = 0;
        for (auto v : f) {
            if (v.kind != 's') continue;
            if (v.off != pos + components * step) return;
            if (++components == 3) break;
        }
        if (components != 3) return;
    }
    p.changeDimensionDimOff = dim;
    p.changeDimensionPosOff = pos;
}

void playerAction(RuntimeImage const& img, AndroidPacketAnchors& p, Labels& l, Fields const& f, int base) {
    auto actionRef = l["Action"] ? l["Action"] : l["Action Type"];
    auto runtimeRef = l["Actor Runtime ID"] ? l["Actor Runtime ID"] : l["Runtime Entity ID"];
    int action = -1, runtime = -1;
    if (base > 0) {
        if (!actionRef || !runtimeRef) return;
        action = callback(img, actionRef, 'W', true);
        runtime = callback(img, runtimeRef, 'X', true);
        if (action < 0 || runtime < 0) return;
        action += base;
        runtime += base;
    } else {
        // Face is also a word. Only Action directly precedes the runtime ID.
        int namedAction = nearest(f, actionRef, "w"), namedRuntime = nearest(f, runtimeRef, "x");
        for (auto a : f) {
            if (a.kind != 'w' || a.off <= 0 || (namedAction > 0 && a.off != namedAction)) continue;
            int id = a.off + int(sizeof(int32_t));
            if (!has(f, "x", id) || (namedRuntime > 0 && id != namedRuntime)) continue;
            if (action > 0 && action != a.off) return;
            action = a.off;
            runtime = id;
        }
    }
    if (action <= 0 || runtime != action + int(sizeof(int32_t)) || runtime % alignof(uint64_t)) return;
    p.playerActionActionOff = action;
    p.playerActionRuntimeIdOff = runtime;
}

bool ruleLoop(RuntimeImage const& img, uintptr_t fn, AndroidPacketAnchors& p) {
    auto [ins, n] = img.getInsns(fn, img.funcSize(fn) / 4);
    bool stride = false;
    for (size_t i = 0; i < n; ++i) {
        auto w = ins[i];
        int back = (w & 0xfc000000u) == 0x14000000u ? int(signExt(w & 0x3ffffff, 26))
                 : (w & 0xff000010u) == 0x54000000u || (w & 0x7e000000u) == 0x34000000u
                     ? int(signExt((w >> 5) & 0x7ffff, 19)) : 0;
        if (back >= 0 || size_t(-back) > i) continue;
        auto first = i - size_t(-back);
        for (size_t j = first; j < i; ++j) {
            auto step = decSubXUimm(ins[j]);
            if (!step || step->rd != step->rn || step->rd == 31 || step->imm != p.gameRuleStride) continue;
            stride = true;
            // A subobject destructor takes the address of a member of this
            // element. String deallocation takes a loaded pointer instead.
            for (auto k = first; k < i; ++k) {
                auto member = decAddXUimm(ins[k]);
                if (!member || member->rd || member->rn != step->rd || member->imm <= 0 || member->imm >= step->imm) continue;
                if ((ins[k + 1] & 0xfc000000u) == 0x94000000u) p.gameRuleNeedsDefaultCtor = true;
            }
        }
    }
    return stride;
}

void ruleVector(RuntimeImage const& img, AndroidPacketAnchors& p, uintptr_t fn, Fields const& write) {
    auto d = fields(img, fn, 0);
    int vec = payload(img, d, true);
    bool step = ruleLoop(img, fn, p);
    for (auto pc = fn, end = fn + img.funcSize(fn); !step && pc < end; pc += 4)
        if (auto callee = call(img, pc); callee && img.isText(callee)) step = ruleLoop(img, callee, p);
    for (auto a : write) if (a.kind == 'a' && a.off > 0) {
        bool pair = has(d, "p", a.off) || (has(d, "x", a.off) && has(d, "x", a.off + 8));
        if (vec == a.off || (pair && step)) p.gameRulesChangedVecOff = a.off;
    }
}

// Both layouts have a CompositeSchema. Only the owning layout initializes a
// pointer to the next member via STR XZR,[tmp,#off]! followed by STR tmp.
bool ruleSentinel(RuntimeImage const& img, Access const& a, AndroidPacketAnchors const& p) {
    if (a.kind != 'X' || a.reg == 31 || a.off <= p.gameRuleNameOff || a.off + 16 > p.gameRuleStride) return false;
    auto pre = word(img, a.pc - 4);
    return (pre & 0xffe00fffu) == (0xf8000c1fu | (unsigned(a.reg) << 5))
        && signExt((pre >> 12) & 511, 9) == a.off + int(sizeof(uintptr_t));
}

// Some schemas inline the entire constructor after an allocator virtual call.
// The codec supplies zeroed storage. Recover the remaining initializers from
// that block, including the self-relative tree sentinel and the D literal.
void inlineRuleCtor(RuntimeImage const& img, AndroidPacketAnchors& p, uintptr_t fn, uintptr_t alloc) {
    auto saved = decMovXReg(word(img, alloc + 4));
    if (!saved || saved->src || saved->dst < 19 || saved->dst > 28) return;
    struct Init {
        int enabled, flags, sentinel, config;
        uint64_t value;
    } init{p.gameRuleEnabledOff, -1, -1, -1, 0};
    int tag = -1;
    bool enabled = false, editable = false;
    auto raw = fields(img, fn);
    for (auto a : raw) {
        if (a.pc <= alloc || a.base != saved->dst || a.off < 0 || a.off >= p.gameRuleStride) continue;
        if (a.kind == 'H' && a.off == init.enabled && a.imm == 1) enabled = true;
        if (a.kind == 'W' && a.reg == 31 && a.off > p.gameRuleValueOff && a.off < p.gameRuleNameOff) tag = a.off;
        if (a.kind == 'W' && a.off > p.gameRuleNameOff && a.off + 4 < p.gameRuleStride) {
            for (auto at = a.pc; at > alloc && a.pc - at < 24; at -= 4)
                if (word(img, at - 4) == (0x3200c3e0u | unsigned(a.reg))) init.flags = a.off; // MOV Wn,#0x01010101
        }
        if (a.kind == 'B' && init.flags >= 0 && a.off == init.flags + 4 && a.reg != 31) editable = true;
        if (ruleSentinel(img, a, p)) init.sentinel = a.off;
        if (a.kind != 'D' || init.sentinel < 0 || a.off <= init.sentinel || a.off + 8 > p.gameRuleStride) continue;
        for (auto src : raw) {
            if (src.kind != 'd' || src.reg != a.reg || src.pc <= alloc || src.pc >= a.pc) continue;
            for (auto at = src.pc; at > alloc; at -= 4) {
                auto page = decAdrp(word(img, at - 4), at - 4);
                if (!page || page->rd != src.base) continue;
                auto va = page->page + src.off;
                if (img.isRodata(va) && img.isRodata(va + sizeof(init.value) - 1)) {
                    init.config = a.off;
                    std::memcpy(&init.value, reinterpret_cast<void const*>(va), sizeof(init.value));
                }
                break;
            }
        }
    }
    if (init.sentinel >= 0) p.gameRuleNeedsDefaultCtor = true;
    if (!enabled || !editable || tag < 0 || init.config < 0 || init.sentinel <= init.flags + 4) return;
    p.gameRuleVariantTagOff = tag;
    p.gameRuleInlineFlagsOff = init.flags;
    p.gameRuleInlineSentinelOff = init.sentinel;
    p.gameRuleInlineConfigOff = init.config;
    p.gameRuleInlineConfigVal = init.value;
}

void ruleCtor(RuntimeImage const& img, AndroidPacketAnchors& p, uintptr_t fn) {
    auto [ins, n] = img.getInsns(fn, img.funcSize(fn) / 4);
    for (size_t i = 0; i + 3 < n; ++i) {
        auto z = decMovzW(ins[i]);
        if (!z || z->rd > 1 || z->imm16 != p.gameRuleStride) continue;
        size_t j = i + 1;
        for (; j < n && j <= i + 12; ++j)
            if (decBBl(ins[j], fn + j * 4) || decBrBlr(ins[j])) break;
        if (j + 1 >= n || j > i + 12) continue;
        if (z->rd == 1) {
            auto br = decBrBlr(ins[j]);
            if (br && br->isBlr) inlineRuleCtor(img, p, fn, fn + j * 4);
            continue;
        }
        if ((ins[j] & 0xfc000000u) != 0x94000000u) continue;
        bool saved = false;
        uintptr_t ctor = 0;
        for (size_t k = j + 1; k < n && k <= j + 10; ++k) {
            if (auto m = decMovXReg(ins[k])) {
                if (!m->dst) break;
                if (!m->src && m->dst >= 19 && m->dst <= 28) saved = true;
            }
            if (decBrBlr(ins[k]) || ins[k] == kInsnRet) break;
            if (decBBl(ins[k], fn + k * 4)) { ctor = call(img, fn + k * 4); break; }
        }
        if (!saved || !img.isText(ctor)) continue;
        auto writes = fields(img, ctor, 0);
        if (!std::any_of(writes.begin(), writes.end(), [&](auto a) { return ruleSentinel(img, a, p); })) continue;
        p.gameRuleNeedsDefaultCtor = true;
        for (auto a : writes) if (a.kind == 'W' && a.reg == 31 && a.off > p.gameRuleValueOff
            && a.off < p.gameRuleNameOff && decStrWUimm(word(img, a.pc))) {
#ifdef PLAYBACK_OFFLINE_ELF_LOADER
            // The offline mapping is released as soon as resolution returns.
            p.gameRuleDefaultCtorVa = ctor - img.loadBias;
#else
            p.gameRuleDefaultCtorVa = ctor;
#endif
            p.gameRuleVariantTagOff = a.off;
            return;
        }
    }
}

void ruleSchema(RuntimeImage const& img, AndroidPacketAnchors& p, uintptr_t ref, bool cereal) {
    auto [fn, end] = img.funcBounds(ref);
    auto l = labels(img, fn);
    if (cereal && (!l["Rule Name"] || !l["Rule Value"] || !l["Rule Can Be Modified"])) return;
    if (!cereal) {
        auto raw = fields(img, fn);
        for (auto a : raw) if (a.kind == 'b' && a.reg == 1 && a.base >= 19 && a.base <= 28
            && a.off > p.gameRuleNameOff && a.off < p.gameRuleStride && nearest(raw, ref, "b", a.base) == a.off)
            p.gameRuleEditableOff = a.off;
    }
    for (auto pc = fn; pc < end; pc += 4) {
        auto va = materialized(img, fn, pc);
        if (cereal && pc >= ref && pc < ref + 64 * 4 && img.isText(va) && img.funcBounds(va).first == va) {
            auto check = [&](uintptr_t leaf) {
                for (auto a : fields(img, leaf, 0)) if (a.kind == 'b' && !a.reg && a.off > p.gameRuleNameOff && a.off < p.gameRuleStride)
                    p.gameRuleEditableOff = a.off;
            };
            check(va);
            for (auto at = va, stop = va + img.funcSize(va); at < stop; at += 4)
                if (auto leaf = call(img, at); leaf && img.funcSize(leaf) <= 16 * 4) check(leaf);
        }
        if (va < img.relroRange.start || va >= img.relroRange.end || va % sizeof(uintptr_t)) continue;
        // Itanium references can name either the symbol or its address point.
        constexpr auto header = 2 * sizeof(uintptr_t);
        auto table = img.readRelroU64(va) ? va : va + header;
        if (table < img.relroRange.start + header || table >= img.relroRange.end || img.readRelroI64(table - header)) continue;
        auto ti = img.readRelroU64(table - sizeof(uintptr_t));
        if (ti < img.relroRange.start || ti > img.relroRange.end - header) continue;
        auto name = img.readRodataCstr(img.readRelroU64(ti + sizeof(uintptr_t)), 512);
        if (!name || name->find("8GameRule") == name->npos || (cereal && name->find("CompositeSchema") == name->npos)) continue;
        for (auto slot = table; slot + 8 <= img.relroRange.end && slot < table + 32 * 8; slot += 8) {
            auto method = img.resolveVeneer(img.readRelroU64(slot));
            if (!img.isText(method)) break;
            if (cereal) { if (!p.gameRuleDefaultCtorVa) ruleCtor(img, p, method); continue; }
            std::unordered_map<int, unsigned> tags;
            for (auto a : fields(img, method)) if (a.kind == 'w' && a.off > p.gameRuleValueOff && a.off < p.gameRuleNameOff) {
                // Each switch arm can reload the tag into a different register.
                for (auto at = a.pc + 4; at <= a.pc + 4 * 4 && at < method + img.funcSize(method); at += 4) {
                    auto w = word(img, at);
                    if ((w & 0x7fc00000u) != 0x71000000u || int((w >> 5) & 31) != a.reg) continue;
                    auto tag = (w >> 10) & 4095; // CMP or SUBS, W or X
                    if (tag >= 1 && tag <= 3) tags[a.off] |= 1u << tag;
                    break;
                }
                if (tags[a.off] == 14) p.gameRuleVariantTagOff = a.off;
            }
        }
    }
}
} // namespace phase2EnvActor

void resolvePhase2EnvActorPacketAnchors(RuntimeImage const& img, AndroidGameAnchors& out) {
    using namespace phase2EnvActor;
    auto& p = out.packets;
    std::vector<std::string_view> names{"13SetTimePacket", "16LevelEventPacket", "17RemoveActorPacket",
        "21ChangeDimensionPacket", "22GameRulesChangedPacket", "14AddActorPacket", "18PlayerActionPacket"};
    auto cache = img.findRodataCstrExactBatch(names);
    int eventBase = -1, actorBase = -1, str = -1;
    int dimensionBase = -1, actionBase = -1;
    for (size_t i = 0; i < names.size(); ++i) {
        auto tables = img.resolvePrimaryVtable(names[i], &cache);
        if (tables.size() != 1 || tables.front().slots.empty()) continue;
        auto const& slots = tables.front().slots;
        auto dtor = img.resolveVeneer(slots[0]);
        for (int slot : std::set<int>{out.packetWriteWithModeSlot, out.packetWriteWithCtxSlot, out.packetWriteSlot}) {
            if (slot < 0 || size_t(slot) >= slots.size()) continue;
            auto fn = img.resolveVeneer(slots[slot]);
            auto f = fields(img, fn, 0);
            if (f.empty()) continue;
            auto l = labels(img, fn);
            int base = payload(img, f);
            if (i == 1) {
                if (base > 0) eventBase = base;
                if (l["Event Id"]) levelEvent(img, p, l, f, 0);
            } else if (i == 3) {
                if (base > 0) dimensionBase = base;
                if (!p.hasChangeDimensionPacketLayout()) changeDimension(img, p, l, f, 0);
            } else if (i == 6) {
                if (base > 0) actionBase = base;
                if (!p.hasPlayerActionPacketLayout()) playerAction(img, p, l, f, 0);
            } else if (i == 4) {
                if (p.gameRuleStride > 0) ruleVector(img, p, dtor, f);
            } else if (i == 5) {
                if (l["Actor Type"]) actor(img, p, l, f, 0, -1);
                if (base <= 0) base = payload(img, fields(img, dtor, 0), true);
                if (base > 0) if (int type = actorString(img, dtor, base); type > 0) { actorBase = base; str = type; }
            } else {
                auto& off = i == 0 ? p.setTimeTimeOff : p.removeActorEntityIdOff;
                auto ref = i == 0 ? l["Time"] : l["Target Actor ID"];
                if (i == 2 && !ref) ref = l["Actor Unique ID"];
                int direct = nearest(f, ref, i == 2 ? "x" : "w");
                if (direct > 0) off = direct;
                else if (off < 0 && base > 0) off = base;
                else if (i == 2 && off < 0) {
                    std::set<int> reads;
                    for (auto a : f) if (a.kind == 'x' && a.off > 0) reads.insert(a.off);
                    if (reads.size() == 1) off = *reads.begin();
                }
            }
        }
    }
    std::vector<std::string_view> keys{"Rule Can Be Modified", "Can Be Modified By Player", "Y Body Rotation", "Event Id"};
    if (dimensionBase > 0 && !p.hasChangeDimensionPacketLayout()) keys.push_back("Respawn");
    if (actionBase > 0 && !p.hasPlayerActionPacketLayout()) {
        keys.push_back("Actor Runtime ID");
        keys.push_back("Runtime Entity ID");
    }
    auto seeds = img.findRodataCstrTailBatch(keys);
    std::vector<uintptr_t> targets;
    for (auto const& [key, hits] : seeds) targets.insert(targets.end(), hits.begin(), hits.end());
    auto refs = img.findAdrpAddXrefsBatch(targets);
    for (auto const& [key, hits] : seeds) for (auto va : hits) for (auto ref : refs[va]) {
        if (key == "Respawn") {
            if (p.hasChangeDimensionPacketLayout()) continue;
            auto l = labels(img, img.funcBounds(ref).first);
            changeDimension(img, p, l, {}, dimensionBase);
        } else if (key == "Actor Runtime ID" || key == "Runtime Entity ID") {
            if (p.hasPlayerActionPacketLayout()) continue;
            auto l = labels(img, img.funcBounds(ref).first);
            playerAction(img, p, l, {}, actionBase);
        } else if (key == "Y Body Rotation") {
            if (actorBase <= 0 || p.addActorEntityIdOff >= 0) continue;
            auto l = labels(img, img.funcBounds(ref).first);
            if (l["Y Head Rotation"] && l["Actor Type"]) actor(img, p, l, {}, actorBase, str);
        } else if (key == "Event Id") {
            if (eventBase > 0 && p.levelEventIdOff < 0) levelEvent(img, p, labels(img, img.funcBounds(ref).first), {}, eventBase);
        } else if (p.gameRuleStride > 0 && (key == "Rule Can Be Modified" || refs[va].size() == 1))
            ruleSchema(img, p, ref, key == "Rule Can Be Modified");
    }
}
