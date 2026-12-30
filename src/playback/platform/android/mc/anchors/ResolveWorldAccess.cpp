#include "playback/platform/android/mc/anchors/ResolveInternal.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/anchors/Arm64Decode.h"
#include "playback/platform/android/runtime/EntityComponentProbe.h"
#ifndef PLAYBACK_OFFLINE_ELF_LOADER
#include "playback/utils/Log.h"
#endif

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <thread>
#include <tuple>

namespace playback::platform::android::anchors_detail {

// Recover the virtual displacement from the load feeding a BR/BLR (including tail calls).
int virtualSlot(uint32_t const* ins, size_t at) {
    auto const br = decBrBlr(ins[at]);
    if (!br) return -1;
    for (size_t j = at; j > 0 && at - j < 24u;) {
        auto const ld = decLdrXUimm(ins[--j]);
        if (ld && ld->rt == br->rn) return ld->rn == 31 ? -1 : ld->off / 8;
        if (decBrBlr(ins[j]) || arm64decode::isBl(ins[j])) break;
    }
    return -1;
}

namespace {
std::set<int32_t> scheduledPopCounters(RuntimeImage const& img, uintptr_t helper);

bool matchesSceneStackQuery(RuntimeImage const& img, uintptr_t fn, std::set<int32_t> const& stackOffsets) {
    auto const [bytes, ins, n] = img.getFuncInsns(fn, 40);
    if (n < 20 || bytes != n * 4) return false;

    // Both vtable indices move between releases. Follow the saved mask and the
    // result of the virtual getSceneType call inside the scene iteration instead.
    bool   readsStack = false, masked = false, loop = false, returnsBool = false;
    int    maskReg = -1;
    size_t call    = n;
    for (size_t j = 0; j < n; ++j) {
        uint32_t const w = ins[j];
        if (call == n) {
            if (auto ld = decLdpXSigned(w); ld && ld->rn == 0 && stackOffsets.count(ld->off)) readsStack = true;
            auto mv = decMovWReg(w);
            if (!mv) mv = decMovXReg(w);
            if (mv && mv->src == 1 && mv->dst != 31) maskReg = mv->dst;
            auto const br = decBrBlr(w);
            if (readsStack && maskReg >= 0 && br && br->isBlr && virtualSlot(ins, j) > 0) call = j;
            continue;
        }
        // ands Wd, w0, Wmask (also covers tst); cset w0, ne.
        if ((w & 0xffe0ffe0u) == 0x6a000000u && static_cast<int>((w >> 16) & 31u) == maskReg) masked = true;
        if (masked && w == kInsnCsetW0Ne) returnsBool = true;
        if ((w & 0xff000010u) == 0x54000000u || (w & 0x7e000000u) == 0x34000000u) {
            auto const target = static_cast<int64_t>(j) + signExt((w >> 5) & 0x7ffffu, 19);
            if (target >= 0 && target < static_cast<int64_t>(call)) loop = true;
        } else if (auto b = decBBl(w, fn + j * 4); b && !b->isBl && b->target >= fn && b->target < fn + call * 4) {
            loop = true;
        }
    }
    return loop && returnsBool;
}

void resolveSceneStackQuery(ResolveContext& ctx) {
    auto&       out            = ctx.out;
    auto const& slots          = ctx.getSlots("SceneStack");
    auto const [bytes, ins, n] = ctx.img.getFuncInsns(out.sceneStackGetTopScreenNameVa, 40);
    std::set<int32_t> stackOffsets, loads;
    for (size_t j = 0; j < n; ++j) {
        if (auto ld = decLdpXSigned(ins[j]); ld && ld->rn == 0 && ld->off > 0) stackOffsets.insert(ld->off);
        if (auto ld = decLdrXUimm(ins[j]); ld && ld->rn == 0 && ld->off > 0) loads.insert(ld->off);
        if (decBrBlr(ins[j]) || arm64decode::isBl(ins[j]) || ins[j] == kInsnRet) break;
    }
    for (int32_t off : loads) {
        if (loads.count(off + 8)) stackOffsets.insert(off);
    }

    std::vector<int32_t> matches;
    for (size_t i = 0; i < slots.size() && !stackOffsets.empty(); ++i) {
        if (matchesSceneStackQuery(ctx.img, slots[i], stackOffsets)) matches.push_back(static_cast<int32_t>(i));
    }
    if (matches.size() == 1) {
        out.sceneStackIsOnSceneStackSlot = matches.front();
        out.sceneStackIsOnSceneStackVa   = slots[matches.front()];
        return;
    }
    out.notes.push_back(
        "SceneStack::isOnSceneStack: expected 1 matching slot, got " + std::to_string(matches.size())
        + "; getTopScreenName stack offsets=" + std::to_string(stackOffsets.size())
    );
#ifndef PLAYBACK_OFFLINE_ELF_LOADER
    playback::log::warn(game::activeContext(), out.notes.back());
#endif
}
} // namespace

void resolveScenePop(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& slots,
    std::vector<uintptr_t> const& eventRefs
) {
    std::set<uintptr_t> helpers;
    for (auto pc : eventRefs) helpers.insert(img.funcBounds(pc).first);
    std::set<std::pair<int, uintptr_t>> schedules;
    for (size_t i = 0; i < slots.size() && !helpers.empty(); ++i) {
        auto const [sz, ins, n] = img.getFuncInsns(slots[i]);
        bool readsNames = false, shift = false, multiply = false;
        for (size_t j = 0; j < n; ++j) {
            uint32_t const w = ins[j];
            if (auto ld = decLdpXSigned(w); ld && ld->rn == 1 && !ld->off) readsNames = true;
            if (auto ld = decLdrXUimm(w); ld && ld->rn == 1 && !ld->off) readsNames = true;
            // vector<string>::size(): divide the byte span by 8, then multiply by 3's inverse.
            shift           |= (w & 0xfffffc00u) == 0x9343fc00u || (w & 0xfffffc00u) == 0xd343fc00u;
            multiply        |= (w & 0xffe0fc00u) == 0x9b007c00u || (w & 0xffe0fc00u) == 0x1b007c00u;
            auto const call  = decBBl(w, slots[i] + j * 4);
            if (!call || !readsNames || !shift || !multiply) continue;
            auto const target = img.resolveVeneer(call->target);
            if (helpers.count(target)) schedules.emplace(static_cast<int>(i), target);
        }
    }
    if (schedules.size() != 1) return;
    auto const [slot, helper]     = *schedules.begin();
    out.sceneStackSchedulePopSlot = slot;
    out.sceneStackSchedulePopVa   = slots[slot];

    auto const counters = scheduledPopCounters(img, helper);
    std::vector<int> getters;
    for (size_t i = 0; i < slots.size(); ++i) {
        auto const [bytes, code, count] = img.getFuncInsns(slots[i], 2);
        if (bytes != 8 || count != 2 || code[1] != kInsnRet) continue;
        auto const ld = decLdrWUimm(code[0]);
        if (ld && !ld->rt && !ld->rn && counters.count(ld->off)) getters.push_back(static_cast<int>(i));
    }
    if (getters.size() == 1) {
        out.sceneStackGetScheduledPopCountSlot = getters.front();
        out.sceneStackGetScheduledPopCountVa   = slots[getters.front()];
    }
}

void resolveFetchEntity(RuntimeImage const& img, AndroidGameAnchors& out, std::vector<uintptr_t> const& slots) {
    std::vector<int> matches, runtimeMatches;
    for (size_t i = 0; i < slots.size(); ++i) {
        auto const [code, count] = img.getInsns(slots[i], 2);
        if (count != 2) continue;
        auto const ld           = decLdrXUimm(code[0]);
        auto const b            = decBBl(code[1], slots[i] + 4);
        bool const isThunk      = ld && !ld->rt && !ld->rn && b && !b->isBl;
        uintptr_t const target  = isThunk ? img.resolveVeneer(b->target) : slots[i];
        auto const [sz, ins, n] = img.getFuncInsns(target, 48);
        unsigned stage = 0, runtimeStage = 0;
        for (size_t j = 0; j < n; ++j) {
            auto const w = ins[j];
            if (savesSret(w) || w == kInsnRet || arm64decode::isBl(w)) break;
            if (isThunk) {
                if (runtimeStage == 0 && (w & 0xffc003ffu) == 0xf90003e1u) ++runtimeStage;      // str x1,[sp,...]
                else if (runtimeStage == 1 && (w & 0xffc003ffu) == 0x390003e2u) ++runtimeStage; // strb w2,[sp,...]
                else if (runtimeStage == 2 && (w & 0xff00001fu) == 0xb4000001u) {               // cbz x1
                    runtimeMatches.push_back(static_cast<int>(i));
                    break;
                }
            }
            if (stage == 0 && w == 0xb100043fu) ++stage;                      // cmn x1,#1
            else if (stage == 1 && (w & 0xffc003ffu) == 0xf90003e1u) ++stage; // str x1,[sp,...]
            else if (stage == 2 && (w & 0xff00001fu) == 0x54000000u) ++stage; // b.eq
            else if (stage == 3 && (w & 0xffffffe0u) == 0x12000040u) {        // and Wd,w2,#1
                matches.push_back(static_cast<int>(i));
                break;
            }
        }
    }
    if (matches.size() == 1) {
        out.levelFetchEntitySlot = matches.front();
        out.levelFetchEntityVa   = slots[matches.front()]; // Preserve the forwarding this adjustment.
    }
    if (runtimeMatches.size() == 1) {
        out.levelGetRuntimeEntitySlot = runtimeMatches.front();
        out.levelGetRuntimeEntityVa   = slots[runtimeMatches.front()];
    }
}

namespace {

std::vector<uintptr_t> directCalls(RuntimeImage const& img, uintptr_t fn, bool includeTail = false) {
    std::vector<uintptr_t> calls;
    auto const [sz, ins, n] = img.getFuncInsns(fn);
    for (size_t i = 0; i < n; ++i) {
        auto const b = decBBl(ins[i], fn + 4 * i);
        if (!b || (!b->isBl && (!includeTail || (b->target >= fn && b->target < fn + sz)))) continue;
        calls.push_back(img.resolveVeneer(b->target));
    }
    return calls;
}

// Follow the dense table load into the indexed group load. The field displacement is immaterial.
int componentStride(RuntimeImage const& img, uintptr_t hash) {
    auto const [size, p, n] = img.getFuncInsns(hash, 96);
    for (size_t i = 1; i < n; ++i) {
        if (p[i] == kInsnRet || arm64decode::isBl(p[i])) break;
        if ((p[i] & 0xFFFFFC00u) != 0x92401800u && (p[i] & 0xFFFFFC00u) != 0x12001800u) continue;
        unsigned const           index = p[i] & 31u;
        unsigned                 group = 32;
        std::array<uint32_t, 32> factors{};
        std::array<int64_t, 32>  scales{};
        for (size_t j = i > 12 ? i - 12 : 0; j < std::min(n, i + 10); ++j) {
            uint32_t const w  = p[j];
            unsigned const rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
            if ((w & 0x7FE00000u) == 0x52800000u) factors[rd] = (w >> 5) & 0xFFFFu;
            if ((w & 0x7FE00000u) == 0x72A00000u) factors[rd] = (factors[rd] & 0xFFFFu) | ((w << 11) & 0xFFFF0000u);
            if ((w & 0xFFE0FC00u) == 0xF8606800u) {
                for (size_t k = j; k > 0 && j - k < 8;) {
                    auto const ld = decLdrXUimm(p[--k]);
                    if (ld && ld->rt == rn) {
                        group = rd;
                        break;
                    }
                }
            }
            if (j == i) scales[index] = 1;
            if (j <= i) continue;
            if (w == kInsnRet || arm64decode::isBl(w)) break;
            // Track index coefficients through LSL and shifted ADD/SUB (including negative intermediates).
            unsigned const shift = (w >> 10) & 63u;
            if ((w & 0x7FE00000u) == 0x53000000u || (w & 0xFFC00000u) == 0xD3400000u) {
                unsigned const bits = w >> 31 ? 64 : 32;
                unsigned const left = bits - 1 - shift;
                if (left < 31 && ((w >> 16) & 63u) == left + 1) {
                    auto const scale = scales[rn] * (int64_t{1} << left);
                    scales[rd]       = scale >= INT32_MIN && scale <= INT32_MAX ? scale : 0;
                }
            }
            if ((w & 0x3FE00000u) == 0x0B000000u && shift < 31) {
                int64_t const sign  = (w & 0x40000000u) ? -1 : 1;
                auto const    scale = scales[rn] + scales[rm] * (sign * (int64_t{1} << shift));
                if (rn == group && scale > 0 && scale <= INT32_MAX) return static_cast<int>(scale);
                scales[rd] = scale >= INT32_MIN && scale <= INT32_MAX ? scale : 0;
            }
            // MADD/MUL, UMADDL/UMULL and SMADDL/SMULL. The factor may precede the index mask.
            unsigned const addend = (w >> 10) & 31u;
            if (group == 32 || (w & 0x7F008000u) != 0x1B000000u || (addend != group && addend != 31)) continue;
            unsigned const factor = rn == index ? factors[rm] : rm == index ? factors[rn] : 0;
            if (factor && factor <= INT32_MAX) return static_cast<int>(factor);
        }
    }
    return -1;
}

// The UUID is returned by value in x0:x1.
int uuidGetterOffset(RuntimeImage const& img, uintptr_t target) {
    auto const [q, count] = img.getInsns(img.resolveVeneer(target), 3);
    if (count != 3 || q[2] != kInsnRet) return -1;
    auto const pair = decLdpXSigned(q[0]);
    auto const move = decMovXReg(q[1]);
    return pair && pair->rn == 0 && pair->rt2 == 1 && move && move->dst == 0 && move->src == pair->rt1 ? pair->off : -1;
}

bool uuidPredicate(RuntimeImage const& img, uintptr_t fn, std::set<int>& offsets) {
    auto const [size, p, n] = img.getFuncInsns(fn, 160);
    int  off                = -1;
    bool found              = false;
    for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
        // The inlined getter loads a full UUID into one of the two CMEQ .2d operands.
        if (i + 1 < n && (p[i + 1] & 0xFFE0FC00u) == 0x6EE08C00u) {
            auto load = decLdrQUimm(p[i]);
            if ((p[i] & 0xFFE00C00u) == 0x3CC00000u) {
                load = MemOp{
                    static_cast<uint8_t>(p[i] & 31u),
                    static_cast<uint8_t>((p[i] >> 5) & 31u),
                    static_cast<int32_t>(signExt((p[i] >> 12) & 0x1FFu, 9))
                };
            }
            if (load && load->rn != 31 && load->off >= 0
                && (load->rt == ((p[i + 1] >> 5) & 31u) || load->rt == ((p[i + 1] >> 16) & 31u))) {
                offsets.insert(load->off);
                found = true;
            }
        }
        if (auto b = decBBl(p[i], fn + 4 * i); b && b->isBl) off = uuidGetterOffset(img, b->target);
        if (off < 0 || i + 3 >= n || !decLdpXSigned(p[i]) || (p[i + 1] & 0xFFE0FC1Fu) != 0xEB00001Fu
            || (p[i + 2] & 0xFFE0FC1Fu) != 0xFA400000u || p[i + 3] != 0x1A9F17E0u)
            continue;
        offsets.insert(off);
        found = true;
    }
    return found;
}

// A forwarding slot loads the implementation object into x0 and tail-calls its method.
uintptr_t levelThunkTarget(RuntimeImage const& img, uintptr_t slotVa, int32_t* offset = nullptr) {
    auto const [p, n] = img.getInsns(slotVa, 2);
    if (n != 2) return 0;
    auto const load = decLdrXUimm(p[0]);
    if (!load || load->rn || load->rt) return 0;
    auto const branch = decBBl(p[1], slotVa + 4);
    if (!branch || branch->isBl || !img.isText(branch->target)) return 0;
    if (offset) *offset = load->off;
    return img.resolveVeneer(branch->target);
}

// The vector result is three pointers. Tie the head load to the node used for the next link.
int runtimeListOffset(RuntimeImage const& img, uintptr_t fn, uintptr_t impl) {
    auto const [size, p, n] = img.getFuncInsns(fn, 384);
    std::array<int, 32> heads;
    heads.fill(-1);
    std::set<int> links;
    unsigned      zero  = 0;
    int           saved = -1, zeroQ = -1, manager = -1;
    bool          called = false, entry = true;
    for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
        auto const w = p[i];
        if (auto const b = decBBl(w, fn + 4 * i); b && b->isBl) {
            called |= img.resolveVeneer(b->target) == impl;
            entry   = false;
        }
        if (auto const mv = decMovXReg(w)) {
            heads[mv->dst] = heads[mv->src];
            if (entry && mv->src == 8) saved = mv->dst;
            if (entry && !mv->src) manager = mv->dst;
        }
        if (auto const ld = decLdrXUimm(w)) {
            if (!ld->off && heads[ld->rn] >= 0) links.insert(heads[ld->rn]);
            heads[ld->rt] = entry && (!ld->rn || ld->rn == manager) ? ld->off : -1;
        }
        if (!entry) continue;
        auto const result = [&](int rn) { return rn == 8 || rn == saved; };
        if ((w & 0xffffffe0u) == 0x6f00e400u) zeroQ = w & 31u; // movi vN.2d,#0
        if (auto st = decStrQUimm(w); st && result(st->rn) && st->rt == zeroQ && !st->off) zero |= 3;
        if (auto st = decStpXSigned(w);
            st && result(st->rn) && st->rt1 == 31 && st->rt2 == 31 && (st->off == 0 || st->off == 8))
            zero |= 3u << (st->off / 8);
        if (auto st = decStrXUimm(w); st && result(st->rn) && st->rt == 31 && st->off <= 16)
            zero |= 1u << (st->off / 8);
    }
    return called && zero == 7 && links.size() == 1 ? *links.begin() : -1;
}

void resolveActorList(RuntimeImage const& img, AndroidGameAnchors& out, std::vector<uintptr_t> const& slots) {
    if (!out.levelGetRuntimeEntityVa) return;
    auto const target               = levelThunkTarget(img, out.levelGetRuntimeEntityVa, &out.levelRuntimeActorMgrOff);
    out.levelGetRuntimeEntityImplVa = target ? target : img.resolveVeneer(out.levelGetRuntimeEntityVa);
    std::vector<std::tuple<int, int, int>> matches;
    for (size_t i = 0; i < slots.size(); ++i) {
        int32_t    mgr = -1;
        auto const fn  = levelThunkTarget(img, slots[i], &mgr);
        if (!fn || (target && mgr != out.levelRuntimeActorMgrOff)) continue;
        int const list = runtimeListOffset(img, fn, out.levelGetRuntimeEntityImplVa);
        if (list >= 0) matches.emplace_back(static_cast<int>(i), mgr, list);
    }
    if (matches.size() != 1) return;
    std::tie(out.levelGetRuntimeActorListSlot, out.levelRuntimeActorMgrOff, out.levelRuntimeActorListOff) = matches[0];
    out.levelGetRuntimeActorListVa = slots[out.levelGetRuntimeActorListSlot];
}

size_t userManagerLoad(uint32_t const* p, size_t n, int mgrOff) {
    unsigned self = 0;
    for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
        if (auto mv = decMovXReg(p[i]); mv && !mv->src && mv->dst >= 19 && mv->dst < 31 && !self) self = mv->dst;
        if (auto ld = decLdrXUimm(p[i]); ld && (!ld->rn || ld->rn == self) && ld->off == mgrOff && ld->rt != 31)
            return i;
    }
    return n;
}

bool isActiveUserWalker(RuntimeImage const& img, uintptr_t slotAddr, int mgrOff) {
    auto walks = [](uint32_t const* p, size_t n, unsigned reg) {
        bool begin = false, end = false, stride = false;
        for (size_t j = 0; j < n && p[j] != kInsnRet; ++j) {
            if (auto ld = decLdpXSigned(p[j]); ld && ld->rn == reg && ld->off == 8) begin = end = true;
            if (auto ld = decLdrXUimm(p[j]); ld && ld->rn == reg) {
                begin |= ld->off == 8;
                end   |= ld->off == 16;
            }
            if (auto add = decAddXUimm(p[j]); add && add->imm == 24 && add->rn != 31) stride = true;
        }
        return begin && end && stride;
    };
    auto helperWalks = [&](uintptr_t fn) {
        auto const [size, p, n] = img.getFuncInsns(fn, 128);
        return walks(p, n, 0);
    };
    int32_t mgr = -1;
    if (auto fn = levelThunkTarget(img, slotAddr, &mgr)) return mgr == mgrOff && helperWalks(fn);
    auto const [size, p, n] = img.getFuncInsns(slotAddr, 128);
    auto const load         = userManagerLoad(p, n, mgrOff);
    if (load == n) return false;
    bool frame = false;
    for (size_t i = 0; i < n && i < 24 && p[i] != kInsnRet; ++i) {
        auto const st  = decStpXPreIndex(p[i]);
        frame         |= (p[i] & 0xff8003ffu) == 0xd10003ffu || (st && st->rn == 31 && st->off < 0);
    }
    if (!frame) return false;
    if (walks(p + load + 1, n - load - 1, decLdrXUimm(p[load])->rt)) return true;
    for (size_t i = load + 1; i < n && p[i] != kInsnRet; ++i) {
        auto const b = decBBl(p[i], slotAddr + i * 4);
        if (b && b->isBl && helperWalks(img.resolveVeneer(b->target))) return true;
    }
    return false;
}

std::set<uintptr_t> slotDirectCalls(RuntimeImage const& img, uintptr_t va) {
    std::set<uintptr_t> calls;
    auto const [size, p, n] = img.getFuncInsns(va, 160);
    for (size_t i = 0; i < n; ++i) {
        if (auto b = decBBl(p[i], va + i * 4); b && b->isBl) calls.insert(img.resolveVeneer(b->target));
    }
    return calls;
}

void resolvePlayerEnumeration(ResolveContext& ctx) {
    auto const& img   = ctx.img;
    auto&       out   = ctx.out;
    auto const& slots = ctx.getSlots("Level");
    if (slots.empty()) return;
    constexpr auto type     = "NSt6__ndk110__function6__baseIFbRK6PlayerEEE";
    auto           refs     = img.findZtisExact(type);
    auto const     baseRefs = refs;
    // Include the concrete __func adapter and the public function wrapper.
    for (auto const& [va, name] : img.findRodataCstrSubstr("IFbRK6PlayerEEE")) {
        if (name.find("findPlayer") != std::string::npos || name.find("EntityContext") != std::string::npos) continue;
        if (name.find("__funcI") != std::string::npos && name.find("FbR6PlayerE") == std::string::npos
            && name.find("FbRS3_E") == std::string::npos)
            continue;
        RodataExactCache const cache{
            {name, {va}}
        };
        for (auto ti : img.findZtisExact(name, &cache)) refs.push_back(ti);
        for (auto const& vt : img.resolvePrimaryVtable(name, &cache, false)) refs.push_back(vt.vtable);
        refs.push_back(va);
    }
    std::set<int> adapters, baseSlots;
    for (auto const& [ref, pcs] : img.findAdrpAddXrefsBatch(refs)) {
        for (int slot : ctx.slotsFromXrefs(pcs, ctx.lvMap)) {
            adapters.insert(slot);
            if (std::find(baseRefs.begin(), baseRefs.end(), ref) != baseRefs.end()) baseSlots.insert(slot);
        }
    }
    if (baseSlots.size() == 1) adapters = baseSlots;
    int   s   = adapters.size() == 1 ? *adapters.begin() : -1;
    auto& gum = out.levelGameplayUserMgrOff;
    if (s >= 0 && gum < 0) levelThunkTarget(img, slots[s], &gum);
    std::set<int>       offsets;
    std::set<uintptr_t> callees;
    if (s >= 0) {
        auto const [size, p, n] = img.getFuncInsns(slots[s], 128);
        unsigned self           = 0;
        for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
            if (auto b = decBBl(p[i], slots[s] + i * 4); b && b->isBl) callees.insert(img.resolveVeneer(b->target));
            if (auto mv = decMovXReg(p[i]); mv && !mv->src && mv->dst >= 19 && !self) self = mv->dst;
            if (auto ld = decLdrXUimm(p[i]); ld && (!ld->rn || ld->rn == self)) offsets.insert(ld->off);
        }
    }
    std::vector<std::pair<int, int>> users;
    for (size_t i = 0; i < slots.size(); ++i) {
        int32_t    mgr = -1;
        auto const fn  = levelThunkTarget(img, slots[i], &mgr);
        if (fn) {
            auto const [leaf, count] = img.getInsns(fn, 2);
            if (count != 2 || leaf[0] != 0x91002000u || leaf[1] != kInsnRet) continue;
        } else {
            auto const [p, n] = img.getInsns(slots[i], 3);
            if (n != 3 || p[2] != kInsnRet) continue;
            auto const ld  = decLdrXUimm(p[0]);
            auto const add = decAddXUimm(p[1]);
            if (!ld || ld->rn || ld->rt == 31 || !add || add->rd || add->rn != ld->rt || add->imm != 8) continue;
            mgr = ld->off;
        }
        if (gum < 0 || mgr == gum) users.emplace_back(static_cast<int>(i), mgr);
    }
    auto loadsManager = [&](int i, int mgr) {
        auto const [size, p, n] = img.getFuncInsns(slots[i], 24);
        return userManagerLoad(p, n, mgr) < n;
    };
    if (users.size() > 1 && out.levelGetRuntimeActorListSlot > 0) {
        for (auto user : users) {
            if (user.first != out.levelGetRuntimeActorListSlot - 1) continue;
            users = {user}; // One candidate per slot.
            break;
        }
    }
    if (users.size() > 1) {
        std::erase_if(users, [&](auto const& user) {
            if (!offsets.empty()) return !offsets.count(user.second);
            for (int i = 0; i < static_cast<int>(slots.size()); ++i)
                if (i != user.first && loadsManager(i, user.second)) return false;
            return true;
        });
        if (users.size() > 1 && offsets.empty())
            std::erase_if(users, [&](auto const& user) {
                return std::none_of(slots.begin(), slots.end(), [&](auto va) {
                    return isActiveUserWalker(img, va, user.second);
                });
            });
    }
    if (users.size() == 1) {
        std::tie(out.levelGetActiveUsersSlot, out.levelGameplayUserMgrOff) = users[0];
        out.levelGetActiveUsersVa                                          = slots[out.levelGetActiveUsersSlot];
    }
    auto forwardingNeighbor = [&](int mid) {
        auto neighborCalls = [&](int i) {
            if (i < 0 || static_cast<size_t>(i) >= slots.size() || i == out.levelGetActiveUsersSlot
                || (gum >= 0 && !loadsManager(i, gum)))
                return std::set<uintptr_t>{};
            return slotDirectCalls(img, slots[i]);
        };
        auto const prev = neighborCalls(mid - 1);
        auto const next = neighborCalls(mid + 1);
        int        left = 0, right = 0;
        for (auto c : slotDirectCalls(img, slots[mid])) {
            left  += prev.count(c) && !next.count(c);
            right += next.count(c) && !prev.count(c);
        }
        if (left + right != 1) return -1;
        int const candidate = left ? mid - 1 : mid + 1;
        return img.funcSize(slots[mid]) > img.funcSize(slots[candidate]) ? candidate : -1;
    };
    int mutableSlot = -1;
    if (s < 0 && gum >= 0) {
        // Mutable and const overloads are consecutive and walk the same active-user vector.
        std::set<int> walkers;
        for (size_t i = 0; i < slots.size(); ++i) {
            if (isActiveUserWalker(img, slots[i], gum)) walkers.insert(static_cast<int>(i));
        }
        if (!walkers.empty()) mutableSlot = *walkers.begin();
        if (walkers.size() == 2 && *walkers.rbegin() == *walkers.begin() + 1) {
            s          = *walkers.rbegin();
            auto wraps = [&](int a, int b) {
                auto const target = levelThunkTarget(img, slots[b]);
                for (auto call : directCalls(img, slots[a])) {
                    if (call == slots[b] || (target && call == target)) return true;
                }
                return false;
            };
            if (adapters.count(mutableSlot) != adapters.count(s)) {
                if (adapters.count(mutableSlot)) std::swap(s, mutableSlot);
            } else if (wraps(mutableSlot, s) && !wraps(s, mutableSlot)) std::swap(s, mutableSlot);
        } else if (walkers.size() == 1) {
            // A const adapter may build a callback and call the mutable walker directly.
            int const  slot   = *walkers.begin();
            auto const walker = levelThunkTarget(img, slots[slot]);
            for (int i : {slot - 1, slot + 1}) {
                if (i < 0 || static_cast<size_t>(i) >= slots.size()) continue;
                auto const [size, p, n] = img.getFuncInsns(slots[i], 128);
                for (size_t j = userManagerLoad(p, n, gum); j < n && p[j] != kInsnRet; ++j) {
                    auto const b = decBBl(p[j], slots[i] + j * 4);
                    if (!b || !b->isBl || img.resolveVeneer(b->target) != (walker ? walker : slots[slot])) continue;
                    if (s >= 0) return;
                    s = i;
                    break;
                }
            }
        }
    }
    if (s < 0 && gum >= 0) {
        mutableSlot = -1;
        std::vector<std::pair<int, int>> triples;
        auto eligible = [&](int i) { return i != out.levelGetActiveUsersSlot && loadsManager(i, gum); };
        for (int k = 0; k + 2 < static_cast<int>(slots.size()); ++k) {
            if (!eligible(k) || !eligible(k + 1) || !eligible(k + 2)) continue;
            if (forwardingNeighbor(k + 1) == k && img.funcSize(slots[k + 2]) < img.funcSize(slots[k + 1]))
                triples.emplace_back(k, k + 1);
        }
        if (triples.size() > 1) {
            std::vector<std::pair<int, int>> walking;
            for (auto const& t : triples) {
                if (isActiveUserWalker(img, slots[t.first], gum) || isActiveUserWalker(img, slots[t.second], gum))
                    walking.push_back(t);
            }
            if (!walking.empty()) triples.swap(walking);
        }
        if (triples.size() == 2 && triples[1].first == triples[0].first + 2
            && triples[1].second == triples[0].second + 2)
            triples.pop_back();
        if (triples.size() == 1) std::tie(mutableSlot, s) = triples.front();
    }
    if (s < 0) return;
    out.levelForEachPlayerConstSlot = s;
    out.levelForEachPlayerConstVa   = slots[s];
    std::vector<std::pair<int, int>> adjacent;
    for (int i : {s - 1, s + 1}) {
        if (mutableSlot >= 0 && i != mutableSlot) continue;
        if (i < 0 || static_cast<size_t>(i) >= slots.size() || i == out.levelGetActiveUsersSlot) continue;
        int32_t    mgr = -1;
        auto const fn  = levelThunkTarget(img, slots[i], &mgr);
        if (fn && (gum == mgr || (gum < 0 && offsets.count(mgr) && callees.count(fn)))) adjacent.emplace_back(i, mgr);
        if (!fn && gum >= 0 && loadsManager(i, gum)) adjacent.emplace_back(i, gum);
    }
    if (adjacent.size() == 2) {
        int const candidate = forwardingNeighbor(s);
        std::erase_if(adjacent, [&](auto const& entry) { return entry.first != candidate; });
    }
    if (adjacent.size() == 1) {
        std::tie(out.levelForEachPlayerSlot, out.levelGameplayUserMgrOff) = adjacent[0];
        out.levelForEachPlayerVa                                          = slots[out.levelForEachPlayerSlot];
    }
}

void resolveUuidLookup(
    RuntimeImage const&                                img,
    AndroidGameAnchors&                                out,
    std::vector<uintptr_t> const&                      slots,
    std::vector<std::pair<uint32_t, uintptr_t>> const& hashes
) {
    std::set<int>    offsets;
    std::vector<int> matches;
    for (size_t s = 0; s < slots.size(); ++s) {
        auto const      target  = levelThunkTarget(img, slots[s]);
        uintptr_t const fn      = target ? target : slots[s];
        bool            found   = false;
        auto const [size, p, n] = img.getFuncInsns(fn, 160);
        for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
            auto const page = decAdrp(p[i], fn + 4 * i);
            if (!page) continue;
            for (size_t j = i + 1; j < std::min(n, i + 8); ++j) {
                auto const add = decAddXUimm(p[j]);
                if (!add || add->rn != page->rd) continue;
                uintptr_t const vt    = page->page + add->imm;
                auto const      range = img.relroRange;
                if (vt < range.start + 16 || vt + 8 > range.end || img.readRelroI64(vt - 16) != 0) break;
                uintptr_t const ti = mc::stripTag(img.readRelroU64(vt - 8));
                if (ti < range.start || ti > range.end - 16) break;
                auto const name = img.readRodataCstr(mc::stripTag(img.readRelroU64(ti + 8)));
                if (name && name->find("findPlayerByUUID") != std::string::npos) found = true;
                for (uintptr_t a = vt; a + 8 <= range.end && a < vt + 256; a += 8) {
                    auto const method = mc::stripTag(img.readRelroU64(a));
                    if (!img.isText(method)) break;
                    if (uuidPredicate(img, method, offsets)) found = true;
                }
                break;
            }
        }
        if (found) matches.push_back(static_cast<int>(s));
    }
    if (matches.size() == 1) {
        out.serverLevelGetPlayerByUuidSlot = matches.front();
        out.serverLevelGetPlayerByUuidVa   = slots[matches.front()];
    } else out.notes.push_back("ServerLevel::getPlayer(UUID): matching slots=" + std::to_string(matches.size()));
    // If the comparison was rescheduled, check the first consumer of each verified dense address.
    if (offsets.empty() && out.userEntityIdComponentStride > 0) {
        for (auto [id, hash] : hashes) {
            if (id != kUserEntityIdentifierComponentId || componentStride(img, hash) != out.userEntityIdComponentStride)
                continue;
            auto const [size, p, n] = img.getFuncInsns(hash, 96);
            for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
                auto const b = decBBl(p[i], hash + i * 4);
                if (!b || !b->isBl) continue;
                if (int off = uuidGetterOffset(img, b->target); off >= 0) offsets.insert(off);
                break;
            }
        }
    }
    if (offsets.size() == 1 && *offsets.begin() + 16 <= out.userEntityIdComponentStride)
        out.userEntityIdUuidOff = *offsets.begin();
    else out.notes.push_back("UserEntityIdentifierComponent: UUID offset missing, ambiguous or outside stride");
}

void resolveDimensionRequest(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& players,
    std::vector<uintptr_t> const& levels
) {
    std::set<std::pair<int, int>> matches;
    for (size_t s = 0; s < players.size(); ++s) {
        auto const [size, p, n] = img.getFuncInsns(players[s]);
        bool timeout            = false;
        for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
            if (auto mov = decMovzW(p[i]); mov && mov->imm16 == 300) {
                timeout = true;
                break;
            }
        }
        if (!timeout) continue;
        // Level receives the stack request in x2 even when construction is inlined.
        for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
            if (!arm64decode::blrReg(p[i])) continue;
            int const slot = virtualSlot(p, i);
            if (slot < 0 || static_cast<size_t>(slot) >= levels.size() || !levelThunkTarget(img, levels[slot]))
                continue;
            for (size_t j = i; j > 0 && i - j < 24;) {
                auto const w = p[--j];
                if (arm64decode::isBl(w) || decBrBlr(w)) break;
                if (auto add = decAddXUimm(w); add && add->rd == 2) {
                    if (add->rn == 31) matches.emplace(static_cast<int>(s), slot);
                    break;
                }
                if (auto mov = decMovXReg(w); mov && mov->dst == 2) break;
                if (auto load = decLdrXUimm(w); load && load->rt == 2) break;
            }
        }
    }
    if (matches.size() != 1) {
        out.notes.push_back("ServerPlayer::changeDimension: Level request matches=" + std::to_string(matches.size()));
        return;
    }
    std::tie(out.serverPlayerChangeDimensionSlot, out.levelRequestPlayerChangeDimensionSlot) = *matches.begin();
    out.serverPlayerChangeDimensionVa       = players[out.serverPlayerChangeDimensionSlot];
    out.levelRequestPlayerChangeDimensionVa = levels[out.levelRequestPlayerChangeDimensionSlot];
}

std::pair<int, uintptr_t> resolvePacketDispatchSlot(ResolveContext const& ctx, std::string const& packetName) {
    auto const& dispatch = ctx.getSlots(("Dispatcher_" + packetName).c_str());
    auto const& handlers = ctx.getSlots("ClientNetworkHandler"); // Includes LegacyClientNetworkHandler.
    if (dispatch.size() > 2) {
        auto const [size, p, n] = ctx.img.getFuncInsns(ctx.img.resolveVeneer(dispatch[2]), 16);
        for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
            int const slot = virtualSlot(p, i);
            if (slot > 0 && static_cast<size_t>(slot) < handlers.size() && ctx.concreteEntry(handlers[slot]))
                return {slot, handlers[slot]};
        }
    }
    return {-1, 0};
}

// Registration code materializes callbacks with ADR or an unrelaxed ADRP/ADD pair.
std::set<uintptr_t> registrationCallbacks(ResolveContext const& ctx, std::vector<uintptr_t> const& refs) {
    std::set<uintptr_t> callbacks;
    for (auto pc : refs) {
        auto const [start, end] = ctx.img.funcBounds(pc);
        if (pc >= end) continue;
        auto const base   = pc - std::min<uintptr_t>(pc - start, 24 * 4);
        auto const [p, n] = ctx.img.getInsns(base, (std::min(end, pc + 25 * 4) - base) / 4);
        for (size_t i = 0; i < n; ++i) {
            auto const at = base + 4 * i;
            uintptr_t  fn = 0;
            if ((p[i] & 0x9f000000u) == 0x10000000u) {
                fn = at + signExt(((p[i] >> 3) & 0x1ffffcu) | ((p[i] >> 29) & 3u), 21);
            } else if (auto page = decAdrp(p[i], at)) {
                for (size_t j = i + 1; j < n && j <= i + 8; ++j) {
                    if (auto add = decAddXUimm(p[j]); add && add->rn == page->rd) {
                        fn = page->page + add->imm;
                        break;
                    }
                }
            }
            if (fn && !(fn & 3u) && ctx.concreteEntry(fn)) callbacks.insert(fn);
        }
    }
    return callbacks;
}

void resolveStartGame(ResolveContext& ctx) {
    auto const& img   = ctx.img;
    auto&       out   = ctx.out;
    auto const& slots = ctx.getSlots("StartGamePacket");
    if (slots.size() > 6) {
        auto const [size, p, n] = img.getFuncInsns(slots[6]);
        for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
            auto const add = decAddXUimm(p[i]);
            if (!add || add->rn == 31 || add->imm < 0x20 || add->imm > 0x40) continue;
            out.startGamePayloadOff = add->imm;
            break;
        }
        if (out.startGamePayloadOff < 0) {
            int self = -1;
            for (size_t i = 0; i < n && i < 24 && p[i] != kInsnRet; ++i) {
                if (auto m = decMovXReg(p[i]); m && !m->src && m->dst >= 19 && m->dst <= 28) self = m->dst;
                auto const ld  = decLdrXUimm(p[i]);
                auto const add = decAddXUimm(p[i]);
                if (!ld && !add) continue;
                int const rn  = ld ? ld->rn : add->rn;
                int const off = ld ? ld->off : add->imm;
                if ((rn == 0 || rn == self) && off >= 0x20 && off <= 0x48) {
                    out.startGamePayloadOff = off;
                    break;
                }
            }
        }
        if (out.startGamePayloadOff < 0) {
            // Legacy Packet::write trampolines forward via vtable dispatch (up to 2 hops).
            auto followVirtualTrampoline = [&](uintptr_t fn) -> uintptr_t {
                fn = img.resolveVeneer(fn);
                if (!ctx.concreteEntry(fn)) return 0;
                auto const [sz, code, cnt] = img.getFuncInsns(fn, 8);
                if (!code || sz == 0 || sz > 32 || cnt < 3) return 0;
                int vtReg = -1, targetReg = -1, slotIdx = -1;
                for (size_t i = 0; i < cnt; ++i) {
                    uint32_t const w = code[i];
                    if (w == kInsnRet || arm64decode::isBl(w)) return 0;
                    if (auto const br = decBrBlr(w)) {
                        if (!br->isBlr && targetReg >= 0 && br->rn == targetReg && slotIdx >= 0
                            && size_t(slotIdx) < slots.size()) {
                            return img.resolveVeneer(slots[size_t(slotIdx)]);
                        }
                        return 0;
                    }
                    if (auto const ld = decLdrXUimm(w)) {
                        if (ld->rn == 0 && ld->off == 0 && ld->rt < 31) {
                            vtReg = ld->rt;
                        } else if (vtReg >= 0 && ld->rn == vtReg && ld->off >= 0 && (ld->off % 8) == 0
                                   && ld->rt < 31) {
                            targetReg = ld->rt;
                            slotIdx   = ld->off / 8;
                        } else {
                            if (ld->rt == vtReg) vtReg = -1;
                            if (ld->rt == targetReg) targetReg = -1;
                        }
                    }
                }
                return 0;
            };
            uintptr_t const slot6Fn = img.resolveVeneer(slots[6]);
            uintptr_t       writeFn = slot6Fn;
            for (int hop = 0; hop < 2; ++hop) {
                uintptr_t const next = followVirtualTrampoline(writeFn);
                if (!next || next == writeFn) break;
                writeFn = next;
            }
            if (writeFn && writeFn != slot6Fn && ctx.concreteEntry(writeFn)) {
                auto const [wsz, wp, wn]   = img.getFuncInsns(writeFn);
                uint32_t          selfMask = 1u << 0;
                std::set<int32_t> hits;
                for (size_t i = 0; i < wn && wp[i] != kInsnRet; ++i) {
                    uint32_t const w = wp[i];
                    if (arm64decode::isBl(w) || arm64decode::blrReg(w)) break;
                    if (auto const m = decMovXReg(w)) {
                        if (m->dst < 31 && m->src < 31) {
                            if (selfMask & (1u << m->src)) selfMask |= (1u << m->dst);
                            else selfMask &= ~(1u << m->dst);
                        }
                        continue;
                    }
                    if (auto const add = decAddXUimm(w)) {
                        if (add->rd == 0 && add->rn < 31 && (selfMask & (1u << add->rn)) && add->imm >= 0x20
                            && add->imm <= 0x40) {
                            hits.insert(add->imm);
                        }
                        if (add->rd < 31) selfMask &= ~(1u << add->rd);
                        continue;
                    }
                    if (auto const ld = decLdrXUimm(w); ld && ld->rt < 31) selfMask &= ~(1u << ld->rt);
                    else if (auto const ldw = decLdrWUimm(w); ldw && ldw->rt < 31) selfMask &= ~(1u << ldw->rt);
                    else if (auto const ldb = decLdrbUimm(w); ldb && ldb->rt < 31) selfMask &= ~(1u << ldb->rt);
                }
                if (hits.size() == 1) out.startGamePayloadOff = *hits.begin();
            }
        }
    }
    if (out.startGamePayloadOff < 0 && !slots.empty()) {
        uintptr_t const dtor = img.resolveVeneer(slots[0]);
        if (ctx.concreteEntry(dtor)) {
            auto const [dsz, dp, dn]   = img.getFuncInsns(dtor);
            uint32_t          selfMask = 1u << 0;
            std::set<int32_t> hits;
            for (size_t i = 0; i < dn; ++i) {
                uint32_t const w = dp[i];
                if (auto const m = decMovXReg(w)) {
                    if (m->dst < 31 && m->src < 31) {
                        if (selfMask & (1u << m->src)) selfMask |= (1u << m->dst);
                        else selfMask &= ~(1u << m->dst);
                    }
                    continue;
                }
                if (auto const b = decBBl(w, dtor + i * 4); b && !b->isBl) {
                    if (b->target < dtor || b->target >= dtor + dsz) {
                        for (size_t back = 1; back <= 6 && back <= i; ++back) {
                            uint32_t const pw = dp[i - back];
                            if (pw == kInsnRet || arm64decode::isBl(pw) || arm64decode::blrReg(pw) || decBrBlr(pw))
                                break;
                            if (auto const add = decAddXUimm(pw); add && add->rd == 0 && add->rn < 31
                                && (selfMask & (1u << add->rn)) && add->imm >= 0x20 && add->imm <= 0x40) {
                                hits.insert(add->imm);
                                break;
                            }
                        }
                    }
                    continue;
                }
                if (arm64decode::isBl(w) || arm64decode::blrReg(w)) {
                    selfMask &= ~((1u << 19) - 1u);
                    continue;
                }
                if (auto const ld = decLdrXUimm(w); ld && ld->rt < 31) selfMask &= ~(1u << ld->rt);
                else if (auto const ldw = decLdrWUimm(w); ldw && ldw->rt < 31) selfMask &= ~(1u << ldw->rt);
                else if (auto const ldb = decLdrbUimm(w); ldb && ldb->rt < 31) selfMask &= ~(1u << ldb->rt);
                else if (auto const add = decAddXUimm(w); add && add->rd < 31) selfMask &= ~(1u << add->rd);
            }
            if (hits.size() == 1) out.startGamePayloadOff = *hits.begin();
        }
    }
    // Pair the Level block-definitions getter (`ldr x0,[x0,#mBD]; ret`) with the
    // digest thunk (`ldr x0,[x0,#mBD]; add x1,x1,#pktOff; b bdg_digest`).
    auto const& levelSlots = ctx.getSlots("Level");
    std::map<int32_t, std::vector<uintptr_t>> getters;
    std::vector<std::tuple<int32_t, int32_t, uintptr_t>> digests;
    for (auto rawSlot : levelSlots) {
        auto const slotFn = img.resolveVeneer(rawSlot);
        if (!ctx.concreteEntry(slotFn)) continue;
        auto const [bytes, code, count] = img.getFuncInsns(slotFn, 3);
        if (bytes == 8 && count == 2) {
            if (auto const defOff = arm64decode::timeManagerLoad(code, count)) {
                getters[*defOff].push_back(slotFn);
            }
            continue;
        }
        if (bytes != 12 || count != 3) continue;
        auto const ld  = decLdrXUimm(code[0]);
        auto const add = decAddXUimm(code[1]);
        auto const br  = decBBl(code[2], slotFn + 8);
        if (!ld || ld->rt != 0 || ld->rn != 0 || !add || add->rd != 1 || add->rn != 1 || !br || br->isBl) continue;
        auto const target = img.resolveVeneer(br->target);
        if (!ctx.concreteEntry(target)) continue;
        digests.emplace_back(ld->off, add->imm, target);
    }
    std::set<std::tuple<uintptr_t, int32_t, int32_t, uintptr_t>> matches;
    for (auto const& [defOff, pktOff, target] : digests) {
        auto const it = getters.find(defOff);
        if (it == getters.end()) continue;
        for (auto const getterFn : it->second) matches.emplace(getterFn, defOff, pktOff, target);
    }
    if (matches.size() == 1) {
        std::tie(
            out.levelGetBlockDefinitionsVa,
            out.levelBlockDefinitionsOff,
            out.startGameBlockPropertiesOff,
            out.digestServerBlockPropertiesVa
        ) = *matches.begin();
    }
}

// Track addresses derived from an incoming argument. A load through the address
// produces a different object; only MOV and immediate ADD preserve provenance.
struct ArgumentOffsets {
    std::array<int32_t, 32> off;

    explicit ArgumentOffsets(unsigned arg) {
        off.fill(-1);
        off[arg] = 0;
    }

    void step(uint32_t w) {
        if (arm64decode::isBl(w) || arm64decode::blrReg(w)) {
            std::fill_n(off.begin(), 19, -1);
        } else if ((w & 0x1c000000u) == 0x14000000u) {
            // B, B.cond, CBZ/CBNZ, TBZ/TBNZ, BR and RET have no destination register.
            return;
        } else if (auto mv = decMovXReg(w)) {
            off[mv->dst] = off[mv->src];
        } else if (auto add = decAddXUimm(w)) {
            auto const base = off[add->rn];
            off[add->rd] = base >= 0 && base <= 0xfff - add->imm ? base + add->imm : -1;
        } else if ((w & 0x3a000000u) == 0x28000000u) { // load/store pair
            // Only integer loads write Rt/Rt2. Indexed stores can still update Rn.
            if ((w & 0x04400000u) == 0x00400000u) off[w & 31u] = off[(w >> 10) & 31u] = -1;
            if (w & 0x00800000u) off[(w >> 5) & 31u] = -1;
        } else if ((w & 0x0a000000u) == 0x08000000u) {
            if (!(w & 0x04000000u) && (w & 0x00c00000u)) off[w & 31u] = -1;
            if ((w & 0x3b200400u) == 0x38000400u) off[(w >> 5) & 31u] = -1;
        } else if ((w & 0x0e000000u) != 0x0e000000u) {
            off[w & 31u] = -1;
        }
        off[31] = -1;
    }
};

std::set<int32_t> scheduledPopCounters(RuntimeImage const& img, uintptr_t helper) {
    std::set<int32_t> counters;
    auto const [sz, ins, n] = img.getFuncInsns(helper);
    ArgumentOffsets self(0), count(1);
    auto stepCount = [](ArgumentOffsets& aliases, uint32_t w) {
        if (auto mv = decMovWReg(w); mv && mv->dst != 31) aliases.off[mv->dst] = aliases.off[mv->src];
        else aliases.step(w);
    };
    for (size_t i = 0; i < n; ++i) {
        auto const ld = decLdrWUimm(ins[i]);
        bool const member = ld && ld->rt != 31 && self.off[ld->rn] == 0;
        self.step(ins[i]);
        stepCount(count, ins[i]);
        if (!member) continue;

        ArgumentOffsets value(ld->rt), receiver = self, amount = count;
        for (size_t j = i + 1; j < n && j <= i + 12; ++j) {
            auto const w = ins[j];
            unsigned const rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
            bool const increment = (w & 0xfffffc00u) == 0x11000400u && value.off[rn] == 0;
            bool const addCount = (w & 0xffe0fc00u) == 0x0b000000u
                               && ((value.off[rn] == 0 && amount.off[rm] == 0)
                                   || (value.off[rm] == 0 && amount.off[rn] == 0));
            receiver.step(w);
            stepCount(amount, w);
            stepCount(value, w);
            if (rd == 31 || (!increment && !addCount)) continue;
            ArgumentOffsets sum(rd), base = receiver;
            for (size_t k = j + 1; k < n && k <= j + 12; ++k) {
                auto const st = decStrWUimm(ins[k]);
                if (st && base.off[st->rn] == 0 && st->off == ld->off && sum.off[st->rt] == 0) counters.insert(ld->off);
                base.step(ins[k]);
                stepCount(sum, ins[k]);
            }
        }
    }
    return counters;
}

struct RegistryCall {
    uintptr_t target;
    int32_t   self;   // x0 relative to incoming this
    int32_t   packet; // x1 relative to incoming packet (x2)
};

std::vector<RegistryCall> registryCalls(ResolveContext const& ctx, uintptr_t fn, uintptr_t indirectLookup = 0) {
    std::vector<RegistryCall> calls;
    if (!ctx.concreteEntry(fn)) return calls;
    auto const [size, p, n] = ctx.img.getFuncInsns(fn, 8192);
    if (size / 4 > n) return calls;
    ArgumentOffsets self(0), packet(2);
    for (size_t i = 0; i < n; ++i) {
        if (auto b = decBBl(p[i], fn + 4 * i); b && b->isBl) {
            auto const target = ctx.img.resolveVeneer(b->target);
            auto receiver = self.off[0];
            // Only the fallback factory may obtain its manager through a virtual call.
            if (indirectLookup && target == indirectLookup && receiver < 0) {
                for (size_t k = 1; k <= 4 && k <= i; ++k) {
                    size_t const j = i - k;
                    if (arm64decode::isBl(p[j]) || arm64decode::blrReg(p[j])) break;
                    if (auto add = decAddXUimm(p[j]); add && !add->rd && add->rn != 31) {
                        receiver = add->imm;
                        break;
                    }
                }
            }
            if (ctx.concreteEntry(target)) calls.push_back({target, receiver, packet.off[1]});
        }
        self.step(p[i]);
        packet.step(p[i]);
    }
    return calls;
}

bool writesItemVtable(RuntimeImage const& img, uintptr_t fn, uintptr_t table, size_t* storeAt = nullptr) {
    auto const [size, p, n] = img.getFuncInsns(fn, 96);
    ArgumentOffsets self(0);
    for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
        self.step(p[i]);
        auto const page = decAdrp(p[i], fn + 4 * i);
        if (!page || page->rd == 31 || page->page != (table & ~uintptr_t{0xfff})) continue;
        ArgumentOffsets address(page->rd), receiver = self;
        for (size_t j = i + 1; j < n && j <= i + 24 && p[j] != kInsnRet; ++j) {
            auto const isTable = [&](unsigned reg) {
                return address.off[reg] >= 0 && page->page + address.off[reg] == table;
            };
            bool hit = false;
            if (auto st = decStrXUimm(p[j]); st && !st->off && !receiver.off[st->rn] && isTable(st->rt)) hit = true;
            if (auto st = decStpXSigned(p[j]); st && !st->off && !receiver.off[st->rn] && isTable(st->rt1)) hit = true;
            if ((p[j] & 0xffe00c00u) == 0xf8000400u && !receiver.off[(p[j] >> 5) & 31u] && isTable(p[j] & 31u))
                hit = true; // str Xt,[Xn],#imm
            if (hit) {
                if (storeAt) *storeAt = j;
                return true;
            }
            address.step(p[j]);
            receiver.step(p[j]);
        }
    }
    return false;
}

uintptr_t itemDataWrapper(ResolveContext const& ctx, uintptr_t builder, uintptr_t table) {
    if (!ctx.concreteEntry(builder)) return 0;
    auto const& img = ctx.img;
    auto const [bytes, code, count] = img.getFuncInsns(builder, 64);
    size_t                 inlineStoreAt = count;
    bool const             inlinedCtor   = writesItemVtable(img, builder, table, &inlineStoreAt);
    std::vector<uintptr_t> calls;
    bool                   foundCtor = inlinedCtor;
    for (size_t i = 0; i < count && code[i] != kInsnRet; ++i) {
        if (inlinedCtor && i >= inlineStoreAt) break;
        if (decBrBlr(code[i])) return 0;
        auto const b = decBBl(code[i], builder + 4 * i);
        if (!b || !b->isBl) continue;
        auto const fn = img.resolveVeneer(b->target);
        if (!ctx.concreteEntry(fn)) continue;
        if (writesItemVtable(img, fn, table)) {
            foundCtor = true;
            break; // Cleanup calls after construction cannot identify the wrapper.
        }
        calls.push_back(fn);
    }
    if (!foundCtor) return 0;

    uintptr_t match = 0;
    for (auto wrapper : calls) {
        // The wrapper receives the vector in x0 and forwards it as the core's indirect result in x8.
        auto const [size, p, n] = img.getFuncInsns(wrapper, 128);
        ArgumentOffsets result(0);
        size_t          coreDeadline = 0;
        for (size_t j = 0; j < n && p[j] != kInsnRet; ++j) {
            if (j <= coreDeadline && result.off[8] == 0) {
                auto const core = decBBl(p[j], wrapper + 4 * j);
                if (core && core->isBl && ctx.concreteEntry(img.resolveVeneer(core->target))) {
                    if (match && match != wrapper) return 0;
                    match = wrapper;
                    break;
                }
                if (core || decBrBlr(p[j])) coreDeadline = 0;
            }
            auto const mv = decMovXReg(p[j]);
            auto const add = decAddXUimm(p[j]);
            result.step(p[j]);
            if (result.off[8] != 0) coreDeadline = 0;
            else if ((mv && mv->dst == 8) || (add && add->rd == 8 && add->imm == 0)) coreDeadline = j + 6;
        }
    }
    if (match) return match;

    // Direct x8-sret callee: saves x8 and zero-initializes [x8..x8+0x10].
    for (auto callee : calls) {
        auto const [size, p, n] = img.getFuncInsns(callee, 128);
        ArgumentOffsets result(8);
        unsigned        zeroQ = 32;
        unsigned        zero  = 0;
        bool            saved = false;
        for (size_t j = 0; j < n && p[j] != kInsnRet; ++j) {
            uint32_t const w = p[j];
            if (auto st = decStrQUimm(w); st && !result.off[st->rn] && st->rt == zeroQ && !st->off) zero |= 3u;
            if (auto st = decStpXSigned(w);
                st && !result.off[st->rn] && st->rt1 == 31 && st->rt2 == 31 && (st->off == 0 || st->off == 8))
                zero |= 3u << (st->off / 8);
            if (auto st = decStrXUimm(w); st && !result.off[st->rn] && st->rt == 31 && st->off <= 16)
                zero |= 1u << (st->off / 8);
            if ((w & 0xdfffffe0u) == 0x4f00e400u || (w & 0xffffffe0u) == 0x4f000400u) zeroQ = w & 31u;
            if (auto mv = decMovXReg(w); mv && mv->src == 8 && mv->dst >= 19 && mv->dst < 31) saved = true;
            if (auto st = decStpXSigned(w);
                st && (st->rn == 31 || st->rn == 29) && (st->rt1 == 8 || st->rt2 == 8))
                saved = true;
            if (auto st = decStrXUimm(w); st && (st->rn == 31 || st->rn == 29) && st->rt == 8) saved = true;
            if (arm64decode::isBl(w) || arm64decode::blrReg(w)) zeroQ = 32;
            result.step(w);
            if (zero == 7u && saved) {
                if (match && match != callee) return 0;
                match = callee;
                break;
            }
        }
    }
    return match;
}

void resolveItemRegistry(ResolveContext& ctx, std::vector<uintptr_t> const& refs) {
    auto const& img = ctx.img;
    auto&       out = ctx.out;
    std::tie(out.cnhHandleItemRegistryPacketSlot, out.cnhHandleItemRegistryPacketVa) =
        resolvePacketDispatchSlot(ctx, "ItemRegistryPacket");
    std::set<std::pair<uintptr_t, int32_t>> applies;
    for (auto call : registryCalls(ctx, out.cnhHandleItemRegistryPacketVa)) {
        if (call.packet >= 0x20 && call.packet <= 0x60 && call.packet % 8 == 0 && img.funcSize(call.target) >= 0x40)
            applies.emplace(call.target, call.packet);
    }
    if (applies.size() == 1) std::tie(out.itemRegistryApplyVa, out.itemRegistryPacketItemsOff) = *applies.begin();

    auto const& slots = ctx.getSlots("ItemRegistryPacket");
    if (slots.size() > 6 && ctx.concreteEntry(slots[6])) out.itemRegistryPacketWriteVa = slots[6];
    auto const item = ctx.vtables.find("ItemRegistryPacket");
    if (item == ctx.vtables.end()) return;
    auto const& level = ctx.getSlots("Level");
    std::set<std::tuple<uintptr_t, uintptr_t, uintptr_t, int>> builders;
    for (auto pc : refs) {
        auto const [fn, end] = img.funcBounds(pc);
        if (fn > pc || pc >= end || end - fn < 0x100 || std::find(slots.begin(), slots.end(), fn) != slots.end())
            continue;
        auto const start = pc - std::min<uintptr_t>(pc - fn, 96 * 4);
        auto const [p, n] = img.getInsns(start, (pc - start) / 4);
        for (size_t i = 1; i + 2 < n; ++i) {
            auto const reg = arm64decode::blrReg(p[i]);
            if (!reg || *reg == 31) continue;
            int const slot = virtualSlot(p, i);
            if (slot <= 0x400 / 8 || static_cast<size_t>(slot) >= level.size() || !img.isText(level[slot])) continue;
            std::optional<ArgumentOffsets> first, second;
            for (size_t j = i + 1; j < n && j <= i + 12; ++j) {
                if (p[j] == kInsnRet || decBrBlr(p[j])) break;
                auto const b = decBBl(p[j], start + 4 * j);
                if (!b) {
                    if (first) first->step(p[j]);
                    if (second) second->step(p[j]);
                    if (auto args = decLdpXSigned(p[j]); args && args->rt1 == 1 && args->rt2 == 2) {
                        first.emplace(1);
                        second.emplace(2);
                    } else if (auto ld = decLdrXUimm(p[j])) {
                        if (ld->rt == 1) first.emplace(1);
                        if (ld->rt == 2) second.emplace(2);
                    }
                    continue;
                }
                if (!b->isBl || !first || !second || first->off[1] != 0 || second->off[2] != 0) break;
                auto const builder = img.resolveVeneer(b->target);
                if (auto wrapper = itemDataWrapper(ctx, builder, item->second.vtable))
                    builders.emplace(fn, builder, wrapper, slot);
                break;
            }
        }
    }
    if (builders.size() == 1)
        std::tie(std::ignore, out.itemRegistryPacketBuildVa, out.itemDataFromRegistryVa, out.levelGetItemRegistrySlot)
            = *builders.begin();
}

int heightLoadOffset(uint32_t w) {
    auto const op = w & 0xffc00000u;
    if (op != 0x79400000u && op != 0x79c00000u && op != 0x79800000u) return -1; // LDRH / LDRSH
    return static_cast<int>((w >> 10) & 0xfffu) * 2;
}

void resolveHeightRange(ResolveContext& ctx, std::vector<uintptr_t> const& refs) {
    auto const&   img = ctx.img;
    auto&         out = ctx.out;
    std::set<int> matches;
    auto          match = [&](int a, int b) {
        int const lo = std::min(a, b);
        if (lo >= 0x60 && lo <= 0x140 && std::max(a, b) == lo + 2) matches.insert(lo);
    };
    auto anchor = out.dimGetBlockSourceVa ? out.dimGetBlockSourceVa : out.dimensionGetTimeOfDayVa;
    if (!anchor) {
        auto const& slots = ctx.getSlots("Dimension");
        for (size_t i = 2; i < slots.size(); ++i) {
            if (!ctx.concreteEntry(slots[i]) || img.resolveVeneer(slots[i]) != slots[i]) continue;
            anchor = slots[i];
            break;
        }
    }
    if (img.isText(anchor)) {
        auto const start    = anchor - std::min<uintptr_t>(anchor - img.textRange.start, 0x10000);
        auto const end      = anchor + std::min<uintptr_t>(img.textRange.end - anchor, 0x10010);
        auto const [ins, n] = img.getInsns(start, (end - start) / 4);
        for (size_t i = 0; i + 3 < n; ++i) {
            if (ins[i + 1] != kInsnRet || ins[i + 3] != kInsnRet || ((ins[i] | ins[i + 2]) & 0x3ffu)) continue;
            int const a = heightLoadOffset(ins[i]), b = heightLoadOffset(ins[i + 2]);
            if (a >= 0 && b >= 0) match(a, b);
        }
        if (matches.size() == 1) {
            out.dimensionHeightRangeOff = *matches.begin();
            return;
        }
    }
    if (matches.empty()) {
        // Some layouts expose both bounds only in a short Dimension method.
        for (auto center : {out.dimGetBlockSourceVa, out.dimensionGetTimeOfDayVa}) {
            if (!img.isText(center)) continue;
            auto const start = center - std::min<uintptr_t>(center - img.textRange.start, 0x20000);
            auto const end   = center + std::min<uintptr_t>(img.textRange.end - center, 0x20000);
            auto it = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), start);
            for (; it != img.ehStarts.end() && *it < end; ++it) {
                auto const [bytes, p, n] = img.getFuncInsns(*it, 24);
                if (bytes > 24 * 4 || n < 2) continue;
                ArgumentOffsets self(0);
                std::array<int, 24> offsets;
                size_t count = 0;
                for (size_t i = 0; i < n && self.off[0] == 0; ++i) {
                    int const off = heightLoadOffset(p[i]);
                    if (!(p[i] & 0x3e0u) && (p[i] & 31u) != 31u && off >= 0x60 && off <= 0x142) {
                        for (size_t j = 0; j < count; ++j) match(offsets[j], off);
                        offsets[count++] = off;
                    }
                    self.step(p[i]);
                }
            }
        }
        if (matches.size() == 1) {
            out.dimensionHeightRangeOff = *matches.begin();
            return;
        }
    }
    matches.clear();
    auto handlers = registrationCallbacks(ctx, refs);
    for (auto pc : refs) handlers.insert(img.funcBounds(pc).first);
    for (auto fn : handlers) {
        int prev = -1;
        for (auto target : directCalls(img, fn)) {
            auto const [p, n] = img.getInsns(target, 2);
            int const off     = n == 2 && p[1] == kInsnRet && !(p[0] & 0x3ffu) ? heightLoadOffset(p[0]) : -1;
            match(prev, off);
            prev = off;
        }
    }
    if (matches.empty()) {
        std::set<uintptr_t> sources;
        if (out.levelChunkPopulateHeightMapVa) sources.insert(out.levelChunkPopulateHeightMapVa);
        for (auto const& [target, index] : ctx.fusedTextHits.weatherCtorCalls) {
            auto const pc     = img.textRange.start + index * 4;
            auto const [p, n] = img.getInsns(pc, 3);
            if (out.dimensionWeatherOff >= 0 && arm64decode::dimensionWeatherStore(p, n) == out.dimensionWeatherOff)
                sources.insert(img.funcBounds(pc).first);
        }
        for (auto fn : sources) {
            auto const [size, p, n] = img.getFuncInsns(fn);
            for (size_t i = 0; i < n; ++i) {
                int const off = heightLoadOffset(p[i]);
                if (off < 0x60 || (p[i] & 0x3e0u) == 0x3e0u) continue;
                for (size_t j = i + 1; j < n && j <= i + 24; ++j) {
                    if (((p[i] ^ p[j]) & 0x3e0u) == 0) match(off, heightLoadOffset(p[j]));
                }
            }
        }
    }
    if (matches.size() == 1) {
        out.dimensionHeightRangeOff = *matches.begin();
        return;
    }

    // Fallback: locate OverworldDimension ctor via vtable xref -> Dimension::Dimension,
    // and extract the 32-bit height range store from DimensionArguments into Dimension.
    uintptr_t dimVt = out.vtableDimension;
    if (!dimVt) {
        auto const dts = img.resolvePrimaryVtable("9Dimension");
        if (dts.size() == 1) dimVt = dts.front().vtable;
    }
    auto const owts = img.resolvePrimaryVtable("18OverworldDimension");
    if (!dimVt || owts.size() != 1) return;
    auto const owVt = owts.front().vtable;
    auto xrefs = img.findAdrpAddXrefsBatch({owVt}, 32);

    auto storesVtable = [&](uintptr_t fn, uintptr_t vt) {
        auto const [sz, p, n] = img.getFuncInsns(fn, 128);
        for (size_t i = 0; i < n; ++i) {
            if (auto const ap = decAdrp(p[i], fn + i * 4)) {
                for (size_t j = i + 1; j <= i + 4 && j < n; ++j) {
                    if (auto const ad = decAddXUimm(p[j]);
                        ad && ad->rn == ap->rd && ap->page + static_cast<uintptr_t>(ad->imm) == vt) {
                        return true;
                    }
                }
            }
        }
        return false;
    };

    std::set<uintptr_t> dimCtors;
    for (auto pc : xrefs[owVt]) {
        auto const fn = img.funcBounds(pc).first;
        if (!ctx.concreteEntry(fn)) continue;
        auto const [sz, p, n] = img.getFuncInsns(fn);
        size_t const end = std::min(n, static_cast<size_t>((pc - fn) / 4));
        for (size_t i = 0; i < end; ++i) {
            if (auto const b = decBBl(p[i], fn + i * 4); b && b->isBl) {
                auto const target = img.resolveVeneer(b->target);
                if (ctx.concreteEntry(target) && storesVtable(target, dimVt)) dimCtors.insert(target);
            }
        }
    }
    if (dimCtors.size() != 1) return;

    auto const ctor = *dimCtors.begin();
    auto const [sz, p, n] = img.getFuncInsns(ctor, 256);
    ArgumentOffsets self(0), arg1(1);
    std::array<bool, 32> fromArg1{};
    for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
        uint32_t const w = p[i];
        bool updatedFromArg1 = false;
        if (auto const lw = decLdrWUimm(w); lw && lw->rt != 31 && arg1.off[lw->rn] >= 0) {
            fromArg1[lw->rt] = true;
            updatedFromArg1 = true;
        } else if ((w & 0xffc00000u) == 0xb9000000u) { // str w?, [xBase, #imm]
            uint8_t const rt = w & 31u, rn = (w >> 5) & 31u;
            int32_t const imm = static_cast<int32_t>(((w >> 10) & 0xfffu) * 4);
            if (rt != 31 && fromArg1[rt] && self.off[rn] >= 0) {
                int32_t const eff = self.off[rn] + imm;
                if (eff >= 0x60 && eff <= 0x140 && eff % 4 == 0) matches.insert(eff);
            }
        } else if ((w & 0xffe00c00u) == 0xb8000000u) { // stur w?, [xBase, #simm9]
            uint8_t const rt = w & 31u, rn = (w >> 5) & 31u;
            int32_t const simm = static_cast<int32_t>(signExt((w >> 12) & 0x1ffu, 9));
            if (rt != 31 && fromArg1[rt] && self.off[rn] >= 0) {
                int32_t const eff = self.off[rn] + simm;
                if (eff >= 0x60 && eff <= 0x140 && eff % 4 == 0) matches.insert(eff);
            }
        }
        // Track pre-indexed 64-bit str (e.g. str xzr, [x22, #0xd0]!) on self aliases.
        if ((w & 0xffc00c00u) == 0xf8000c00u) {
            uint8_t const rn = (w >> 5) & 31u;
            int32_t const base = self.off[rn];
            int32_t const simm = static_cast<int32_t>(signExt((w >> 12) & 0x1ffu, 9));
            self.step(w);
            arg1.step(w);
            if (base >= 0 && base + simm >= 0) self.off[rn] = base + simm;
            fromArg1[31] = false;
            continue;
        }
        if (updatedFromArg1) {
            // Keep fromArg1[lw->rt] = true for subsequent instructions.
        } else if (arm64decode::isBl(w) || decBrBlr(w)) {
            fromArg1.fill(false);
        } else if (auto mv = decMovWReg(w); mv && mv->dst != 31) {
            fromArg1[mv->dst] = fromArg1[mv->src];
        } else if ((w & 0x0e000000u) != 0x0e000000u && (w & 0x1c000000u) != 0x14000000u) {
            uint8_t const rd = w & 31u;
            if ((w & 0x3a000000u) == 0x28000000u) {
                if ((w & 0x04400000u) == 0x00400000u) fromArg1[rd] = fromArg1[(w >> 10) & 31u] = false;
            } else if ((w & 0x0a000000u) == 0x08000000u) {
                if (!(w & 0x04000000u) && (w & 0x00c00000u)) fromArg1[rd] = false;
            } else {
                fromArg1[rd] = false;
            }
        }
        fromArg1[31] = false;
        self.step(w);
        arg1.step(w);
    }
    if (matches.size() == 1) out.dimensionHeightRangeOff = *matches.begin();
}

void resolveDimensionRegistrationFromStrings(
    ResolveContext& ctx, std::vector<uintptr_t> const& invalidRefs, std::vector<uintptr_t> const& oceanRefs
) {
    auto& out = ctx.out;
    auto const& img = ctx.img;
    auto const lookup = out.dimensionDefGroupLookupVa;
    if (!ctx.concreteEntry(lookup)) return;

    // The factory reads the same embedded group that the registration helper updates.
    std::set<uintptr_t> roots, factoryCandidates;
    for (auto pc : invalidRefs) roots.insert(img.funcBounds(pc).first);
    for (auto pc : oceanRefs) factoryCandidates.insert(img.funcBounds(pc).first);
    // The pack loader need not pass its own x0 as the DimensionManager receiver.
    std::set<uintptr_t> registrations;
    for (auto root : roots) {
        for (auto call : registryCalls(ctx, root)) {
            if (call.target == root) continue;
            registrations.insert(call.target);
            factoryCandidates.insert(call.target);
        }
    }
    std::map<uintptr_t, std::vector<RegistryCall>> callCache;
    auto callsFor = [&](uintptr_t fn) -> std::vector<RegistryCall> const& {
        auto [it, inserted] = callCache.try_emplace(fn);
        if (inserted) it->second = registryCalls(ctx, fn);
        return it->second;
    };
    std::set<std::pair<uintptr_t, int32_t>> factories;
    for (auto fn : factoryCandidates) {
        for (auto call : callsFor(fn)) {
            if (call.target == lookup && call.self > 0 && call.self % 8 == 0) factories.emplace(fn, call.self);
        }
    }
    std::set<std::tuple<uintptr_t, uintptr_t, uintptr_t, int32_t>> matches;
    auto inspect = [&](uintptr_t registration, std::vector<RegistryCall> const& calls) {
        for (size_t i = 0; i < calls.size(); ++i) {
            auto const [insert, off, packet] = calls[i];
            if (off <= 0 || off % 8 || insert == lookup || std::max(insert, lookup) - std::min(insert, lookup) > 0x200)
                continue;
            for (size_t j = i + 1; j < calls.size(); ++j) {
                auto const factory = calls[j].target;
                if (calls[j].self == 0 && factories.count({factory, off}))
                    matches.emplace(insert, registration, factory, off);
            }
        }
    };
    auto inspectEntry = [&](uintptr_t entry) {
        auto const& calls = callsFor(entry);
        inspect(entry, calls);
        // Some builds retain a separate helper below the public entry point.
        for (auto nested : calls) {
            if (nested.self == 0 && !roots.count(nested.target) && nested.target != entry)
                inspect(entry, callsFor(nested.target));
        }
    };
    if (!factories.empty()) {
        for (auto entry : registrations) inspectEntry(entry);
    }
    if (matches.empty() && out.dimensionManagerDefGroupOff < 0 && lookup) {
        auto callers = img.findBranchCallersBatch({lookup});
        factoryCandidates.clear();
        for (auto const& hit : callers[lookup]) {
            if (!hit.isBl) continue;
            auto const fn = img.funcBounds(hit.pc).first;
            if (fn != out.cnhHandleDimensionDataPacketVa && ctx.concreteEntry(fn)) factoryCandidates.insert(fn);
        }
        factories.clear();
        std::vector<uintptr_t> targets;
        for (auto fn : factoryCandidates) {
            for (auto call : registryCalls(ctx, fn, lookup)) {
                if (call.target != lookup || call.self <= 0 || call.self % 8) continue;
                if (factories.emplace(fn, call.self).second) targets.push_back(fn);
            }
        }
        if (targets.empty()) return;
        for (auto entry : registrations) inspectEntry(entry);
        // Without a pack diagnostic, require the same insert/lookup pair in a direct caller.
        if (matches.empty()) {
            for (auto const& [factory, hits] : img.findBranchCallersBatch(targets)) {
                for (auto const& hit : hits) {
                    if (!hit.isBl) continue;
                    auto const fn = img.funcBounds(hit.pc).first;
                    if (fn != factory && fn != out.cnhHandleDimensionDataPacketVa) inspect(fn, callsFor(fn));
                }
            }
        }
    }
    if (matches.size() == 1) {
        std::tie(out.dimensionDefGroupInsertVa, out.dimensionManagerRegisterVa, out.dimensionManagerRegisterFactoryVa,
                 out.dimensionManagerDefGroupOff) = *matches.begin();
    }
}

void resolveDimensionData(ResolveContext& ctx, std::vector<uintptr_t> const& refs) {
    auto const& img   = ctx.img;
    auto&       out   = ctx.out;
    auto const& slots = ctx.getSlots("DimensionDataPacket");
    if (slots.size() > 6 && ctx.concreteEntry(slots[6])) out.dimensionDataPacketWriteVa = slots[6];
    std::tie(out.cnhHandleDimensionDataPacketSlot, out.cnhHandleDimensionDataPacketVa) =
        resolvePacketDispatchSlot(ctx, "DimensionDataPacket");
    auto fn = out.cnhHandleDimensionDataPacketVa;
    int fallbackSlot = -1;
    if (!fn) {
        auto const& handlers = ctx.getSlots("ClientNetworkHandler");
        std::set<int> candidates;
        for (auto pc : refs) {
            auto const owner = img.funcBounds(pc).first;
            for (size_t i = 0; i < handlers.size(); ++i)
                if (handlers[i] == owner && ctx.concreteEntry(owner)) candidates.insert(static_cast<int>(i));
        }
        if (candidates.size() == 1) {
            fallbackSlot = *candidates.begin();
            fn = handlers[fallbackSlot];
        }
    }
    if (!fn) return;
    std::set<uintptr_t> lookups, singleLookups;
    for (auto pc : refs) {
        if (img.funcBounds(pc).first != fn) continue;
        auto const [size, p, n] = img.getFuncInsns(pc, 37);
        std::vector<uintptr_t> blTargets;
        for (size_t i = 1; i < n && blTargets.size() < 2; ++i) {
            auto const at = pc + 4 * i;
            if (p[i] == kInsnRet || decBrBlr(p[i])) break;
            if (decAdrp(p[i], at) && std::find(refs.begin(), refs.end(), at) != refs.end()) break;
            if (auto b = decBBl(p[i], at); b && b->isBl) blTargets.push_back(img.resolveVeneer(b->target));
        }
        if (blTargets.empty()) continue;
        auto const target = blTargets.back();
        if (img.isText(target) && !img.isPltStub(target))
            (blTargets.size() == 2 ? lookups : singleLookups).insert(target);
    }
    if (lookups.empty()) lookups.swap(singleLookups);
    if (lookups.size() != 1) return;
    auto const lookup             = *lookups.begin();
    std::set<int32_t> groups, copies;
    for (auto call : registryCalls(ctx, fn)) {
        if (call.self <= 0 || call.self % 8) continue;
        if (call.target == lookup) groups.insert(call.self);
        else if (call.packet >= 0x20 && call.packet <= 0x60 && call.packet % 8 == 0) copies.insert(call.self);
    }
    if (fallbackSlot >= 0) {
        // A string reference alone does not identify the packet handler. Require
        // the packet copy and the overworld lookup to use the same CNH member.
        if (groups.size() != 1 || !copies.count(*groups.begin())) return;
        out.cnhHandleDimensionDataPacketSlot = fallbackSlot;
        out.cnhHandleDimensionDataPacketVa = fn;
    }
    out.dimensionDefGroupLookupVa = lookup;
    if (groups.empty()) groups.swap(copies);
    if (groups.size() == 1) out.cnhDimensionDefGroupOff = *groups.begin();
}

// Follow the vptr and the slot load through any intervening argument setup.
int dispatchOffset(uint32_t const* p, size_t n, size_t at, bool requireBlr = false) {
    ArgumentOffsets table(p[at] & 31u);
    for (size_t i = at + 1; i < n && i <= at + 8; ++i) {
        if (auto ld = decLdrXUimm(p[i]); ld && !table.off[ld->rn]) {
            ArgumentOffsets method(ld->rt);
            for (size_t j = i + 1; j < n && j <= at + 8; ++j) {
                if (auto br = decBrBlr(p[j])) {
                    if (requireBlr && !arm64decode::blrReg(p[j])) return -1;
                    return !method.off[br->rn] ? ld->off : -1;
                }
                if (arm64decode::isBl(p[j]) || p[j] == kInsnRet) break;
                method.step(p[j]);
            }
        }
        if (decBrBlr(p[i]) || arm64decode::isBl(p[i]) || p[i] == kInsnRet) break;
        table.step(p[i]);
    }
    return -1;
}

void resolveWeatherFog(ResolveContext& ctx, uintptr_t ctor) {
    auto const fog = ctx.out.weatherLightningTargetOff + 4;
    auto const& img = ctx.img;
    auto const tables = img.resolvePrimaryVtable("7Weather");
    // Accessors can precede the constructor or be grouped with the event handler.
    auto const hasPair = [&](uintptr_t anchor) {
        if (!img.isText(anchor)) return false;
        auto const begin = anchor - std::min<uintptr_t>(anchor - img.textRange.start, 0x4000);
        auto const [p, n] = img.getInsns(begin, 0x8000 / 4);
        for (size_t i = 0; i + 3 < n; ++i) {
            if (p[i + 1] != kInsnRet || p[i + 3] != kInsnRet) continue;
            auto const ld = decLdrSUimm(p[i]);
            auto const st = decStrSUimm(p[i + 2]);
            if (ld && st && !ld->rn && !ld->rt && !st->rn && !st->rt && ld->off == fog && st->off == fog)
                return true;
        }
        return false;
    };
    if (hasPair(ctor) || std::any_of(ctx.fusedTextHits.weatherApplyHits.begin(), ctx.fusedTextHits.weatherApplyHits.end(),
                                   [&](auto const& hit) { return hasPair(hit.site); })) {
        ctx.out.weatherFogLevelOff = fog;
        return;
    }
    auto const floatLeaf = [](uint32_t w) {
        auto op = decLdrSUimm(w);
        if (!op) op = decStrSUimm(w);
        return op && !op->rn && !op->rt ? op->off : -1;
    };
    if (tables.size() == 1) {
        for (auto fn : tables.front().slots) {
            auto const [p, n] = img.getInsns(fn, 2);
            if ((n == 2 && p[1] == kInsnRet && floatLeaf(p[0]) == fog) || hasPair(fn)) {
                ctx.out.weatherFogLevelOff = fog;
                return;
            }
        }
    }
    // Nonvirtual accessors can be emitted together just after the constructor.
    auto const [nearby, count] = img.getInsns(ctor, 512);
    std::set<int> fields;
    for (size_t i = 1; i < count; ++i)
        if (nearby[i] == kInsnRet) fields.insert(floatLeaf(nearby[i - 1]));
    if (fields.count(fog) && (fields.count(fog - 4) || fields.count(ctx.out.weatherRainTargetOff))) {
        ctx.out.weatherFogLevelOff = fog;
        return;
    }
    // The independently identified Weather constructor can coalesce adjacent zero fields.
    auto const [size, p, n] = img.getFuncInsns(ctor, 180);
    ArgumentOffsets self(0);
    std::set<int> zero;
    std::array<bool, 32> zeroVector{};
    for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
        auto const w = p[i];
        auto const mark = [&](int rn, int off, int bytes) {
            if (self.off[rn] < 0) return;
            for (int j = 0; j < bytes; j += 4) zero.insert(self.off[rn] + off + j);
        };
        if ((w & 0x0e000000u) == 0x0e000000u || (w & 0x0e400000u) == 0x0c400000u)
            zeroVector[w & 31u] = (w & 0xdfffffe0u) == 0x4f00e400u; // movi vN.16b,#0 / vN.2d,#0
        if ((w & 0xffc00000u) == 0xad000000u) { // stp Qt,Qt2,[Xn,#imm]
            int const off = static_cast<int>(signExt((w >> 15) & 127u, 7)) * 16;
            if (zeroVector[w & 31u]) mark((w >> 5) & 31u, off, 16);
            if (zeroVector[(w >> 10) & 31u]) mark((w >> 5) & 31u, off + 16, 16);
        }
        if (auto st = decStrQUimm(w); st && zeroVector[st->rt]) mark(st->rn, st->off, 16);
        if (auto st = decSturQ(w); st && zeroVector[st->rt]) mark(st->rn, st->off, 16);
        if (auto st = decStrWUimm(w); st && st->rt == 31) mark(st->rn, st->off, 4);
        if (auto st = decStrXUimm(w); st && st->rt == 31) mark(st->rn, st->off, 8);
        if (auto st = decSturX(w); st && st->rt == 31) mark(st->rn, st->off, 8);
        for (int width : {4, 8}) {
            auto const st = width == 4 ? decStpWSigned(w) : decStpXSigned(w);
            if (st && st->rt1 == 31) mark(st->rn, st->off, width);
            if (st && st->rt2 == 31) mark(st->rn, st->off + width, width);
        }
        if (arm64decode::isBl(w) || decBrBlr(w)) zeroVector.fill(false);
        self.step(w);
    }
    if (zero.count(fog - 4) && zero.count(fog) && (zero.count(fog + 4) || zero.count(ctx.out.weatherRainTargetOff)))
        ctx.out.weatherFogLevelOff = fog;
}

int dimensionFactoryOffset(ResolveContext const& ctx, uintptr_t fn, bool fromRtti = false) {
    auto const [size, p, n] = ctx.img.getFuncInsns(fn, 4096);
    ArgumentOffsets self(0);
    std::set<int> offsets, registerCalls;
    for (size_t i = 0; i < n; ++i) {
        auto const field = decLdrXUimm(p[i]);
        if (field && !self.off[field->rn]
            && (fromRtti ? field->rt == 0 && field->off >= 8 && field->off <= 0x80 && field->off % 8 == 0
                         : field->rt != 31 && field->off >= 0x10 && field->off <= 0x60)) {
            ArgumentOffsets factory(field->rt);
            for (size_t j = i + 1; j < n && j <= i + 12 && p[j] != kInsnRet; ++j) {
                auto const vt = decLdrXUimm(p[j]);
                if (vt && !factory.off[vt->rn] && !vt->off) {
                    int const slot = dispatchOffset(p, fromRtti ? std::min(n, i + 13) : n, j, fromRtti);
                    if (slot >= 0) offsets.insert(field->off);
                    if (slot == 0x20) registerCalls.insert(field->off);
                }
                factory.step(p[j]);
            }
        }
        self.step(p[i]);
    }
    if (registerCalls.size() == 1) return *registerCalls.begin();
    return offsets.size() == 1 ? *offsets.begin() : -1;
}

void resolveDimensionRegistration(
    ResolveContext& ctx, std::vector<uintptr_t> const& invalidRefs, std::vector<uintptr_t> const& oceanRefs
) {
    resolveDimensionRegistrationFromStrings(ctx, invalidRefs, oceanRefs);
    auto& out = ctx.out;
    if (out.dimensionManagerRegisterFactoryVa && out.dimensionManagerRegisterVa) return;

    // The lambda's type name survives builds that omit the pack diagnostic.
    auto const& img = ctx.img;
    std::vector<uintptr_t> tables;
    auto const subHits = img.findRodataCstrSubstr("_registerCustomDimensionWithFactory");
    for (auto const& [va, name] : subHits) {
        RodataExactCache const cache{{name, {va}}};
        for (auto const& vt : img.resolvePrimaryVtable(name, &cache, false)) tables.push_back(vt.vtable);
    }
    if (tables.empty()) {
        // Some builds pack non-zero bytes (e.g. 0xffff) immediately before the ZTS name,
        // causing findRodataCstrSubstr's C-string boundary check to skip it.
        constexpr std::string_view kPrefix = "NSt6__ndk110__function6__funcIZN16DimensionManager";
        for (auto const& r : img.roRanges) {
            auto const* base = reinterpret_cast<char const*>(r.start);
            size_t const len = static_cast<size_t>(r.end - r.start);
            std::string_view const sv(base, len);
            size_t pos = 0;
            while ((pos = sv.find(kPrefix, pos)) != std::string_view::npos) {
                size_t end = pos + kPrefix.size();
                while (end < len && end - pos < 512 && base[end] != '\0') ++end;
                if (end < len && base[end] == '\0') {
                    std::string const name(base + pos, end - pos);
                    if (name.find("_registerCustomDimensionWithFactory") != std::string::npos) {
                        RodataExactCache const cache{{name, {r.start + pos}}};
                        for (auto const& vt : img.resolvePrimaryVtable(name, &cache, false))
                            tables.push_back(vt.vtable);
                    }
                }
                pos += kPrefix.size();
            }
        }
    }
    if (tables.empty()) return;
    std::map<uintptr_t, int> factories;
    for (auto const& [table, pcs] : img.findAdrpAddXrefsBatch(tables, 32)) {
        for (auto pc : pcs) {
            auto const fn = img.funcBounds(pc).first;
            if (!ctx.concreteEntry(fn)) continue;
            if (int const off = dimensionFactoryOffset(ctx, fn, true); off >= 0) factories.emplace(fn, off);
        }
    }
    if (factories.size() != 1) return;
    auto const [factory, factoryOff] = *factories.begin();

    // When visible, the factory's lookup must read the group updated by the caller.
    auto const lookup = out.dimensionDefGroupLookupVa;
    std::set<int32_t> groups;
    if (ctx.concreteEntry(lookup)) {
        for (auto call : registryCalls(ctx, factory))
            if (call.target == lookup && call.self > 0) groups.insert(call.self);
    }
    auto collectInserts = [&](uintptr_t codeFn, size_t maxInsns, unsigned initSelfReg,
                              std::vector<uintptr_t>* selfHelpers) -> std::pair<bool, std::set<std::tuple<int32_t, uintptr_t, bool>>> {
        auto const [size, p, n] = img.getFuncInsns(codeFn, 8192);
        size_t const limit = std::min(n, maxInsns);
        ArgumentOffsets self(initSelfReg);
        std::set<std::tuple<int32_t, uintptr_t, bool>> inserts;
        bool blockSetsX2 = false;
        for (size_t i = 0; i < limit; ++i) {
            if (selfHelpers) {
                if (auto b = decBBl(p[i], codeFn + i * 4); b && b->isBl && self.off[0] == 0) {
                    auto const target = img.resolveVeneer(b->target);
                    if (target != factory && target != codeFn && ctx.concreteEntry(target))
                        selfHelpers->push_back(target);
                }
            }
            auto const add = decAddXUimm(p[i]);
            bool const member = add && add->rd == 0 && self.off[add->rn] == 0;
            self.step(p[i]);
            int32_t const off = self.off[0];
            if (member && off >= 0x10 && off <= 0x80 && off % 8 == 0 && off != factoryOff
                && (groups.empty() || groups.count(off))) {
                auto args = self;
                bool setsX2 = blockSetsX2;
                for (size_t j = i + 1; j < limit && j <= i + 8 && args.off[0] == off; ++j) {
                    if (auto b = decBBl(p[j], codeFn + j * 4)) {
                        if (!b->isBl) break;
                        auto const target = img.resolveVeneer(b->target);
                        if (target != factory && target != lookup && img.isText(target) && !img.isPltStub(target))
                            inserts.emplace(off, target, setsX2);
                        break;
                    }
                    if (p[j] == kInsnRet || decBrBlr(p[j])) break;
                    if ((p[j] & 31u) == 2 && (p[j] & 0x1c000000u) != 0x14000000u) setsX2 = true;
                    args.step(p[j]);
                }
            }
            if ((p[i] & 0x1c000000u) == 0x14000000u || decBrBlr(p[i]) || p[i] == kInsnRet) {
                blockSetsX2 = false;
            } else if ((p[i] & 31u) == 2) {
                blockSetsX2 = true;
            }
        }
        return {self.off[0] == 0, std::move(inserts)};
    };

    std::set<std::tuple<uintptr_t, int32_t, uintptr_t>> matches;
    auto callers = img.findBranchCallersBatch({factory});
    for (auto const& hit : callers[factory]) {
        if (!hit.isBl) continue;
        auto const fn = img.funcBounds(hit.pc).first;
        if (!ctx.concreteEntry(fn) || fn == factory) continue;
        auto const [size, p, n] = img.getFuncInsns(fn, 8192);
        auto const end = (hit.pc - fn) / 4;
        if (end >= n) continue;
        unsigned selfReg = 0;
        {
            ArgumentOffsets s0(0), s1(1);
            for (size_t i = 0; i < end; ++i) {
                s0.step(p[i]);
                s1.step(p[i]);
            }
            if (s0.off[0] == 0) selfReg = 0;
            else if (s1.off[0] == 0) selfReg = 1;
            else continue;
        }
        std::vector<uintptr_t> selfHelpers;
        auto [atSelf, inserts] = collectInserts(fn, end, selfReg, &selfHelpers);
        if (!atSelf) continue;
        if (inserts.empty()) {
            for (auto helper : selfHelpers) {
                auto const [hSz, hP, hN] = img.getFuncInsns(helper, 8192);
                auto [hOk, hInserts] = collectInserts(helper, hN, 0, nullptr);
                inserts.insert(hInserts.begin(), hInserts.end());
            }
        }
        bool hasX2Insert = false;
        for (auto const& [off, insert, isX2] : inserts) hasX2Insert |= isX2;
        for (auto const& [off, insert, isX2] : inserts) {
            if (!hasX2Insert || isX2) matches.emplace(fn, off, insert);
        }
    }
    if (matches.size() != 1) return;
    std::tie(out.dimensionManagerRegisterVa, out.dimensionManagerDefGroupOff, out.dimensionDefGroupInsertVa) =
        *matches.begin();
    out.dimensionManagerRegisterFactoryVa = factory;
    out.dimensionManagerFactoryOff = factoryOff;
}

void resolveDimensionDefGroupInsertFallback(ResolveContext& ctx) {
    auto& out = ctx.out;
    auto const& img = ctx.img;
    auto const lookup = out.dimensionDefGroupLookupVa;
    if (out.dimensionDefGroupInsertVa || !ctx.concreteEntry(lookup)) return;

    auto const allocatesNode = [&](uintptr_t fn) {
        if (!ctx.concreteEntry(fn) || fn == lookup) return false;
        auto const [size, body, bodyLen] = img.getFuncInsns(fn, 256);
        (void)size;
        for (size_t k = 0; k < bodyLen; ++k) {
            uint32_t const w = body[k];
            if (auto const mv = decMovzW(w); mv && (mv->rd == 0 || mv->rd == 1) && mv->imm16 == 0x48) return true;
            if ((w & 0xFFE00000u) == 0xD2800000u) {
                uint8_t const rd = static_cast<uint8_t>(w & 0x1Fu);
                uint16_t const imm = static_cast<uint16_t>((w >> 5) & 0xFFFFu);
                if ((rd == 0 || rd == 1) && imm == 0x48) return true;
            }
        }
        return false;
    };

    auto const begin = lookup - std::min<uintptr_t>(lookup - img.textRange.start, 0x4000);
    auto const span = static_cast<size_t>(std::min<uintptr_t>(img.textRange.end - begin, 0x8000) / 4);
    auto const [p, n] = img.getInsns(begin, span);
    std::set<uintptr_t> candidates;
    for (size_t i = 0; i < n; ++i) {
        auto const b = decBBl(p[i], begin + i * 4);
        if (!b || !b->isBl) continue;
        auto const target = img.resolveVeneer(b->target);
        if (target == lookup || !ctx.concreteEntry(target)) continue;
        bool writes38 = false;
        bool writes40 = false;
        for (size_t j = i + 1; j < n && j <= i + 8; ++j) {
            uint32_t const w = p[j];
            if (w == kInsnRet || decBrBlr(w) || arm64decode::isBl(w)) break;
            if (auto const sd = decStrDUimm(w); sd && sd->rn == 0 && sd->off == 0x38) writes38 = true;
            if (auto const sx = decStrXUimm(w); sx && sx->rn == 0 && sx->off == 0x38) writes38 = true;
            if (auto const sw = decStrWUimm(w); sw && sw->rn == 0 && sw->off == 0x40) writes40 = true;
        }
        if (writes38 && writes40 && allocatesNode(target)) candidates.insert(target);
    }
    if (candidates.size() == 1) out.dimensionDefGroupInsertVa = *candidates.begin();
}

void resolveDimensionFactory(ResolveContext& ctx, ResolveContext::Addresses const& oceanRefs) {
    auto& out = ctx.out;
    if (out.dimensionManagerRegisterFactoryVa) {
        if (out.dimensionManagerFactoryOff >= 0) return;
        int const off = dimensionFactoryOffset(ctx, out.dimensionManagerRegisterFactoryVa);
        if (off >= 0) out.dimensionManagerFactoryOff = off;
        return;
    }
    // The pack diagnostic and insert/lookup proximity can vary independently of the factory.
    std::map<uintptr_t, int> candidates;
    for (auto pc : oceanRefs) {
        auto const fn = ctx.img.funcBounds(pc).first;
        if (!ctx.concreteEntry(fn)) continue;
        auto const off = dimensionFactoryOffset(ctx, fn);
        if (off < 0) continue;
        if (ctx.concreteEntry(out.dimensionDefGroupLookupVa)) {
            auto const calls = directCalls(ctx.img, fn, true);
            if (std::find(calls.begin(), calls.end(), out.dimensionDefGroupLookupVa) == calls.end()) continue;
        }
        candidates.emplace(fn, off);
    }
    if (candidates.size() == 1) {
        out.dimensionManagerRegisterFactoryVa = candidates.begin()->first;
        out.dimensionManagerFactoryOff = candidates.begin()->second;
    }
}

void resolveDimensionManagerFallback(ResolveContext& ctx) {
    auto& out = ctx.out;
    if (out.dimensionManagerDefGroupOff >= 0 && out.dimensionManagerFactoryOff >= 0) return;
    auto const& img = ctx.img;

    auto const tailTarget = [&](uintptr_t thunk) -> uintptr_t {
        if (!img.isText(thunk)) return 0;
        auto const [ins, cnt] = img.getInsns(thunk, 4u);
        for (size_t i = 0; i < cnt; ++i) {
            if (auto const b = decBBl(ins[i], thunk + i * 4u); b && !b->isBl) {
                auto const target = img.resolveVeneer(b->target);
                return ctx.concreteEntry(target) ? target : 0;
            }
        }
        return 0;
    };

    std::set<uintptr_t> dmTargets;
    for (auto thunk : {out.serverLevelGetOrCreateDimensionVa, out.clientLevelGetDimensionVa}) {
        if (auto const target = tailTarget(thunk)) {
            dmTargets.insert(target);
            for (auto const& c : registryCalls(ctx, target)) {
                if (c.self == 0) dmTargets.insert(c.target);
            }
        }
    }

    std::set<uintptr_t> dmStructFns;
    std::set<uintptr_t> dmDtors;
    auto const dmTables = img.resolvePrimaryVtable("16DimensionManager");
    if (dmTables.size() == 1u) {
        auto const& table = dmTables.front();
        uintptr_t const dmVt = table.vtable;
        for (size_t i = 0; i < table.slots.size(); ++i) {
            auto const fn = table.slots[i];
            if (!ctx.concreteEntry(fn)) continue;
            dmStructFns.insert(fn);
            if (i < 2u) dmDtors.insert(fn);
        }
        for (auto const& [vt, pcs] : img.findAdrpAddXrefsBatch({dmVt}, 32)) {
            for (auto pc : pcs) {
                auto const fn = img.funcBounds(pc).first;
                if (ctx.concreteEntry(fn)) dmStructFns.insert(fn);
            }
        }
    }

    if (out.dimensionManagerFactoryOff < 0) {
        auto const collectFactoryOffs = [&](std::set<uintptr_t> const& fns) -> std::set<int> {
            std::set<int> offs;
            std::set<int> slot18Offs;
            for (auto fn : fns) {
                if (dmDtors.count(fn)) continue;
                auto const [size, p, n] = img.getFuncInsns(fn, 4096);
                (void)size;
                ArgumentOffsets self(0);
                for (size_t i = 0; i < n; ++i) {
                    std::array<std::pair<uint8_t, int32_t>, 2> loads{};
                    size_t loadCount = 0;
                    if (auto const ld = decLdrXUimm(p[i]); ld && ld->rt != 31 && self.off[ld->rn] >= 0) {
                        loads[loadCount++] = {ld->rt, self.off[ld->rn] + ld->off};
                    } else if (auto const ldp = decLdpXSigned(p[i]); ldp && self.off[ldp->rn] >= 0) {
                        if (ldp->rt1 != 31) loads[loadCount++] = {ldp->rt1, self.off[ldp->rn] + ldp->off};
                        if (ldp->rt2 != 31) loads[loadCount++] = {ldp->rt2, self.off[ldp->rn] + ldp->off + 8};
                    }
                    for (size_t l = 0; l < loadCount; ++l) {
                        auto const [reg, eff] = loads[l];
                        if (eff <= 0 || eff >= 0x100 || (eff % 8) != 0 || eff == out.dimensionManagerDefGroupOff)
                            continue;
                        ArgumentOffsets factory(reg);
                        for (size_t j = i + 1; j < n && j <= i + 16 && p[j] != kInsnRet; ++j) {
                            if (auto const vt = decLdrXUimm(p[j]); vt && !factory.off[vt->rn] && !vt->off) {
                                int const slot = dispatchOffset(p, std::min(n, j + 17), j);
                                if (slot == 0x10 || slot == 0x18) {
                                    offs.insert(eff);
                                    if (slot == 0x18) slot18Offs.insert(eff);
                                }
                            }
                            factory.step(p[j]);
                        }
                    }
                    self.step(p[i]);
                }
            }
            return slot18Offs.empty() ? offs : slot18Offs;
        };

        auto offs = collectFactoryOffs(dmTargets);
        if (offs.size() != 1u) offs = collectFactoryOffs(dmStructFns);
        if (offs.size() == 1u) out.dimensionManagerFactoryOff = *offs.begin();
    }

    if (out.dimensionManagerDefGroupOff < 0 && ctx.concreteEntry(out.dimensionDefGroupLookupVa)) {
        auto const lookup = out.dimensionDefGroupLookupVa;
        auto const collectGroupOffs = [&](uintptr_t fn, std::set<int32_t>& offs) {
            for (auto const call : registryCalls(ctx, fn, lookup)) {
                if (call.target == lookup && call.self >= 0x10 && call.self <= 0x100 && (call.self % 8) == 0
                    && call.self != out.dimensionManagerFactoryOff) {
                    offs.insert(call.self);
                }
            }
        };

        std::set<int32_t> dmOffs;
        for (auto fn : dmTargets) collectGroupOffs(fn, dmOffs);
        for (auto fn : dmStructFns) collectGroupOffs(fn, dmOffs);
        if (dmOffs.size() == 1u) {
            out.dimensionManagerDefGroupOff = *dmOffs.begin();
            return;
        }
        if (dmOffs.empty()) {
            auto const& cnhSlots = ctx.getSlots("ClientNetworkHandler");
            std::set<int32_t> callerOffs;
            auto callers = img.findBranchCallersBatch({lookup});
            for (auto const& hit : callers[lookup]) {
                if (!hit.isBl) continue;
                auto const fn = img.funcBounds(hit.pc).first;
                if (!ctx.concreteEntry(fn) || fn == out.cnhHandleDimensionDataPacketVa) continue;
                if (std::find(cnhSlots.begin(), cnhSlots.end(), fn) != cnhSlots.end()) continue;
                collectGroupOffs(fn, callerOffs);
            }
            if (callerOffs.size() == 1u) out.dimensionManagerDefGroupOff = *callerOffs.begin();
        }
    }
}

void resolveLevelTimeManagerFallback(ResolveContext& ctx) {
    auto& out = ctx.out;
    if (out.levelTimeManagerOff >= 0) return;
    auto const& img = ctx.img;

    constexpr std::string_view kEmplaceSubstr = "__shared_ptr_emplaceI21TickTimeManagerClient";
    std::vector<uintptr_t> tables;
    for (auto const& [va, name] : img.findRodataCstrSubstr("21TickTimeManagerClient")) {
        if (name.find(kEmplaceSubstr) == std::string::npos) continue;
        RodataExactCache const cache{{name, {va}}};
        for (auto const& vt : img.resolvePrimaryVtable(name, &cache, false)) {
            if (vt.vtable) tables.push_back(vt.vtable);
        }
    }
    if (tables.empty()) {
        constexpr std::string_view kPrefix = "NSt6__ndk120__shared_ptr_emplaceI21TickTimeManagerClient";
        for (auto const& r : img.roRanges) {
            auto const* base = reinterpret_cast<char const*>(r.start);
            size_t const len = static_cast<size_t>(r.end - r.start);
            std::string_view const sv(base, len);
            size_t pos = 0;
            while ((pos = sv.find(kPrefix, pos)) != std::string_view::npos) {
                size_t end = pos + kPrefix.size();
                while (end < len && end - pos < 512 && base[end] != '\0') ++end;
                if (end < len && base[end] == '\0') {
                    std::string const name(base + pos, end - pos);
                    RodataExactCache const cache{{name, {r.start + pos}}};
                    for (auto const& vt : img.resolvePrimaryVtable(name, &cache, false)) {
                        if (vt.vtable) tables.push_back(vt.vtable);
                    }
                }
                pos += kPrefix.size();
            }
        }
    }
    if (tables.empty()) return;
    std::sort(tables.begin(), tables.end());
    tables.erase(std::unique(tables.begin(), tables.end()), tables.end());

    std::set<int32_t> matches;
    std::set<std::pair<uintptr_t, uintptr_t>> seen;
    for (auto const& [table, pcs] : img.findAdrpAddXrefsBatch(tables, 32)) {
        for (auto pc : pcs) {
            auto const fn = img.funcBounds(pc).first;
            if (!ctx.concreteEntry(fn) || !seen.emplace(fn, pc).second) continue;
            auto const [size, p, n] = img.getFuncInsns(fn, 32768);
            (void)size;
            size_t const at = (pc - fn) / 4u;
            if (at >= n) continue;
            auto const page = decAdrp(p[at], pc);
            if (!page || page->rd == 31 || page->page != (table & ~uintptr_t{0xfff})) continue;

            ArgumentOffsets address(page->rd);
            size_t storeIdx = n;
            uint8_t emplaceReg = 31;
            for (size_t j = at + 1; j < n && j <= at + 24 && p[j] != kInsnRet; ++j) {
                auto const isTable = [&](unsigned reg) {
                    return address.off[reg] >= 0 && page->page + static_cast<uintptr_t>(address.off[reg]) == table;
                };
                if (auto const st = decStrXUimm(p[j]); st && !st->off && isTable(st->rt) && st->rn != 31) {
                    storeIdx = j;
                    emplaceReg = st->rn;
                    break;
                }
                if (auto const st = decSturX(p[j]); st && !st->off && isTable(st->rt) && st->rn != 31) {
                    storeIdx = j;
                    emplaceReg = st->rn;
                    break;
                }
                if (auto const st = decStpXSigned(p[j]); st && !st->off && isTable(st->rt1) && st->rn != 31) {
                    storeIdx = j;
                    emplaceReg = st->rn;
                    break;
                }
                address.step(p[j]);
            }
            if (storeIdx >= n || emplaceReg == 31) continue;

            size_t backStart = storeIdx;
            while (backStart > 0 && storeIdx - backStart < 16) {
                uint32_t const w = p[backStart - 1];
                if (arm64decode::isBl(w) || decBrBlr(w) || w == kInsnRet) break;
                ArgumentOffsets test(emplaceReg);
                test.step(w);
                if (test.off[emplaceReg] != 0) break;
                --backStart;
            }
            ArgumentOffsets emplace(emplaceReg);
            for (size_t j = backStart; j < storeIdx; ++j) emplace.step(p[j]);

            ArgumentOffsets self(0);
            for (size_t j = 0; j < storeIdx; ++j) self.step(p[j]);

            std::set<int32_t> ptrStores, ctrlStores;
            size_t const end = std::min(n, storeIdx + 512u);
            for (size_t j = storeIdx; j < end && p[j] != kInsnRet; ++j) {
                uint32_t const w = p[j];
                auto const record = [&](unsigned rt, unsigned rn, int32_t off) {
                    if (rt == 31 || rn == 31 || self.off[rn] < 0) return;
                    int32_t const eff = self.off[rn] + off;
                    if (eff < 0x100 || (eff % 8) != 0) return;
                    if (emplace.off[rt] == 0x18) ptrStores.insert(eff);
                    else if (emplace.off[rt] == 0) ctrlStores.insert(eff);
                };
                if (auto const st = decStrXUimm(w)) record(st->rt, st->rn, st->off);
                else if (auto const st = decSturX(w)) record(st->rt, st->rn, st->off);
                else if (auto const st = decStpXSigned(w)) {
                    record(st->rt1, st->rn, st->off);
                    record(st->rt2, st->rn, st->off + 8);
                }
                emplace.step(w);
                self.step(w);
            }
            for (int32_t off : ptrStores) {
                if (ctrlStores.count(off + 8)) matches.insert(off);
            }
        }
    }
    if (matches.size() == 1u) out.levelTimeManagerOff = *matches.begin();
}

void resolveItemSave(ResolveContext& ctx, ResolveContext::Addresses const& refs, ResolveContext::Addresses const& blocks) {
    auto const& img = ctx.img;
    auto& out = ctx.out;
    std::set<uintptr_t> saves, blockSaves;
    for (auto pc : refs) {
        auto const fn = img.funcBounds(pc).first;
        auto const [size, p, n] = img.getFuncInsns(fn, 64);
        ArgumentOffsets result(8);
        for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
            auto st = decStrXUimm(p[i]);
            if (!st) st = decSturX(p[i]);
            auto const pair = decStpXSigned(p[i]);
            auto const mv = decMovXReg(p[i]);
            auto const stack = [](unsigned rn) { return rn == 31 || rn == 29; };
            if ((!result.off[8] && savesSret(p[i]))
                || (mv && !result.off[mv->src] && mv->dst >= 19 && mv->dst <= 28)
                || (st && ((!result.off[st->rn] && !st->off) || (stack(st->rn) && !result.off[st->rt])))
                || (pair && ((!result.off[pair->rn] && !pair->off)
                             || (stack(pair->rn) && (!result.off[pair->rt1] || !result.off[pair->rt2]))))) {
                saves.insert(fn);
                if (std::any_of(blocks.begin(), blocks.end(), [&](auto ref) { return ref >= fn && ref < fn + size; }))
                    blockSaves.insert(fn);
                break;
            }
            result.step(p[i]);
        }
    }
    if (blockSaves.size() == 1) saves.swap(blockSaves);
    if (saves.size() != 1) return;
    auto const fn = *saves.begin();
    out.itemStackBaseSaveVa = fn;
    auto const [size, p, n] = img.getFuncInsns(fn, 8192);
    std::map<uintptr_t, int> getters, nearby;
    for (size_t i = 0; i < n; ++i) {
        auto const pc = fn + i * 4;
        auto const b = decBBl(p[i], pc);
        if (!b || !b->isBl) continue;
        auto const target = img.resolveVeneer(b->target);
        auto const [q, count] = img.getInsns(target, 2);
        if (count != 2 || q[1] != kInsnRet) continue;
        auto const add = decAddXUimm(q[0]);
        if (!add || add->rn || add->rd || add->imm < 0x40 || add->imm > 0x200) continue;
        getters[target] = add->imm;
        for (auto ref : blocks)
            if (ref >= fn && ref < fn + size && std::max(ref, pc) - std::min(ref, pc) <= 128) nearby[target] = add->imm;
    }
    if (!nearby.empty()) getters.swap(nearby);
    if (getters.size() == 1) {
        out.blockGetSerializationIdVa = getters.begin()->first;
        out.blockSerializationIdOff   = getters.begin()->second;
    }
}

uintptr_t resolveCompoundWrite(ResolveContext& ctx) {
    auto const& slots = ctx.getSlots("CompoundTag");
    for (size_t slot : {3, 1, 2, 4, 5, 6, 7, 8}) {
        if (slot >= slots.size()) continue;
        auto const fn = slots[slot];
        auto const [size, p, n] = ctx.img.getFuncInsns(fn, 160);
        uintptr_t body = 0;
        ArgumentOffsets output(1);
        for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
            if (i < 3 && i + 1 < n && (decMovWWzr(p[i]) == 2 || p[i] == 0x52800002u)) {
                auto const tail = decBBl(p[i + 1], fn + 4 * (i + 1));
                if (tail && !tail->isBl) body = ctx.img.resolveVeneer(tail->target);
            }
            if (auto vt = decLdrXUimm(p[i]); vt && !vt->off && !output.off[vt->rn]) {
                int const off = dispatchOffset(p, n, i);
                if (off == 0x30 || off == 0x10) body = fn;
            }
            if (body && ctx.img.isText(body)) {
                std::tie(ctx.out.compoundTagWriteSlot, ctx.out.compoundTagWriteVa) =
                    std::make_tuple(static_cast<int>(slot), fn);
                return body;
            }
            output.step(p[i]);
        }
    }
    return 0;
}

void resolveNbtWrite(ResolveContext& ctx, uintptr_t table, ResolveContext::Addresses const& refs) {
    auto const body = resolveCompoundWrite(ctx);
    if (!body) return;
    auto const& img = ctx.img;
    auto const callsWrite = [&](uintptr_t target) {
        return target == body || target == ctx.out.compoundTagWriteVa;
    };
    auto const virtualWrites = [&](uintptr_t candidate) {
        if (ctx.out.compoundTagWriteSlot < 0) return false;
        int const writeOff       = ctx.out.compoundTagWriteSlot * 8;
        auto const [sz, w, nIns] = img.getFuncInsns(candidate, 64);
        ArgumentOffsets tag(0), outArg(1);
        for (size_t m = 0; m < nIns && w[m] != kInsnRet; ++m) {
            if (auto vt = decLdrXUimm(w[m]); vt && !vt->off && !tag.off[vt->rn]
                && dispatchOffset(w, nIns, m, true) == writeOff) {
                ArgumentOffsets t = tag, o = outArg;
                for (size_t r = m; r < nIns && r <= m + 8; ++r) {
                    if (arm64decode::blrReg(w[r])) {
                        if (!t.off[0] && !o.off[1]) return true;
                        break;
                    }
                    if (arm64decode::isBl(w[r]) || w[r] == kInsnRet) break;
                    t.step(w[r]);
                    o.step(w[r]);
                }
            }
            tag.step(w[m]);
            outArg.step(w[m]);
        }
        return false;
    };
    std::set<uintptr_t> checked, writers;
    for (auto pc : refs) {
        auto const [size, p, n] = img.getFuncInsns(pc, 96);
        auto const page = n ? decAdrp(p[0], pc) : std::nullopt;
        if (!page) continue;
        ArgumentOffsets address(page->rd);
        for (size_t i = 1; i < n && i <= 48 && p[i] != kInsnRet; ++i) {
            auto const matches = [&](unsigned reg) {
                return address.off[reg] >= 0 && page->page + address.off[reg] == table;
            };
            auto st = decStrXUimm(p[i]);
            if (!st) st = decSturX(p[i]);
            auto const pair = decStpXSigned(p[i]);
            auto const stack = [&](unsigned reg) {
                if (reg == 31 || reg == 29) return true;
                auto const begin = std::max(img.funcBounds(pc).first, pc - 128);
                auto const [q, count] = img.getInsns(begin, (pc - begin) / 4 + i);
                for (size_t k = count; k > 0;) {
                    auto const w = q[--k];
                    if ((w & 31u) != reg) continue;
                    if (auto add = decAddXUimm(w)) return add->rn == 31 || add->rn == 29;
                    if (auto sub = decSubXUimm(w)) return sub->rn == 31 || sub->rn == 29;
                    if (auto mv = decMovXReg(w)) {
                        reg = mv->src;
                        if (reg == 29) return true;
                    } else if (decLdrXUimm(w)) break;
                }
                return false;
            };
            bool const stored = (st && matches(st->rt) && stack(st->rn))
                             || (pair && (matches(pair->rt1) || matches(pair->rt2)) && stack(pair->rn));
            address.step(p[i]);
            if (!stored) continue;
            for (size_t j = i + 1; j < n && j <= i + 40 && p[j] != kInsnRet; ++j) {
                auto const b = decBBl(p[j], pc + j * 4);
                if (!b || !b->isBl) continue;
                auto const fn = img.resolveVeneer(b->target);
                if (!checked.insert(fn).second || callsWrite(fn)) continue;
                auto const [writerSize, q, count] = img.getFuncInsns(fn, 32);
                ArgumentOffsets tag(0);
                for (size_t k = 0; k < count && q[k] != kInsnRet; ++k) {
                    // Either branch polarity can guard the nullable input tag.
                    auto const check = decCbzX(q[k] & ~0x01000000u, fn + k * 4);
                    if (!check || tag.off[check->reg] != 0) {
                        tag.step(q[k]);
                        continue;
                    }
                    if (virtualWrites(fn)) writers.insert(fn);
                    for (auto helper : directCalls(img, fn, true)) {
                        if (callsWrite(helper)) writers.insert(fn);
                        else if (ctx.concreteEntry(helper)) {
                            auto const calls = directCalls(img, helper, true);
                            if (std::any_of(calls.begin(), calls.end(), callsWrite)) writers.insert(fn);
                        }
                    }
                    break;
                }
            }
            break;
        }
    }
    if (writers.size() == 1) ctx.out.nbtIoWriteVa = *writers.begin();
}

uintptr_t paletteGetBlock(
    RuntimeImage const& img, ResolveContext::Addresses const& slots, int* outSlot = nullptr,
    int32_t* outSeqVecOff = nullptr
) {
    struct Match {
        uintptr_t fn   = 0;
        int       slot = -1;
        int32_t   off  = -1;
    };
    auto pick = [&](Match const& m) {
        if (outSlot) *outSlot = m.slot;
        if (outSeqVecOff) *outSeqVecOff = m.off;
        return m.fn;
    };
    std::map<uintptr_t, Match> matches, fallback;
    for (size_t slot : {4, 1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12}) {
        if (slot >= slots.size()) continue;
        auto const fn = img.resolveVeneer(slots[slot]);
        auto const [size, p, n] = img.getFuncInsns(fn, 64);
        ArgumentOffsets self(0);
        for (size_t i = 0; i < n; ++i) {
            auto const indexed = [&](unsigned rn, unsigned rt, int off) {
                if (self.off[rn] != 0 || rt == 31 || off < 0x18 || off > 0x90) return false;
                ArgumentOffsets base(rt);
                for (size_t j = i + 1; j < n && j <= i + 24; ++j) {
                    // LDR Xt,[Xn,Xm,LSL #3] or an extended Wm index.
                    if ((p[j] & 0xffe01c00u) == 0xf8601800u && (p[j] & 31u) != 31u && !base.off[(p[j] >> 5) & 31u]) {
                        if (off >= 0x20 && off <= 0x80) return true;
                        // Wider layout matches require a unique function, even at slot 4.
                        fallback.emplace(fn, Match{fn, static_cast<int>(slot), static_cast<int32_t>(off)});
                        return false;
                    }
                    base.step(p[j]);
                }
                return false;
            };
            auto const ld = decLdrXUimm(p[i]);
            auto const pair = decLdpXSigned(p[i]);
            int32_t matchedOff = -1;
            if (ld && indexed(ld->rn, ld->rt, ld->off)) {
                matchedOff = ld->off;
            } else if (pair) {
                if (indexed(pair->rn, pair->rt1, pair->off)) matchedOff = pair->off;
                else if (indexed(pair->rn, pair->rt2, pair->off + 8)) matchedOff = pair->off + 8;
            }
            if (matchedOff >= 0) {
                Match const m{fn, static_cast<int>(slot), matchedOff};
                if (slot == 4) return pick(m);
                matches.emplace(fn, m);
                break;
            }
            self.step(p[i]);
        }
    }
    if (matches.empty() && fallback.size() == 1) return pick(fallback.begin()->second);
    return matches.size() == 1 ? pick(matches.begin()->second) : 0;
}

void resolvePalette(
    ResolveContext& ctx, uintptr_t table, ResolveContext::Addresses const& paletteRefs,
    ResolveContext::Addresses const& levelRefs
) {
    auto const& img = ctx.img;
    auto& out = ctx.out;
    auto const& paletteSlots = ctx.getSlots("BlockPalette");
    out.blockPaletteGetBlockVa =
        paletteGetBlock(img, paletteSlots, &out.blockPaletteGetBlockSlot, &out.blockPaletteSeqVecOff);
    if (paletteSlots.size() > 2) {
        auto const [p, n] = img.getInsns(img.resolveVeneer(paletteSlots[2]), 2);
        auto const mz = n == 2 ? decMovzW(p[0]) : std::nullopt;
        if (n == 2 && p[1] == kInsnRet && (decMovWWzr(p[0]) == 0 || (mz && mz->rd == 0 && mz->imm16 == 0))) {
            out.blockPaletteIsHashedSlot = 2;
        }
    }
    auto const& hashPaletteSlots = ctx.getSlots("BlockHashPalette");
    auto const isStubRet = [&](uintptr_t slotVa, uint32_t insn0) {
        auto const [p, n] = img.getInsns(img.resolveVeneer(slotVa), 2);
        return n == 2 && p[0] == insn0 && p[1] == kInsnRet;
    };
    if (paletteSlots.size() > 2 && hashPaletteSlots.size() == 6
        && isStubRet(paletteSlots[2], 0x2a1f03e0u)
        && isStubRet(hashPaletteSlots[2], 0x52800020u)) {
        auto const fn = img.resolveVeneer(hashPaletteSlots[5]);
        auto const [size, p, n] = img.getFuncInsns(fn, 16);
        (void)size;
        std::set<int32_t> hits;
        ArgumentOffsets block(1);
        for (size_t i = 0; i < n; ++i) {
            uint32_t const w = p[i];
            if (w == kInsnRet || decBBl(w, fn + i * 4) || decBrBlr(w)
                || (w & 0xFF000010u) == 0x54000000u
                || (w & 0x7E000000u) == 0x34000000u
                || (w & 0x7E000000u) == 0x36000000u) {
                break;
            }
            if (auto ld = decLdrWUimm(w);
                ld && ld->off >= 0x80 && ld->off <= 0x200 && (ld->off % 4 == 0) && block.off[ld->rn] == 0) {
                hits.insert(ld->off);
            }
            block.step(w);
        }
        if (hits.size() == 1) out.blockSerializationIdHashForNetworkOff = *hits.begin();
    }

    std::map<int, int> getters;
    auto const& level = ctx.getSlots("Level");
    for (size_t i = 0; i < level.size(); ++i) {
        auto const [p, n] = img.getInsns(level[i], 2);
        if (n != 2 || p[1] != kInsnRet) continue;
        auto const ld = decLdrXUimm(p[0]);
        if (ld && !ld->rn && !ld->rt && ld->off >= 0x80 && ld->off <= 0x400) getters[static_cast<int>(i)] = ld->off;
    }
    if (getters.empty()) return;

    // Follow an allocated palette through its constructor and ownership transfer to Level.
    std::set<uintptr_t> constructors, levels;
    for (auto pc : paletteRefs) {
        auto const fn = img.funcBounds(pc).first;
        if (writesItemVtable(img, fn, table)) constructors.insert(fn);
    }
    for (auto pc : levelRefs) levels.insert(img.funcBounds(pc).first);
    std::set<int> constructed, allocated, loaded, dispatched;
    for (auto fn : levels) {
        auto const [size, p, n] = img.getFuncInsns(fn, 32768);
        ArgumentOffsets self(0);
        for (size_t i = 0; i < n; ++i) {
            auto const pc = fn + i * 4;
            auto const b = decBBl(p[i], pc);
            auto const page = decAdrp(p[i], pc);
            ArgumentOffsets object(0);
            size_t start = i + 1;
            bool allocation = false;
            if (b && b->isBl && constructors.count(img.resolveVeneer(b->target))) {
                // AAPCS64 constructors need not return this. Recover its saved alias before BL.
                for (size_t j = i; j > 0 && i - j < 8;) {
                    auto const mv = decMovXReg(p[--j]);
                    if (arm64decode::isBl(p[j])) break;
                    if (mv && !mv->dst) {
                        object.off[mv->src] = 0;
                        break;
                    }
                    if (mv && !mv->src) object.off[mv->dst] = 0;
                }
            } else if (b && b->isBl) {
                // Inlined construction can leave only the allocation size and the ownership store.
                for (size_t j = i; j && i - j < 8;) {
                    auto const w = p[--j];
                    if (arm64decode::isBl(w) || decBrBlr(w) || w == kInsnRet) break;
                    if ((w & 31u) != 0) continue;
                    auto const imm = decMovzW(w & 0x7fffffffu);
                    allocation = imm && imm->imm16 == 0x68;
                    break;
                }
                if (!allocation) start = n;
            } else if (page && std::find(paletteRefs.begin(), paletteRefs.end(), pc) != paletteRefs.end()) {
                ArgumentOffsets address(page->rd);
                for (; start < n && start <= i + 24; ++start) {
                    auto const st = decStrXUimm(p[start]);
                    auto const pair = decStpXSigned(p[start]);
                    auto const isTable = [&](unsigned reg) {
                        return address.off[reg] >= 0 && page->page + address.off[reg] == table;
                    };
                    if ((st && !st->off && isTable(st->rt)) || (pair && !pair->off && isTable(pair->rt1))) {
                        object = ArgumentOffsets(st ? st->rn : pair->rn);
                        break;
                    }
                    address.step(p[start]);
                }
                if (start > i + 24) start = n;
            } else start = n;
            self.step(p[i]);
            if (start >= n) continue;
            auto receiver = self;
            for (size_t j = i + 1; j < n && j < start + 96 && p[j] != kInsnRet; ++j) {
                if (j >= start) {
                    auto const record = [&](int rt, int rn, int off) {
                        if (!object.off[rt] && receiver.off[rn] >= 0)
                            (allocation ? allocated : constructed).insert(receiver.off[rn] + off);
                    };
                    if (auto st = decStrXUimm(p[j])) record(st->rt, st->rn, st->off);
                    if (auto st = decStpXSigned(p[j])) {
                        record(st->rt1, st->rn, st->off);
                        record(st->rt2, st->rn, st->off + 8);
                    }
                    object.step(p[j]);
                }
                receiver.step(p[j]);
            }
        }
    }
    if (auto const get = out.blockPaletteGetBlockVa) {
        auto callers = img.findBranchCallersBatch({get});
        for (auto hit : callers[get]) {
            auto const begin = std::max(img.funcBounds(hit.pc).first, hit.pc - 64);
            auto const [p, n] = img.getInsns(begin, (hit.pc - begin) / 4);
            for (size_t j = n; j > 0;) {
                auto const w = p[--j];
                if (auto br = decBrBlr(w); br && br->isBlr) {
                    int const slot = virtualSlot(p, j);
                    if (getters.count(slot)) dispatched.insert(slot);
                    break;
                }
                if (arm64decode::isBl(w) || w == kInsnRet) break;
                if (auto ld = decLdrXUimm(w); ld && !ld->rt) {
                    if (ld->rn != 31 && ld->rn != 29) loaded.insert(ld->off);
                    break;
                }
                if (auto mv = decMovXReg(w); mv && !mv->dst) break;
            }
        }
    }
    int best = 0, winner = -1;
    for (auto [slot, off] : getters) {
        int const score = static_cast<int>(8 * constructed.count(off) + 4 * allocated.count(off)
                                           + 2 * dispatched.count(slot) + loaded.count(off));
        if (score > best) {
            best = score;
            winner = slot;
        } else if (score == best && winner >= 0 && getters.at(winner) != off) winner = -1;
    }
    if (winner >= 0) {
        out.levelGetBlockPaletteSlot = winner;
        out.levelBlockPaletteOff = getters.at(winner);
    }
}

void resolveRegistryAnchors(ResolveContext& ctx) {
    auto const& img = ctx.img;
    // World access precedes network resolution. Batch optional RTTI and registration strings here.
    std::vector<std::pair<std::string, std::string>> names;
    for (std::string name : {"StartGamePacket", "ItemRegistryPacket", "DimensionDataPacket"}) {
        auto const type = std::to_string(name.size()) + name;
        if (ctx.getSlots(name.c_str()).empty()) names.emplace_back(name, type);
        if (!ctx.getSlots(("Dispatcher_" + name).c_str()).empty()) continue;
        for (auto suffix : {"Lb0EE", "Lb1EE"})
            names.emplace_back("Dispatcher_" + name, "31PacketHandlerDispatcherInstanceI" + type + suffix);
    }
    names.emplace_back("BlockPalette", "12BlockPalette");
    names.emplace_back("BlockHashPalette", "16BlockHashPalette");
    names.emplace_back("StringByteOutput", "16StringByteOutput");
    constexpr std::string_view invalid = "Dimension '%s' from pack id '%s' was invalid and could not be created!";
    constexpr std::string_view literals[]{
        "Block Properties", "getHeightRange", "minecraft:overworld", "minecraft:ocean", invalid, "WasPickedUp", "Block"
    };
    std::vector<std::string_view> queries(std::begin(literals), std::end(literals));
    for (auto const& [key, type] : names) queries.push_back(type);
    auto cache = img.findRodataCstrExactBatch(queries);
    // Linker suffix folding can remove the leading NUL. RTTI must still point at
    // the first byte of the requested type name, never the enclosing lambda.
    std::vector<std::string_view> missing;
    for (auto key :
         {"12BlockPalette", "16BlockHashPalette", "16StringByteOutput", "WasPickedUp", "Block", "minecraft:ocean"})
        if (cache[key].empty()) missing.emplace_back(key);
    if (!missing.empty()) {
        auto tails = img.findRodataCstrTailBatch(missing);
        for (auto key : missing) cache[key] = std::move(tails[key]);
    }
    for (auto const& [key, type] : names) {
        if (!ctx.getSlots(key.c_str()).empty()) continue;
        auto tables = img.resolvePrimaryVtable(type, &cache, false);
        if (key == "BlockPalette" && tables.size() > 1) {
            std::erase_if(tables, [&](auto const& candidate) { return !paletteGetBlock(img, candidate.slots); });
        }
        if (tables.size() == 1) ctx.vtables.insert_or_assign(key, std::move(tables.front()));
    }
    std::vector<uintptr_t> targets;
    for (auto key : literals) {
        auto const& hits = cache[key];
        targets.insert(targets.end(), hits.begin(), hits.end());
    }
    auto const item = ctx.vtables.find("ItemRegistryPacket");
    if (item != ctx.vtables.end()) targets.push_back(item->second.vtable);
    auto const addTable = [&](char const* key) -> uintptr_t {
        auto const it = ctx.vtables.find(key);
        if (it == ctx.vtables.end()) return 0;
        targets.push_back(it->second.vtable); // RuntimeImage already returns the slot-zero address.
        return it->second.vtable;
    };
    auto const palette = addTable("BlockPalette");
    auto const output = addTable("StringByteOutput");
    if (ctx.out.vtableLevel) targets.push_back(ctx.out.vtableLevel);
    auto xrefs = img.findAdrpAddXrefsBatch(targets, 32);
    auto refs  = [&](std::string_view key) {
        std::vector<uintptr_t> pcs;
        for (auto va : cache[key]) pcs.insert(pcs.end(), xrefs[va].begin(), xrefs[va].end());
        return pcs;
    };
    resolveStartGame(ctx);
    resolveItemRegistry(ctx, xrefs[item == ctx.vtables.end() ? 0 : item->second.vtable]);
    resolveDimensionData(ctx, refs("minecraft:overworld"));
    auto const ocean = refs("minecraft:ocean");
    resolveDimensionRegistration(ctx, refs(invalid), ocean);
    if (!ctx.out.dimensionDefGroupInsertVa && ctx.concreteEntry(ctx.out.dimensionDefGroupLookupVa))
        resolveDimensionDefGroupInsertFallback(ctx);
    resolveDimensionFactory(ctx, ocean);
    if (ctx.out.dimensionManagerDefGroupOff < 0 || ctx.out.dimensionManagerFactoryOff < 0)
        resolveDimensionManagerFallback(ctx);
    resolveItemSave(ctx, refs("WasPickedUp"), refs("Block"));
    resolveNbtWrite(ctx, output, xrefs[output]);
    auto const& paletteRefs = xrefs[palette];
    resolvePalette(ctx, palette, paletteRefs, xrefs[ctx.out.vtableLevel]);
    resolveHeightRange(ctx, refs("getHeightRange"));
    if (ctx.out.levelTimeManagerOff < 0) resolveLevelTimeManagerFallback(ctx);
}

void resolveCustomBlockAnchors(ResolveContext& ctx) {
    auto const& img = ctx.img;
    auto&       out = ctx.out;

    auto const decAdrLocal = [](uint32_t w, uintptr_t pc) -> std::optional<std::pair<uint8_t, uintptr_t>> {
        if ((w & 0x9F000000u) != 0x10000000u) return std::nullopt;
        auto const rd    = static_cast<uint8_t>(w & 31u);
        auto const immlo = (w >> 29) & 3u;
        auto const immhi = (w >> 5) & 0x7FFFFu;
        int64_t const imm = signExt((immhi << 2) | immlo, 21);
        return std::pair{rd, static_cast<uintptr_t>(static_cast<int64_t>(pc) + imm)};
    };
    auto const decLdrbPreOrUimm = [](uint32_t w) -> std::optional<MemOp> {
        if (auto op = decLdrbUimm(w)) return op;
        if ((w & 0xFFE00C00u) == 0x38400C00u) {
            int32_t const imm = static_cast<int32_t>(signExt((w >> 12) & 0x1FFu, 9));
            return MemOp{static_cast<uint8_t>(w & 31u), static_cast<uint8_t>((w >> 5) & 31u), imm};
        }
        return std::nullopt;
    };
    auto const decCmpXReg = [](uint32_t w, uint8_t rn, uint8_t rm) -> bool {
        return w == (0xEB00001Fu | (static_cast<uint32_t>(rm) << 16) | (static_cast<uint32_t>(rn) << 5));
    };
    auto const isCondBr = [](uint32_t w, uint32_t cond) -> bool {
        return (w & 0xFF00001Fu) == (0x54000000u | cond);
    };
    auto const decLdrXPost8 = [](uint32_t w) -> std::optional<std::pair<uint8_t, uint8_t>> {
        if ((w & 0xFFFFFC00u) != 0xF8408400u) return std::nullopt;
        return std::pair{static_cast<uint8_t>(w & 31u), static_cast<uint8_t>((w >> 5) & 31u)};
    };
    auto const readAdrpAddRetTarget = [&](uintptr_t fn) -> uintptr_t {
        if (!img.isText(fn)) return 0;
        auto const [sz, ins, cnt] = img.getFuncInsns(fn, 8u);
        if (!ins || sz > 0x18u || cnt < 3u) return 0;
        for (size_t i = 0; i + 2u < cnt; ++i) {
            auto const ap = decAdrp(ins[i], fn + i * 4u);
            if (!ap || ap->rd != 0u) continue;
            auto const ad = decAddXUimm(ins[i + 1u]);
            if (ad && ad->rd == 0u && ad->rn == 0u && ins[i + 2u] == kInsnRet) {
                return ap->page + static_cast<uintptr_t>(ad->imm);
            }
        }
        return 0;
    };
    auto const extractBlockDefNameOff = [&](uintptr_t fn) -> int32_t {
        auto const [sz, ins, cnt] = img.getFuncInsns(fn, 64u);
        (void)sz;
        if (!ins || cnt < 4u) return -1;
        uint8_t defReg = 1u;
        for (size_t i = 0; i < cnt; ++i) {
            if (auto const mv = decMovXReg(ins[i]); mv && mv->src == 1u && mv->dst != 31u && mv->dst != 0u) {
                defReg = mv->dst;
            }
            if (auto const ad = decAddXUimm(ins[i]);
                ad && ad->rd == 1u && (ad->rn == 1u || ad->rn == defReg) && ad->imm >= 0x30 && ad->imm <= 0x80) {
                return ad->imm;
            }
            if (auto const ld = decLdrbPreOrUimm(ins[i]); ld && ld->rn != 31u && ld->off >= 0x30 && ld->off <= 0x80) {
                // On 10.4–30.5 `ldrb w9, [x21, #0x50]!` reads the SSO byte of BlockDefinition::mName.
                if (i + 1u < cnt && ((ins[i + 1u] & 0xFFFFFFE0u) == 0xF81C83A0u || (ins[i + 1u] & 0xFFE00C00u) == 0x38400C00u
                                     || (ins[i] & 0xFFE00C00u) == 0x38400C00u)) {
                    return ld->off;
                }
            }
        }
        return -1;
    };

    // 1. BlockProperty stride & CompoundTag offset from digestServerBlockProperties.
    if (img.isText(out.digestServerBlockPropertiesVa)) {
        auto const [sz, ins, cnt] = img.getFuncInsns(out.digestServerBlockPropertiesVa, 2600u);
        (void)sz;
        if (ins && cnt > 8u) {
            for (size_t i = 0; i + 6u < cnt; ++i) {
                auto const ad = decAddXUimm(ins[i]);
                if (!ad || ad->rd != ad->rn || ad->rd == 31u || ad->imm < 0x20 || ad->imm > 0x80 || (ad->imm & 7) != 0)
                    continue;
                bool hasCmpEq = false;
                int32_t tagOff = -1;
                for (size_t j = i + 1u; j < cnt && j <= i + 10u; ++j) {
                    if ((ins[j] & 0xFFE0001Fu) == 0xEB00001Fu && ((ins[j] >> 5) & 31u) == ad->rd) {
                        if (j + 1u < cnt && isCondBr(ins[j + 1u], 0u)) hasCmpEq = true;
                    }
                    if (hasCmpEq) {
                        if (auto const t = decAddXUimm(ins[j]);
                            t && t->rd == 0u && t->rn == ad->rd && t->imm >= 0x08 && t->imm < ad->imm) {
                            tagOff = t->imm;
                            break;
                        }
                    }
                }
                if (hasCmpEq && tagOff >= 0) {
                    out.blockPropertyStride = ad->imm;
                    out.blockPropertyTagOff = tagOff;
                    break;
                }
            }
        }
    }

    // 2. Batch rodata lookups for "block_definitions" and optional geometry error literal.
    constexpr std::string_view kStrBlockDefs = "block_definitions";
    constexpr std::string_view kStrGeomErr =
        "geometry file could not be loaded: expected the contents to be inside a JSON object - The file has to start with an \"{\" and end with a \"}\"";
    std::vector<std::string_view> queries{kStrBlockDefs, kStrGeomErr};
    auto strCache = img.findRodataCstrExactBatch(queries);
    std::vector<uintptr_t> targets;
    for (auto q : queries) {
        auto const& hits = strCache[q];
        targets.insert(targets.end(), hits.begin(), hits.end());
    }
    auto xrefs = img.findAdrpAddXrefsBatch(targets, 32u);
    auto collectFuncs = [&](std::string_view key) {
        std::set<uintptr_t> fns;
        for (auto va : strCache[key]) {
            for (auto pc : xrefs[va]) {
                auto const [s, e] = img.funcBounds(pc);
                (void)e;
                if (s != 0 && img.isText(s)) fns.insert(s);
            }
        }
        return fns;
    };

    auto const geomFuncs = collectFuncs(kStrGeomErr);
    if (geomFuncs.size() == 1u) {
        // kStrGeomErr lives in the 7-arg parsed-JSON core; walk 2-hop callers to find the
        // 4-arg loadModelPackFromStringSync wrapper (size 0x180..0x280, immediately before hop-1,
        // calling both hop-1 and the commit helper right after hop-1).
        uintptr_t const geomCoreVa = *geomFuncs.begin();
        auto const      hop1Map    = img.findBranchCallersBatch({geomCoreVa});
        auto const      hop1It     = hop1Map.find(geomCoreVa);
        std::vector<uintptr_t> hop1Funcs;
        if (hop1It != hop1Map.end()) {
            for (auto const& hit : hop1It->second) {
                if (!hit.isBl) continue;
                auto const [s, e] = img.funcBounds(hit.pc);
                if (s != 0 && e > s && img.isText(s)) hop1Funcs.push_back(s);
            }
        }
        std::sort(hop1Funcs.begin(), hop1Funcs.end());
        hop1Funcs.erase(std::unique(hop1Funcs.begin(), hop1Funcs.end()), hop1Funcs.end());

        std::set<uintptr_t> wrappers;
        if (!hop1Funcs.empty()) {
            auto const hop2Map = img.findBranchCallersBatch(hop1Funcs);
            for (uintptr_t hop1Va : hop1Funcs) {
                auto const [h1Start, h1End] = img.funcBounds(hop1Va);
                if (h1Start == 0 || h1End <= h1Start) continue;
                auto const h2It = hop2Map.find(hop1Va);
                if (h2It == hop2Map.end()) continue;
                std::set<uintptr_t> cands;
                for (auto const& hit : h2It->second) {
                    if (!hit.isBl) continue;
                    auto const [cs, ce] = img.funcBounds(hit.pc);
                    if (cs == 0 || ce <= cs || !img.isText(cs)) continue;
                    size_t const csz = static_cast<size_t>(ce - cs);
                    if (csz < 0x180u || csz > 0x280u || h1Start < ce || (h1Start - ce) > 0x10u) continue;
                    cands.insert(cs);
                }
                for (uintptr_t cs : cands) {
                    auto const [csz, cins, ccnt] = img.getFuncInsns(cs, 160u);
                    (void)csz;
                    if (!cins) continue;
                    bool callsHop1   = false;
                    bool callsCommit = false;
                    for (size_t i = 0; i < ccnt; ++i) {
                        auto const br = decBBl(cins[i], cs + i * 4u);
                        if (!br || !br->isBl) continue;
                        uintptr_t const tgt = img.resolveVeneer(br->target);
                        if (tgt == hop1Va) callsHop1 = true;
                        if (tgt == h1End) callsCommit = true;
                    }
                    if (callsHop1 && callsCommit) wrappers.insert(cs);
                }
            }
        }
        if (wrappers.size() == 1u) out.geometryLoadModelPackSyncVa = *wrappers.begin();
    }

    auto const bdgLoadFuncs = collectFuncs(kStrBlockDefs);
    if (bdgLoadFuncs.size() != 1u) return;
    uintptr_t const bdgLoadVa = *bdgLoadFuncs.begin();

    // 3. Unique caller of bdgLoadBlockDefinitions -> Level::initBlockDefs.
    auto const bdgCallersMap = img.findBranchCallersBatch({bdgLoadVa});
    auto const bdgIt         = bdgCallersMap.find(bdgLoadVa);
    std::set<uintptr_t> ibdCands;
    if (bdgIt != bdgCallersMap.end()) {
        for (auto const& hit : bdgIt->second) {
            if (!hit.isBl) continue;
            auto const [s, e] = img.funcBounds(hit.pc);
            (void)e;
            if (s != 0 && img.isText(s)) ibdCands.insert(s);
        }
    }
    if (ibdCands.size() != 1u) return;
    uintptr_t const ibdVa = *ibdCands.begin();
    out.levelInitBlockDefsVa = ibdVa;

    auto const& lvSlots = ctx.getSlots("Level");
    for (size_t i = 0; i < lvSlots.size(); ++i) {
        if (img.resolveVeneer(lvSlots[i]) == ibdVa) {
            out.levelInitBlockDefsSlot = static_cast<int32_t>(i);
            if (i + 1u < lvSlots.size()) {
                out.levelInitFromDefsSlot = static_cast<int32_t>(i + 1u);
                out.levelInitFromDefsVa   = img.resolveVeneer(lvSlots[i + 1u]);
            }
            break;
        }
    }

    if (out.levelGetBlockPaletteSlot >= 0 && static_cast<size_t>(out.levelGetBlockPaletteSlot) < lvSlots.size()) {
        out.levelGetBlockPaletteVa = img.resolveVeneer(lvSlots[static_cast<size_t>(out.levelGetBlockPaletteSlot)]);
    }

    // 4. Inside Level::initBlockDefs: btrForEachBlockTypeVa, btrSingletonVa, blockTypeNameOff,
    //    bdgBlockDefsListHeadOff, bdgRegisterDataDrivenOneVa, blockDefNameOff.
    {
        auto const [sz, ins, cnt] = img.getFuncInsns(ibdVa, 256u);
        (void)sz;
        if (!ins || cnt < 8u) return;

        size_t bdgCallIdx = cnt;
        size_t forEachIdx = cnt;
        uintptr_t lambdaVa = 0;
        for (size_t i = 0; i < cnt; ++i) {
            uintptr_t const pc = ibdVa + i * 4u;
            if (auto const br = decBBl(ins[i], pc); br && br->isBl) {
                uintptr_t const tgt = img.resolveVeneer(br->target);
                if (tgt == bdgLoadVa) bdgCallIdx = i;
                if (forEachIdx == cnt && lambdaVa != 0 && i > 0u && tgt != bdgLoadVa) {
                    out.btrForEachBlockTypeVa = tgt;
                    forEachIdx                = i;
                }
            }
            if (forEachIdx == cnt) {
                if (auto const ad = decAdrLocal(ins[i], pc); ad && ad->first == 1u && img.isText(ad->second)) {
                    lambdaVa = ad->second;
                } else if (auto const ap = decAdrp(ins[i], pc); ap && ap->rd == 1u && i + 1u < cnt) {
                    if (auto const add = decAddXUimm(ins[i + 1u]); add && add->rd == 1u && add->rn == 1u) {
                        uintptr_t const cand = ap->page + static_cast<uintptr_t>(add->imm);
                        if (img.isText(cand)) lambdaVa = cand;
                    }
                }
            }
        }

        // btrSingletonVa: either getter call `bl get()` or inlined `adrp x0; add x0, x0, #off` before bl btrForEach.
        if (forEachIdx < cnt) {
            size_t const start = forEachIdx > 12u ? forEachIdx - 12u : 0u;
            for (size_t i = forEachIdx; i > start;) {
                --i;
                uintptr_t const pc = ibdVa + i * 4u;
                if (auto const br = decBBl(ins[i], pc); br && br->isBl) {
                    if (uintptr_t const singleton = readAdrpAddRetTarget(img.resolveVeneer(br->target))) {
                        out.btrSingletonVa = singleton;
                        break;
                    }
                }
                if (auto const ap = decAdrp(ins[i], pc); ap && ap->rd == 0u && i + 1u < forEachIdx) {
                    if (auto const add = decAddXUimm(ins[i + 1u]); add && add->rd == 0u && add->rn == 0u) {
                        out.btrSingletonVa = ap->page + static_cast<uintptr_t>(add->imm);
                        break;
                    }
                }
            }
        }

        // blockTypeNameOff from the lambda passed to btrForEachBlockType.
        if (lambdaVa != 0) {
            auto const [lsz, lins, lcnt] = img.getFuncInsns(lambdaVa, 160u);
            (void)lsz;
            if (lins && lcnt > 0u) {
                for (size_t i = 0; i < lcnt; ++i) {
                    if (auto const br = decBBl(lins[i], lambdaVa + i * 4u); br && br->isBl) {
                        uintptr_t const tgt = img.resolveVeneer(br->target);
                        auto const [gi, gn] = img.getInsns(tgt, 2u);
                        if (gi && gn == 2u) {
                            auto const ad = decAddXUimm(gi[0]);
                            auto const b  = decBBl(gi[1], tgt + 4u);
                            if (ad && ad->rd == 0u && ad->rn == 0u && ad->imm >= 0x60 && ad->imm <= 0xC0
                                && ((b && !b->isBl) || gi[1] == kInsnRet)) {
                                // Skip getRawName if we already saw getFullName, otherwise keep lowest offset.
                                if (out.blockTypeNameOff < 0 || ad->imm < out.blockTypeNameOff) {
                                    out.blockTypeNameOff = ad->imm;
                                }
                            }
                        }
                    }
                }
                if (out.blockTypeNameOff < 0) {
                    for (size_t i = 0; i < lcnt && i < 48u; ++i) {
                        if (auto const lb = decLdrbPreOrUimm(lins[i]);
                            lb && lb->rn == 1u && lb->off >= 0x90 && lb->off <= 0xD0) {
                            out.blockTypeNameOff = lb->off - 0x28;
                            break;
                        }
                    }
                }
            }
        }

        // bdgRegisterDataDrivenOneVa & bdgBlockDefsListHeadOff in tail after bdgLoadBlockDefinitions.
        if (bdgCallIdx < cnt) {
            for (size_t i = bdgCallIdx + 1u; i < cnt; ++i) {
                if (auto const br = decBBl(ins[i], ibdVa + i * 4u); br && br->isBl) {
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    bool const hasW2Zero = i > 0u && decMovWWzr(ins[i - 1u]) == 2u;
                    bool const hasNode28 = i >= 2u
                        && ((decLdrXUimm(ins[i - 2u]) && decLdrXUimm(ins[i - 2u])->rt == 1u
                             && decLdrXUimm(ins[i - 2u])->off == 0x28)
                            || (i >= 3u && decLdrXUimm(ins[i - 3u]) && decLdrXUimm(ins[i - 3u])->rt == 1u
                                && decLdrXUimm(ins[i - 3u])->off == 0x28));
                    if (hasW2Zero && hasNode28) {
                        // Inlined loop (10.4–30.5).
                        out.bdgRegisterDataDrivenOneVa = tgt;
                        for (size_t k = bdgCallIdx + 1u; k < i; ++k) {
                            if (auto const ld = decLdrXUimm(ins[k]);
                                ld && ld->off >= 0x20 && ld->off <= 0x60 && ld->off != out.levelBlockDefinitionsOff) {
                                // Head load immediately follows reloading levelBlockDefinitionsOff.
                                if (ld->off == 0x38) {
                                    out.bdgBlockDefsListHeadOff = ld->off;
                                    break;
                                }
                            }
                        }
                        break;
                    }
                    // Outlined bdgRegAll helper (40.5–66.1): small loop over [x0, #headOff] calling regDD(bdg, def, false).
                    auto const [hsz, hins, hcnt] = img.getFuncInsns(tgt, 40u);
                    if (hins && hsz > 0u && hsz <= 0x80u) {
                        int32_t headOff   = -1;
                        uintptr_t regOne  = 0;
                        bool sawNode28    = false;
                        for (size_t j = 0; j < hcnt; ++j) {
                            if (auto const ld = decLdrXUimm(hins[j])) {
                                if (ld->rn == 0u && ld->off >= 0x20 && ld->off <= 0x60 && headOff < 0)
                                    headOff = ld->off;
                                if (ld->rt == 1u && ld->off == 0x28) sawNode28 = true;
                            }
                            if (sawNode28 && j > 0u && decMovWWzr(hins[j - 1u]) == 2u) {
                                if (auto const sub = decBBl(hins[j], tgt + j * 4u); sub && sub->isBl) {
                                    regOne = img.resolveVeneer(sub->target);
                                    break;
                                }
                            }
                        }
                        if (headOff >= 0 && regOne != 0) {
                            out.bdgBlockDefsListHeadOff    = headOff;
                            out.bdgRegisterDataDrivenOneVa = regOne;
                            break;
                        }
                    }
                }
            }
        }

        if (out.bdgRegisterDataDrivenOneVa != 0) {
            out.blockDefNameOff = extractBlockDefNameOff(out.bdgRegisterDataDrivenOneVa);
        }
    }

    // 5. Level::initFromDefs -> bdgInitFromDefOneVa (and backfill bdgBlockDefsListHeadOff).
    if (out.levelInitFromDefsVa != 0) {
        auto const [sz, ins, cnt] = img.getFuncInsns(out.levelInitFromDefsVa, 24u);
        (void)sz;
        uintptr_t initAllVa = 0;
        if (ins) {
            bool sawBdgLoad = false;
            for (size_t i = 0; i < cnt; ++i) {
                if (auto const ld = decLdrXUimm(ins[i]);
                    ld && ld->rn == 0u && ld->off == out.levelBlockDefinitionsOff) {
                    sawBdgLoad = true;
                }
                if (sawBdgLoad) {
                    if (auto const br = decBBl(ins[i], out.levelInitFromDefsVa + i * 4u)) {
                        initAllVa = img.resolveVeneer(br->target);
                        break;
                    }
                }
            }
        }
        if (initAllVa != 0) {
            auto const [asz, ains, acnt] = img.getFuncInsns(initAllVa, 40u);
            if (ains && asz <= 0x80u) {
                uintptr_t foundOne = 0;
                for (size_t j = 0; j < acnt; ++j) {
                    if (auto const ld = decLdrXUimm(ains[j]);
                        out.bdgBlockDefsListHeadOff < 0 && ld && ld->rn == 0u && ld->off >= 0x20 && ld->off <= 0x60) {
                        out.bdgBlockDefsListHeadOff = ld->off;
                    }
                    if (auto const br = decBBl(ains[j], initAllVa + j * 4u); br && br->isBl) {
                        foundOne = img.resolveVeneer(br->target);
                        break;
                    }
                }
                out.bdgInitFromDefOneVa = foundOne != 0 ? foundOne : initAllVa;
            } else {
                out.bdgInitFromDefOneVa = initAllVa;
            }
        }
    }

    // 6. btrLookupByNameVa (unique common BTR-neighborhood callee of bdgRegDD & bdgInitFromDefOne)
    //    and btrLookupReturnsSret (whether real entry saves ARM64 sret register x8).
    if (out.btrForEachBlockTypeVa != 0 && out.bdgRegisterDataDrivenOneVa != 0 && out.bdgInitFromDefOneVa != 0) {
        auto const unwrapTailThunk = [&](uintptr_t entry) -> uintptr_t {
            auto const [tsz, tins, tcnt] = img.getFuncInsns(entry, 8u);
            if (!tins || tsz == 0u || tsz > 0x20u || tcnt < 2u) return entry;
            for (size_t i = 0; i + 1u < tcnt; ++i) {
                auto const zr = decMovWWzr(tins[i]);
                if (!zr || *zr < 2u || *zr > 4u) return entry;
            }
            if (auto const tail = decBBl(tins[tcnt - 1u], entry + (tcnt - 1u) * 4u); tail && !tail->isBl) {
                uintptr_t const tgt = img.resolveVeneer(tail->target);
                if (img.isText(tgt)) return tgt;
            }
            return entry;
        };
        auto const collectBtrCallees = [&](uintptr_t fn) {
            std::set<uintptr_t> s;
            auto const [sz, ins, cnt] = img.getFuncInsns(fn, 400u);
            (void)sz;
            if (!ins) return s;
            uintptr_t const lo = out.btrForEachBlockTypeVa > 0x4000u ? out.btrForEachBlockTypeVa - 0x4000u : 0u;
            uintptr_t const hi = out.btrForEachBlockTypeVa + 0x8000u;
            for (size_t i = 0; i < cnt; ++i) {
                if (auto const br = decBBl(ins[i], fn + i * 4u); br && br->isBl) {
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (tgt >= lo && tgt < hi && readAdrpAddRetTarget(tgt) == 0) s.insert(tgt);
                }
            }
            return s;
        };
        auto const c1 = collectBtrCallees(out.bdgRegisterDataDrivenOneVa);
        auto const c2 = collectBtrCallees(out.bdgInitFromDefOneVa);
        std::vector<uintptr_t> common;
        for (auto va : c1) {
            if (c2.count(va)) common.push_back(va);
        }
        if (common.empty()) {
            std::map<uintptr_t, uintptr_t> canon1;
            for (auto va : c1) canon1.emplace(unwrapTailThunk(va), va);
            for (auto va : c2) {
                auto const key = unwrapTailThunk(va);
                if (canon1.count(key)) common.push_back(key);
            }
            std::sort(common.begin(), common.end());
            common.erase(std::unique(common.begin(), common.end()), common.end());
        }
        if (common.size() == 1u) {
            // Unwrap trivial thunk `mov w2..w4, wzr; b real` (1.26.50.4–1.26.52.3).
            uintptr_t const realEntry = unwrapTailThunk(common.front());
            out.btrLookupByNameVa     = realEntry;
            auto const [rsz, rins, rcnt] = img.getFuncInsns(realEntry, 28u);
            (void)rsz;
            if (rins) {
                for (size_t i = 0; i < rcnt; ++i) {
                    if (auto const mv = decMovXReg(rins[i]); mv && mv->src == 8u && mv->dst != 31u) {
                        out.btrLookupReturnsSret = true;
                        break;
                    }
                    if (auto const br = decBBl(rins[i], realEntry + i * 4u); br && br->isBl) break;
                }
            }
        }
    }

    // 7. btrFinalizeStorageVa & BlockType::finalize -> blockTypeCreatePermsVa & blockTypePermsOff.
    uintptr_t blockTypeFinalizeVa = 0;
    if (out.btrForEachBlockTypeVa != 0) {
        uintptr_t const scanStart = out.btrForEachBlockTypeVa > 0x4000u ? out.btrForEachBlockTypeVa - 0x4000u : 0u;
        size_t const    scanCount = static_cast<size_t>((out.btrForEachBlockTypeVa - scanStart) / 4u);
        auto const [code, n]      = img.getInsns(scanStart, scanCount);
        if (code && n > 8u) {
            std::vector<std::pair<uintptr_t, uintptr_t>> hits;
            for (size_t i = 0; i + 8u < n; ++i) {
                auto const ld = decLdrXPost8(code[i]);
                if (!ld) continue;
                auto const [rt, rn] = *ld;
                if (!decCmpXReg(code[i + 1u], rt, rn)) continue;
                for (size_t k = 2u; k <= 16u && i + k + 4u < n; ++k) {
                    auto const vld = decLdrXUimm(code[i + k]);
                    if (!vld || vld->rn != rt || vld->off != 0x48) continue;
                    auto const cbz1 = decCbzX(code[i + k + 1u], scanStart + (i + k + 1u) * 4u);
                    if (!cbz1 || cbz1->reg != vld->rt) continue;
                    uintptr_t callee = 0;
                    if (auto const br = decBBl(code[i + k + 2u], scanStart + (i + k + 2u) * 4u); br && br->isBl) {
                        callee = img.resolveVeneer(br->target);
                    } else if (auto const deref = decLdrXUimm(code[i + k + 2u]);
                               deref && deref->rn == vld->rt && deref->off == 0) {
                        auto const cbz2 = decCbzX(code[i + k + 3u], scanStart + (i + k + 3u) * 4u);
                        auto const br2  = decBBl(code[i + k + 4u], scanStart + (i + k + 4u) * 4u);
                        if (cbz2 && cbz2->reg == deref->rt && br2 && br2->isBl) {
                            callee = img.resolveVeneer(br2->target);
                        }
                    }
                    if (callee != 0) {
                        auto const [fs, fe] = img.funcBounds(scanStart + i * 4u);
                        (void)fe;
                        if (fs != 0 && img.isText(fs)) hits.emplace_back(fs, callee);
                        break;
                    }
                }
            }
            if (hits.size() == 1u) {
                out.btrFinalizeStorageVa = hits.front().first;
                blockTypeFinalizeVa      = hits.front().second;
                out.blockTypeFinalizeVa  = blockTypeFinalizeVa;
            }
        }
    }

    if (blockTypeFinalizeVa != 0) {
        uintptr_t const scanStart = blockTypeFinalizeVa > 0x20000u ? blockTypeFinalizeVa - 0x20000u : 0u;
        size_t const    scanCount = static_cast<size_t>((blockTypeFinalizeVa - scanStart) / 4u);
        auto const [code, n]      = img.getInsns(scanStart, scanCount);
        if (code && n > 20u) {
            std::vector<uintptr_t> hits;
            for (size_t i = 0; i + 18u < n; ++i) {
                if (!decCmpWImm(code[i], 0x11u) || !isCondBr(code[i + 1u], 3u /* lo */)) continue;
                bool hasMov16 = false;
                for (size_t k = 2u; k < 18u; ++k) {
                    if ((code[i + k] & 0xFFFFFFE0u) == 0x52800200u) { // mov w?, #0x10
                        hasMov16 = true;
                        break;
                    }
                }
                if (hasMov16) hits.push_back(scanStart + i * 4u);
            }
            if (hits.size() == 1u) {
                uintptr_t const site = hits.front();
                auto const [fs, fe]  = img.funcBounds(site);
                (void)fe;
                if (fs != 0 && img.isText(fs)) out.blockTypeCreatePermsVa = fs;
                uintptr_t const brPc        = site + 4u;
                uint32_t const  brInsn      = code[static_cast<size_t>((brPc - scanStart) / 4u)];
                int64_t const   disp        = signExt((brInsn >> 5) & 0x7FFFFu, 19) * 4;
                uintptr_t const afterBranch = static_cast<uintptr_t>(static_cast<int64_t>(brPc) + disp);
                if (img.isText(afterBranch)) {
                    auto const [pins, pcnt] = img.getInsns(afterBranch, 32u);
                    if (pins) {
                        std::set<int32_t> x19Offs;
                        for (size_t j = 0; j < pcnt; ++j) {
                            if (auto const ldp = decLdpXSigned(pins[j]);
                                ldp && ldp->rn == 19u && ldp->off >= 0x180 && ldp->off <= 0x280) {
                                x19Offs.insert(ldp->off);
                                x19Offs.insert(ldp->off + 8);
                            } else if (auto const ld = decLdrXUimm(pins[j]);
                                       ld && ld->rn == 19u && ld->off >= 0x180 && ld->off <= 0x280) {
                                x19Offs.insert(ld->off);
                            }
                        }
                        std::vector<int32_t> triplets;
                        for (int32_t off : x19Offs) {
                            if (off <= 0x270 && x19Offs.count(off + 8) && x19Offs.count(off + 16)) {
                                triplets.push_back(off);
                            }
                        }
                        if (triplets.size() == 1u) out.blockTypePermsOff = triplets.front();
                    }
                }
            }
        }
    }

    // 8. BlockPalette rebuild anchors (initFromDefs / cacheCompData are optional on 10.4–30.5).
    if (out.btrForEachBlockTypeVa != 0) {
        auto const feCallersMap = img.findBranchCallersBatch({out.btrForEachBlockTypeVa});
        auto const feIt         = feCallersMap.find(out.btrForEachBlockTypeVa);
        std::vector<uintptr_t> smallCallers;
        if (feIt != feCallersMap.end()) {
            for (auto const& hit : feIt->second) {
                if (!hit.isBl) continue;
                auto const [s, e] = img.funcBounds(hit.pc);
                if (s != 0 && e > s && (e - s) <= 0x80u) smallCallers.push_back(s);
            }
        }
        std::sort(smallCallers.begin(), smallCallers.end());
        smallCallers.erase(std::unique(smallCallers.begin(), smallCallers.end()), smallCallers.end());
        if (smallCallers.size() == 1u) {
            out.blockPaletteInitFromDefsVa = smallCallers.front();
            auto const [s, e]              = img.funcBounds(out.blockPaletteInitFromDefsVa);
            (void)s;
            if (e != 0 && img.isText(e) && img.funcSize(e) <= 0x60u) {
                auto const [csize, cins, ccnt] = img.getFuncInsns(e, 24u);
                (void)csize;
                if (cins) {
                    int32_t   vecOff = -1;
                    uintptr_t cacheFn = 0;
                    for (size_t j = 0; j < ccnt; ++j) {
                        if (auto const ldp = decLdpXSigned(cins[j]);
                            vecOff < 0 && ldp && ldp->rn == 0u && ldp->off >= 0x20 && ldp->off <= 0x90) {
                            vecOff = ldp->off;
                        }
                        if (auto const br = decBBl(cins[j], e + j * 4u); br && br->isBl) {
                            cacheFn = img.resolveVeneer(br->target);
                            break;
                        }
                    }
                    if (vecOff >= 0 && cacheFn != 0) {
                        out.blockPaletteCacheCompDataVa  = e;
                        out.blockPaletteFromRuntimeIdOff = vecOff;
                        out.blockCacheCompDataVa         = cacheFn;
                    }
                }
            }
        }
    }
    if (out.blockPaletteFromRuntimeIdOff < 0 && out.blockPaletteSeqVecOff >= 0) {
        out.blockPaletteFromRuntimeIdOff = out.blockPaletteSeqVecOff;
    }

    auto const eraseCallerSaved = [](auto& container) {
        for (uint8_t r = 0u; r <= 18u; ++r) container.erase(r);
    };
    auto const eraseCallerSavedF = [](std::set<uint8_t>& container) {
        for (uint8_t r = 0u; r <= 7u; ++r) container.erase(r);
        for (uint8_t r = 16u; r < 32u; ++r) container.erase(r);
    };
    auto const decLdpXPost = [](uint32_t w) -> std::optional<std::pair<uint8_t, int32_t>> {
        if ((w & 0xFFC00000u) != 0xA8C00000u) return std::nullopt;
        int32_t const imm = static_cast<int32_t>(signExt((w >> 15) & 0x7Fu, 7) * 8);
        return std::pair{static_cast<uint8_t>((w >> 5) & 31u), imm};
    };
    auto const decLdrXPost = [](uint32_t w) -> std::optional<MemOp> {
        if ((w & 0xFFE00C00u) != 0xF8400400u) return std::nullopt;
        return MemOp{
            static_cast<uint8_t>(w & 31u),
            static_cast<uint8_t>((w >> 5) & 31u),
            static_cast<int32_t>(signExt((w >> 12) & 0x1FFu, 9)),
        };
    };
    auto const decLdrXPre = [](uint32_t w) -> std::optional<MemOp> {
        if ((w & 0xFFE00C00u) != 0xF8400C00u) return std::nullopt;
        return MemOp{
            static_cast<uint8_t>(w & 31u),
            static_cast<uint8_t>((w >> 5) & 31u),
            static_cast<int32_t>(signExt((w >> 12) & 0x1FFu, 9)),
        };
    };
    auto const decLdrHUimm = [](uint32_t w) -> std::optional<MemOp> {
        if ((w & 0xFFC00000u) != 0x79400000u) return std::nullopt;
        return MemOp{
            static_cast<uint8_t>(w & 31u),
            static_cast<uint8_t>((w >> 5) & 31u),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 2u),
        };
    };
    auto const isCondTestBr = [](uint32_t w) -> bool {
        return ((w & 0x7E000000u) == 0x36000000u) || ((w & 0x7E000000u) == 0x34000000u);
    };
    auto const decAnd1OrUbfx = [](uint32_t w) -> std::optional<RegPair> {
        if ((w & 0xFFFFFC00u) == 0x12000000u || (w & 0xFFFFFC00u) == 0x53000000u
            || (w & 0xFFFFFC00u) == 0x53001C00u) {
            return RegPair{static_cast<uint8_t>(w & 31u), static_cast<uint8_t>((w >> 5) & 31u)};
        }
        return std::nullopt;
    };
    auto const decFmovSS = [](uint32_t w) -> std::optional<RegPair> {
        if ((w & 0xFFFFFC00u) == 0x1E204000u) {
            return RegPair{static_cast<uint8_t>(w & 31u), static_cast<uint8_t>((w >> 5) & 31u)};
        }
        return std::nullopt;
    };

    // 9. blockDefBaseComponentsOff from bdgInitFromDefOneVa:
    //    std::vector<std::shared_ptr<BlockComponentDescription>> (stride 0x10) on def (x1 / saved defReg).
    if (out.bdgInitFromDefOneVa != 0) {
        auto const [sz, ins, cnt] = img.getFuncInsns(out.bdgInitFromDefOneVa, 400u);
        (void)sz;
        if (ins && cnt > 8u) {
            struct VecCand {
                size_t  idx;
                uint8_t beginReg;
                uint8_t endReg;
                int32_t off;
                bool    fromDef;
            };
            std::set<uint8_t>                  defRegs{1u};
            std::unordered_map<uint8_t, int32_t> defPlusOff;
            std::vector<VecCand>               cands;
            struct RecentLoad {
                size_t  idx;
                uint8_t rn;
                uint8_t rt;
                int32_t off;
                bool    fromDef;
            };
            std::vector<RecentLoad> recentLoads;

            for (size_t i = 0; i < cnt; ++i) {
                uint32_t const w = ins[i];
                if (auto const ldp = decLdpXSigned(w); ldp && ldp->rn != 31u && ldp->off >= 0x10 && ldp->off <= 0x200
                    && (ldp->off % 8) == 0 && defRegs.count(ldp->rn)) {
                    cands.push_back({i, ldp->rt1, ldp->rt2, ldp->off, true});
                } else if (auto const ldp0 = decLdpXSigned(w); ldp0 && ldp0->off == 0 && defPlusOff.count(ldp0->rn)) {
                    int32_t const baseOff = defPlusOff[ldp0->rn];
                    if (baseOff >= 0x10 && baseOff <= 0x200 && (baseOff % 8) == 0) {
                        cands.push_back({i, ldp0->rt1, ldp0->rt2, baseOff, true});
                    }
                } else if (auto const ld = decLdrXUimm(w);
                           ld && ld->rn != 31u && ld->off >= 0x10 && ld->off <= 0x208 && (ld->off % 8) == 0
                           && defRegs.count(ld->rn)) {
                    for (auto it = recentLoads.rbegin(); it != recentLoads.rend(); ++it) {
                        if (i - it->idx > 8u) break;
                        if (it->rn != ld->rn) continue;
                        if (ld->off == it->off + 8) {
                            cands.push_back({i, it->rt, ld->rt, it->off, true});
                            break;
                        }
                        if (it->off == ld->off + 8) {
                            cands.push_back({i, ld->rt, it->rt, ld->off, true});
                            break;
                        }
                    }
                    recentLoads.push_back({i, ld->rn, ld->rt, ld->off, true});
                }

                if (decBrBlr(w) || arm64decode::isBl(w)) {
                    eraseCallerSaved(defRegs);
                    eraseCallerSaved(defPlusOff);
                } else if (auto const mv = decMovXReg(w)) {
                    if (defRegs.count(mv->src)) defRegs.insert(mv->dst);
                    else defRegs.erase(mv->dst);
                    if (defPlusOff.count(mv->src)) defPlusOff[mv->dst] = defPlusOff[mv->src];
                    else defPlusOff.erase(mv->dst);
                } else if (auto const ad = decAddXUimm(w)) {
                    bool const rnIsDef = defRegs.count(ad->rn) != 0u;
                    defRegs.erase(ad->rd);
                    if (rnIsDef && ad->imm >= 0x10 && ad->imm <= 0x200 && (ad->imm % 8) == 0) {
                        defPlusOff[ad->rd] = ad->imm;
                    } else {
                        defPlusOff.erase(ad->rd);
                    }
                } else if (auto const ldp = decLdpXSigned(w)) {
                    defRegs.erase(ldp->rt1);
                    defRegs.erase(ldp->rt2);
                    defPlusOff.erase(ldp->rt1);
                    defPlusOff.erase(ldp->rt2);
                } else if (auto const ld = decLdrXUimm(w)) {
                    defRegs.erase(ld->rt);
                    defPlusOff.erase(ld->rt);
                } else if (auto const ld = decLdrWUimm(w)) {
                    defRegs.erase(ld->rt);
                    defPlusOff.erase(ld->rt);
                } else if (auto const sub = decSubXUimm(w)) {
                    defRegs.erase(sub->rd);
                    defPlusOff.erase(sub->rd);
                } else if (auto const mz = decMovzW(w)) {
                    defRegs.erase(mz->rd);
                    defPlusOff.erase(mz->rd);
                } else if (auto const ap = decAdrp(w, out.bdgInitFromDefOneVa + i * 4u)) {
                    defRegs.erase(ap->rd);
                    defPlusOff.erase(ap->rd);
                }
            }

            int32_t bestOff      = -1;
            int     bestScore    = -1;
            size_t  bestIdx      = cnt;
            for (auto const& c : cands) {
                std::set<uint8_t> curRegs{c.beginReg};
                bool              hasCmpWithEnd = false;
                bool              hasShift4     = false;
                int32_t           stride        = -1;
                size_t const      scanEnd       = std::min(cnt, c.idx + 96u);
                for (size_t k = c.idx + 1u; k < scanEnd; ++k) {
                    uint32_t const w = ins[k];
                    if (decCmpXReg(w, c.beginReg, c.endReg) || decCmpXReg(w, c.endReg, c.beginReg)) {
                        hasCmpWithEnd = true;
                    }
                    for (uint8_t r : curRegs) {
                        if (decCmpXReg(w, r, c.endReg) || decCmpXReg(w, c.endReg, r)) {
                            hasCmpWithEnd = true;
                            break;
                        }
                    }
                    if ((w & 0xFFE0FC00u) == 0xCB000000u) { // sub xd, xn, xm
                        auto const rn = static_cast<uint8_t>((w >> 5) & 31u);
                        auto const rm = static_cast<uint8_t>((w >> 16) & 31u);
                        auto const rd = static_cast<uint8_t>(w & 31u);
                        if (rn == c.endReg && rm == c.beginReg) {
                            hasCmpWithEnd = true;
                            if (k + 1u < scanEnd
                                && ((ins[k + 1u] & 0xFFFFFC00u) == 0xD344FC00u
                                    || (ins[k + 1u] & 0xFFFFFC00u) == 0x9344FC00u)
                                && ((ins[k + 1u] >> 5) & 31u) == rd) {
                                hasShift4 = true;
                            }
                        }
                    }
                    if (auto const ldp = decLdpXPost(w); ldp && curRegs.count(ldp->first) && ldp->second >= 8
                        && ldp->second <= 0x100) {
                        stride = ldp->second;
                        break;
                    }
                    if (auto const ld = decLdrXPost(w); ld && curRegs.count(ld->rn) && ld->off >= 8
                        && ld->off <= 0x100) {
                        stride = ld->off;
                        break;
                    }
                    if (auto const ld = decLdrXPre(w); ld && curRegs.count(ld->rn) && ld->off >= 8
                        && ld->off <= 0x100) {
                        stride = ld->off;
                        break;
                    }
                    if (auto const ad = decAddXUimm(w);
                        ad && curRegs.count(ad->rn) && ad->imm >= 8 && ad->imm <= 0x100 && (ad->imm % 8) == 0) {
                        if (ad->rd == ad->rn && ad->rd >= 19u && ad->rd <= 28u) {
                            stride = ad->imm;
                            break;
                        }
                        for (size_t m = k + 1u; m < scanEnd && m <= k + 6u; ++m) {
                            if (decCmpXReg(ins[m], ad->rd, c.endReg) || decCmpXReg(ins[m], c.endReg, ad->rd)) {
                                stride        = ad->imm;
                                hasCmpWithEnd = true;
                                break;
                            }
                        }
                        if (stride >= 0) break;
                    }
                    if (decBrBlr(w) || arm64decode::isBl(w)) {
                        eraseCallerSaved(curRegs);
                    } else if (auto const mv = decMovXReg(w)) {
                        if (mv->dst >= 19u && mv->dst <= 28u && curRegs.count(mv->src)) curRegs.insert(mv->dst);
                        else curRegs.erase(mv->dst);
                    } else if (auto const ldp = decLdpXSigned(w)) {
                        curRegs.erase(ldp->rt1);
                        curRegs.erase(ldp->rt2);
                    } else if (auto const ld = decLdrXUimm(w)) {
                        curRegs.erase(ld->rt);
                    } else if (auto const ad = decAddXUimm(w)) {
                        curRegs.erase(ad->rd);
                    } else if (auto const sub = decSubXUimm(w)) {
                        curRegs.erase(sub->rd);
                    } else if (auto const mz = decMovzW(w)) {
                        curRegs.erase(mz->rd);
                    }
                }
                if (stride != 0x10 && !hasShift4) continue;
                int const score = (c.fromDef ? 4 : 0) + (hasCmpWithEnd ? 2 : 0) + (stride == 0x10 ? 2 : 1);
                if (score > bestScore || (score == bestScore && c.idx < bestIdx)) {
                    bestScore = score;
                    bestIdx   = c.idx;
                    bestOff   = c.off;
                }
            }
            if (bestOff >= 0) out.blockDefBaseComponentsOff = bestOff;
        }
    }

    // 10. blockTypeComponentsOff, blockComponentsOff, bcsAllowModifyingOff from blockTypeFinalizeVa.
    int32_t inlineBtClearOff  = -1;
    int32_t inlineBlkClearOff = -1;
    if (out.blockTypeFinalizeVa != 0) {
        auto const matchClearFlagHelper = [&](uintptr_t fn) -> int32_t {
            if (!img.isText(fn)) return -1;
            auto const [hsz, hins, hcnt] = img.getFuncInsns(fn, 4u);
            if (!hins || hsz != 8u || hcnt != 2u || hins[1] != kInsnRet) return -1;
            auto const st = decStrbUimm(hins[0]);
            if (st && st->rt == 31u && st->rn == 0u && st->off >= 0x10 && st->off <= 0x100) return st->off;
            return -1;
        };
        auto const scanFinalizeFunc = [&](uintptr_t fn, bool isBlockType, bool allowRecurse) {
            auto const [sz, ins, cnt] = img.getFuncInsns(fn, isBlockType ? 160u : 48u);
            (void)sz;
            if (!ins || cnt == 0u) return;
            std::set<uint8_t>                    selfRegs{0u};
            std::unordered_map<uint8_t, int32_t> selfPlusOff;
            std::set<uint8_t>                    permCurRegs;
            std::set<uint8_t>                              blkRegs;
            std::unordered_map<uint8_t, int32_t>           blkPlusOff;
            std::unordered_map<uintptr_t, std::pair<uint8_t, int32_t>> pendingStrbWzr;

            auto const recordClear = [&](bool forBlk, int32_t compOff, int32_t flagOff) {
                if (flagOff >= 0 && out.bcsAllowModifyingOff < 0) out.bcsAllowModifyingOff = flagOff;
                if (compOff < 0 || compOff > 0x80 || (compOff % 8) != 0) return;
                if (forBlk) {
                    if (out.blockComponentsOff < 0) out.blockComponentsOff = compOff;
                } else {
                    if (out.blockTypeComponentsOff < 0) out.blockTypeComponentsOff = compOff;
                }
            };
            auto const recordInlineClear = [&](bool forBlk, int32_t combinedOff) {
                if (forBlk) {
                    if (inlineBlkClearOff < 0 && combinedOff >= 0x10 && combinedOff <= 0x140) {
                        inlineBlkClearOff = combinedOff;
                    }
                } else {
                    if (inlineBtClearOff < 0 && combinedOff >= 0x20 && combinedOff <= 0x140) {
                        inlineBtClearOff = combinedOff;
                    }
                }
            };

            for (size_t i = 0; i < cnt; ++i) {
                uint32_t const w = ins[i];
                if (auto const st = decStrbUimm(w); st && st->rt == 31u && st->off >= 0x10 && st->off <= 0x140) {
                    if (blkPlusOff.count(st->rn)) {
                        recordClear(true, blkPlusOff[st->rn], st->off);
                    } else if (selfPlusOff.count(st->rn)) {
                        recordClear(!isBlockType, selfPlusOff[st->rn], st->off);
                    } else if (blkRegs.count(st->rn)) {
                        recordInlineClear(true, st->off);
                    } else if (selfRegs.count(st->rn)) {
                        recordInlineClear(!isBlockType, st->off);
                    } else if (isBlockType) {
                        pendingStrbWzr[fn + i * 4u] = {st->rn, st->off};
                    }
                }
                if (auto const br = decBBl(w, fn + i * 4u)) {
                    if (isBlockType && !br->isBl && br->target <= fn + i * 4u) {
                        if (auto const pit = pendingStrbWzr.find(br->target); pit != pendingStrbWzr.end()) {
                            auto const [prn, poff] = pit->second;
                            if (blkPlusOff.count(prn)) recordClear(true, blkPlusOff[prn], poff);
                            else if (blkRegs.count(prn)) recordInlineClear(true, poff);
                        }
                    }
                    uintptr_t const tgt     = img.resolveVeneer(br->target);
                    int32_t const   flagOff = matchClearFlagHelper(tgt);
                    if (flagOff >= 0) {
                        if (blkPlusOff.count(0u)) {
                            recordClear(true, blkPlusOff[0u], flagOff);
                        } else if (selfPlusOff.count(0u)) {
                            recordClear(!isBlockType, selfPlusOff[0u], flagOff);
                        } else if (blkRegs.count(0u)) {
                            recordClear(true, 0, flagOff);
                        }
                    } else if (allowRecurse && isBlockType && img.isText(tgt)) {
                        if (blkRegs.count(0u) && out.blockComponentsOff < 0) {
                            auto const [csz, cins, ccnt] = img.getFuncInsns(tgt, 96u);
                            (void)csz;
                            if (cins && ccnt > 0u) {
                                std::set<uint8_t>                    pSelf{0u};
                                std::unordered_map<uint8_t, int32_t> pPlus;
                                for (size_t j = 0; j < ccnt; ++j) {
                                    uint32_t const cw = cins[j];
                                    if (auto const st = decStrbUimm(cw);
                                        st && st->rt == 31u && st->off >= 0x10 && st->off <= 0x140) {
                                        if (pPlus.count(st->rn)) {
                                            recordClear(true, pPlus[st->rn], st->off);
                                        } else if (pSelf.count(st->rn)) {
                                            recordInlineClear(true, st->off);
                                        }
                                    }
                                    if (auto const cbr = decBBl(cw, tgt + j * 4u)) {
                                        int32_t const f2 = matchClearFlagHelper(img.resolveVeneer(cbr->target));
                                        if (f2 >= 0 && pPlus.count(0u)) recordClear(true, pPlus[0u], f2);
                                        if (cbr->isBl) {
                                            eraseCallerSaved(pSelf);
                                            eraseCallerSaved(pPlus);
                                        }
                                    } else if (auto const ad = decAddXUimm(cw)) {
                                        if (pSelf.count(ad->rn) && ad->imm >= 0 && ad->imm <= 0x80
                                            && (ad->imm % 8) == 0) {
                                            pPlus[ad->rd] = ad->imm;
                                        } else {
                                            pPlus.erase(ad->rd);
                                        }
                                        pSelf.erase(ad->rd);
                                    } else if (auto const mv = decMovXReg(cw)) {
                                        if (pSelf.count(mv->src)) pSelf.insert(mv->dst);
                                        else pSelf.erase(mv->dst);
                                        if (pPlus.count(mv->src)) pPlus[mv->dst] = pPlus[mv->src];
                                        else pPlus.erase(mv->dst);
                                    } else if (auto const ld = decLdrXUimm(cw)) {
                                        pSelf.erase(ld->rt);
                                        pPlus.erase(ld->rt);
                                    } else if (auto const ldp = decLdpXSigned(cw)) {
                                        pSelf.erase(ldp->rt1);
                                        pSelf.erase(ldp->rt2);
                                        pPlus.erase(ldp->rt1);
                                        pPlus.erase(ldp->rt2);
                                    }
                                }
                            }
                        } else if (selfRegs.count(0u) && out.blockTypeComponentsOff < 0 && inlineBtClearOff < 0) {
                            auto const [csz, cins, ccnt] = img.getFuncInsns(tgt, 48u);
                            (void)csz;
                            if (cins && ccnt > 0u) {
                                std::set<uint8_t>                    hSelf{0u};
                                std::unordered_map<uint8_t, int32_t> hPlus;
                                for (size_t j = 0; j < ccnt; ++j) {
                                    uint32_t const cw = cins[j];
                                    if (auto const cbr = decBBl(cw, tgt + j * 4u)) {
                                        int32_t const f2 = matchClearFlagHelper(img.resolveVeneer(cbr->target));
                                        if (f2 >= 0 && hPlus.count(0u)) {
                                            recordClear(false, hPlus[0u], f2);
                                            break;
                                        }
                                        if (cbr->isBl) {
                                            eraseCallerSaved(hSelf);
                                            eraseCallerSaved(hPlus);
                                        }
                                    } else if (auto const ad = decAddXUimm(cw)) {
                                        if (hSelf.count(ad->rn) && ad->imm >= 0x08 && ad->imm <= 0x80
                                            && (ad->imm % 8) == 0) {
                                            hPlus[ad->rd] = ad->imm;
                                        } else {
                                            hPlus.erase(ad->rd);
                                        }
                                        hSelf.erase(ad->rd);
                                    } else if (auto const mv = decMovXReg(cw)) {
                                        if (hSelf.count(mv->src)) hSelf.insert(mv->dst);
                                        else hSelf.erase(mv->dst);
                                        if (hPlus.count(mv->src)) hPlus[mv->dst] = hPlus[mv->src];
                                        else hPlus.erase(mv->dst);
                                    } else if (auto const ld = decLdrXUimm(cw)) {
                                        hSelf.erase(ld->rt);
                                        hPlus.erase(ld->rt);
                                    } else if (auto const ldp = decLdpXSigned(cw)) {
                                        hSelf.erase(ldp->rt1);
                                        hSelf.erase(ldp->rt2);
                                        hPlus.erase(ldp->rt1);
                                        hPlus.erase(ldp->rt2);
                                    }
                                }
                            }
                        }
                    }
                    if (br->isBl) {
                        eraseCallerSaved(selfRegs);
                        eraseCallerSaved(selfPlusOff);
                        eraseCallerSaved(permCurRegs);
                        eraseCallerSaved(blkRegs);
                        eraseCallerSaved(blkPlusOff);
                    }
                    continue;
                }
                if (decBrBlr(w)) {
                    eraseCallerSaved(selfRegs);
                    eraseCallerSaved(selfPlusOff);
                    eraseCallerSaved(permCurRegs);
                    eraseCallerSaved(blkRegs);
                    eraseCallerSaved(blkPlusOff);
                    continue;
                }
                if (isBlockType) {
                    if (auto const ldp = decLdpXSigned(w); ldp && selfRegs.count(ldp->rn)) {
                        bool const isPerms = out.blockTypePermsOff >= 0
                            ? (ldp->off == out.blockTypePermsOff)
                            : (ldp->off >= 0x180 && ldp->off <= 0x280);
                        selfRegs.erase(ldp->rt1);
                        selfRegs.erase(ldp->rt2);
                        selfPlusOff.erase(ldp->rt1);
                        selfPlusOff.erase(ldp->rt2);
                        blkRegs.erase(ldp->rt1);
                        blkRegs.erase(ldp->rt2);
                        blkPlusOff.erase(ldp->rt1);
                        blkPlusOff.erase(ldp->rt2);
                        permCurRegs.erase(ldp->rt2);
                        if (isPerms) permCurRegs.insert(ldp->rt1);
                        else permCurRegs.erase(ldp->rt1);
                        continue;
                    }
                    if (auto const ld = decLdrXUimm(w); ld && selfRegs.count(ld->rn)) {
                        bool const isPerms = out.blockTypePermsOff >= 0
                            ? (ld->off == out.blockTypePermsOff)
                            : (ld->off >= 0x180 && ld->off <= 0x280);
                        selfRegs.erase(ld->rt);
                        selfPlusOff.erase(ld->rt);
                        blkRegs.erase(ld->rt);
                        blkPlusOff.erase(ld->rt);
                        if (isPerms) permCurRegs.insert(ld->rt);
                        else permCurRegs.erase(ld->rt);
                        continue;
                    }
                    if (auto const pld = decLdrXPost8(w); pld && permCurRegs.count(pld->second)) {
                        auto const rt = pld->first;
                        selfRegs.erase(rt);
                        selfPlusOff.erase(rt);
                        blkPlusOff.erase(rt);
                        blkRegs.insert(rt);
                        continue;
                    }
                    if (auto const ld = decLdrXUimm(w); ld && ld->off == 0 && permCurRegs.count(ld->rn)) {
                        selfRegs.erase(ld->rt);
                        selfPlusOff.erase(ld->rt);
                        blkPlusOff.erase(ld->rt);
                        blkRegs.insert(ld->rt);
                        continue;
                    }
                }
                if (auto const ad = decAddXUimm(w)) {
                    uint8_t const rd         = ad->rd;
                    uint8_t const rn         = ad->rn;
                    bool const    ok         = ad->imm >= 0 && ad->imm <= 0x80 && (ad->imm % 8) == 0;
                    bool const    isPermStep = isBlockType && rd == rn && ad->imm == 8 && permCurRegs.count(rn);
                    if (ok && blkRegs.count(rn)) {
                        blkPlusOff[rd] = ad->imm;
                        selfPlusOff.erase(rd);
                    } else if (ok && selfRegs.count(rn)) {
                        selfPlusOff[rd] = ad->imm;
                        blkPlusOff.erase(rd);
                    } else {
                        blkPlusOff.erase(rd);
                        selfPlusOff.erase(rd);
                    }
                    selfRegs.erase(rd);
                    blkRegs.erase(rd);
                    if (!isPermStep) permCurRegs.erase(rd);
                } else if (auto const mv = decMovXReg(w)) {
                    if (selfRegs.count(mv->src)) selfRegs.insert(mv->dst);
                    else selfRegs.erase(mv->dst);
                    if (selfPlusOff.count(mv->src)) selfPlusOff[mv->dst] = selfPlusOff[mv->src];
                    else selfPlusOff.erase(mv->dst);
                    if (permCurRegs.count(mv->src)) permCurRegs.insert(mv->dst);
                    else permCurRegs.erase(mv->dst);
                    if (blkRegs.count(mv->src)) blkRegs.insert(mv->dst);
                    else blkRegs.erase(mv->dst);
                    if (blkPlusOff.count(mv->src)) blkPlusOff[mv->dst] = blkPlusOff[mv->src];
                    else blkPlusOff.erase(mv->dst);
                } else if (auto const ldp = decLdpXSigned(w)) {
                    for (uint8_t r : {ldp->rt1, ldp->rt2}) {
                        selfRegs.erase(r);
                        selfPlusOff.erase(r);
                        permCurRegs.erase(r);
                        blkRegs.erase(r);
                        blkPlusOff.erase(r);
                    }
                } else if (auto const ld = decLdrXUimm(w)) {
                    selfRegs.erase(ld->rt);
                    selfPlusOff.erase(ld->rt);
                    permCurRegs.erase(ld->rt);
                    blkRegs.erase(ld->rt);
                    blkPlusOff.erase(ld->rt);
                } else if (auto const ld = decLdrWUimm(w)) {
                    selfRegs.erase(ld->rt);
                    selfPlusOff.erase(ld->rt);
                    permCurRegs.erase(ld->rt);
                    blkRegs.erase(ld->rt);
                    blkPlusOff.erase(ld->rt);
                } else if (auto const sub = decSubXUimm(w)) {
                    selfRegs.erase(sub->rd);
                    selfPlusOff.erase(sub->rd);
                    permCurRegs.erase(sub->rd);
                    blkRegs.erase(sub->rd);
                    blkPlusOff.erase(sub->rd);
                } else if (auto const mz = decMovzW(w)) {
                    selfRegs.erase(mz->rd);
                    selfPlusOff.erase(mz->rd);
                    permCurRegs.erase(mz->rd);
                    blkRegs.erase(mz->rd);
                    blkPlusOff.erase(mz->rd);
                }
            }
        };
        scanFinalizeFunc(out.blockTypeFinalizeVa, true, true);
    }

    // 11. vtableBlockMatInstDesc, blockMatInstInitUsesCtx, bcsAllowReplacementOff (and backfill bcsAllowModifyingOff).
    auto const matVts = img.resolvePrimaryVtable("33BlockMaterialInstancesDescription");
    if (matVts.size() == 1u && matVts.front().slots.size() > 4u) {
        auto const& matVt          = matVts.front();
        out.vtableBlockMatInstDesc = matVt.vtable;

        uintptr_t const slot3            = img.resolveVeneer(matVt.slots[3]);
        auto const [s3sz, s3ins, s3cnt]  = img.getFuncInsns(slot3, 8u);
        (void)s3sz;
        if (s3ins && s3cnt >= 1u) {
            if (s3ins[0] == kInsnRet) {
                out.blockMatInstInitUsesCtx = false;
            } else {
                bool hasDerefX1 = false;
                bool hasTailBr  = false;
                for (size_t i = 0; i < s3cnt; ++i) {
                    uint32_t const w = s3ins[i];
                    if (w == kInsnRet) break;
                    if (auto const ld = decLdrXUimm(w); ld && ld->rt == 1u && ld->rn == 1u && ld->off == 0) {
                        hasDerefX1 = true;
                    }
                    if (auto const br = decBrBlr(w); br && !br->isBlr) hasTailBr = true;
                    if (auto const b = decBBl(w, slot3 + i * 4u); b && !b->isBl) hasTailBr = true;
                }
                if (hasDerefX1 && hasTailBr) out.blockMatInstInitUsesCtx = true;
            }
        }

        uintptr_t const slot4           = img.resolveVeneer(matVt.slots[4]);
        auto const [s4sz, s4ins, s4cnt] = img.getFuncInsns(slot4, 160u);
        (void)s4sz;
        if (s4ins && s4cnt > 0u) {
            std::set<uint8_t> bcsRegs{1u};
            std::set<int32_t> allBoolOffs;
            std::set<int32_t> testedBoolOffs;
            std::set<int32_t> ldrhOffs;
            for (size_t i = 0; i < s4cnt; ++i) {
                uint32_t const w = s4ins[i];
                if (auto const lb = decLdrbUimm(w);
                    lb && bcsRegs.count(lb->rn) && lb->off >= 0x10 && lb->off <= 0x100) {
                    allBoolOffs.insert(lb->off);
                    for (size_t m = i + 1u; m < s4cnt && m <= i + 3u; ++m) {
                        if (isCondTestBr(s4ins[m]) || decCmpWImm(s4ins[m], 0u) || decCmpWImm(s4ins[m], 1u)) {
                            testedBoolOffs.insert(lb->off);
                            break;
                        }
                    }
                } else if (auto const lh = decLdrHUimm(w);
                           lh && bcsRegs.count(lh->rn) && lh->off >= 0x10 && lh->off <= 0x100) {
                    ldrhOffs.insert(lh->off);
                }
                if (decBrBlr(w) || arm64decode::isBl(w)) {
                    eraseCallerSaved(bcsRegs);
                } else if (auto const mv = decMovXReg(w)) {
                    if (bcsRegs.count(mv->src)) bcsRegs.insert(mv->dst);
                    else bcsRegs.erase(mv->dst);
                } else if (auto const ldp = decLdpXSigned(w)) {
                    bcsRegs.erase(ldp->rt1);
                    bcsRegs.erase(ldp->rt2);
                } else if (auto const ld = decLdrXUimm(w)) {
                    bcsRegs.erase(ld->rt);
                } else if (auto const ld = decLdrWUimm(w)) {
                    bcsRegs.erase(ld->rt);
                } else if (auto const ad = decAddXUimm(w)) {
                    bcsRegs.erase(ad->rd);
                } else if (auto const sub = decSubXUimm(w)) {
                    bcsRegs.erase(sub->rd);
                } else if (auto const mz = decMovzW(w)) {
                    bcsRegs.erase(mz->rd);
                }
            }
            if (out.bcsAllowModifyingOff >= 0) {
                if (testedBoolOffs.count(out.bcsAllowModifyingOff + 1)
                    || allBoolOffs.count(out.bcsAllowModifyingOff + 1)
                    || ldrhOffs.count(out.bcsAllowModifyingOff)) {
                    out.bcsAllowReplacementOff = out.bcsAllowModifyingOff + 1;
                }
            } else {
                auto const findAdjPair = [](std::set<int32_t> const& offs) -> int32_t {
                    for (int32_t off : offs) {
                        if (offs.count(off + 1)) return off;
                    }
                    return -1;
                };
                int32_t modOff = findAdjPair(testedBoolOffs);
                if (modOff < 0) modOff = findAdjPair(allBoolOffs);
                if (modOff >= 0) {
                    out.bcsAllowModifyingOff   = modOff;
                    out.bcsAllowReplacementOff = modOff + 1;
                }
            }
        }
    }

    // Resolve any inline clears recorded in blockTypeFinalizeVa now that bcsAllowModifyingOff may be known.
    if (out.bcsAllowModifyingOff >= 0) {
        if (out.blockTypeComponentsOff < 0 && inlineBtClearOff > out.bcsAllowModifyingOff) {
            int32_t const diff = inlineBtClearOff - out.bcsAllowModifyingOff;
            if (diff >= 0 && diff <= 0x80 && (diff % 8) == 0) out.blockTypeComponentsOff = diff;
        }
        if (out.blockComponentsOff < 0 && inlineBlkClearOff >= out.bcsAllowModifyingOff) {
            int32_t const diff = inlineBlkClearOff - out.bcsAllowModifyingOff;
            if (diff >= 0 && diff <= 0x80 && (diff % 8) == 0) out.blockComponentsOff = diff;
        }
    }

    // 12. blockMatInstCtorVa: 9-arg single-texture ctor storing vtableBlockMatInstDesc,
    //     float s0 (0x48), bool w2 (0x4c), bool w4 (0x4e), and "*".
    if (out.vtableBlockMatInstDesc != 0) {
        auto const matRefsMap = img.findAdrpAddXrefsBatch({out.vtableBlockMatInstDesc}, 16u);
        auto const matIt      = matRefsMap.find(out.vtableBlockMatInstDesc);
        std::set<uintptr_t> ctorCands;
        if (matIt != matRefsMap.end()) {
            for (uintptr_t pc : matIt->second) {
                auto const [fs, fe] = img.funcBounds(pc);
                if (fs == 0 || fe <= fs || !img.isText(fs)) continue;
                size_t const fsz = static_cast<size_t>(fe - fs);
                if (fsz >= 0x180u && fsz <= 0x420u) ctorCands.insert(fs);
            }
        }
        uintptr_t bestFn    = 0;
        int       bestScore = -1;
        bool      bestTie   = false;
        for (uintptr_t fn : ctorCands) {
            auto const [fsz, ins, cnt] = img.getFuncInsns(fn, 280u);
            if (!ins || cnt == 0u) continue;
            std::set<uint8_t>                    thisRegs{0u};
            std::set<uint8_t>                    s0Regs{0u};
            std::set<uint8_t>                    w2Regs{2u};
            std::set<uint8_t>                    w4Regs{4u};
            std::set<int32_t>                    s0Stack;
            std::set<int32_t>                    w2Stack;
            std::set<int32_t>                    w4Stack;
            std::unordered_map<uint8_t, uintptr_t> adrpPages;
            std::set<uint8_t>                    vtRegs;
            bool                                 storesVt = false;
            bool                                 hasStar  = false;
            int32_t                              s0Off    = -1;
            int32_t                              w2Off    = -1;
            int32_t                              w4Off    = -1;

            auto const propagateW = [](std::set<uint8_t>& regs, uint8_t dst, uint8_t src) {
                if (regs.count(src)) regs.insert(dst);
                else regs.erase(dst);
            };

            for (size_t i = 0; i < cnt; ++i) {
                uint32_t const  w  = ins[i];
                uintptr_t const pc = fn + i * 4u;
                if (auto const ap = decAdrp(w, pc)) {
                    adrpPages[ap->rd] = ap->page;
                    vtRegs.erase(ap->rd);
                    thisRegs.erase(ap->rd);
                    w2Regs.erase(ap->rd);
                    w4Regs.erase(ap->rd);
                    continue;
                }
                if (auto const adr = decAdrLocal(w, pc)) {
                    if (adr->second == out.vtableBlockMatInstDesc) vtRegs.insert(adr->first);
                    else vtRegs.erase(adr->first);
                    if (!hasStar) {
                        auto const str = img.readRodataCstr(adr->second, 4u);
                        if (str && *str == "*") hasStar = true;
                    }
                    adrpPages.erase(adr->first);
                    thisRegs.erase(adr->first);
                    w2Regs.erase(adr->first);
                    w4Regs.erase(adr->first);
                    continue;
                }
                if (auto const st = decStrXUimm(w)) {
                    if (st->off == 0 && vtRegs.count(st->rt) && thisRegs.count(st->rn)) storesVt = true;
                    if (st->rn == 31u) {
                        if (w2Regs.count(st->rt)) w2Stack.insert(st->off);
                        else w2Stack.erase(st->off);
                        if (w4Regs.count(st->rt)) w4Stack.insert(st->off);
                        else w4Stack.erase(st->off);
                    }
                    continue;
                }
                if (auto const stp = decStpXSigned(w)) {
                    if (stp->off == 0 && vtRegs.count(stp->rt1) && thisRegs.count(stp->rn)) storesVt = true;
                    continue;
                }
                if (auto const ss = decStrSUimm(w)) {
                    if (ss->rn == 31u) {
                        if (s0Regs.count(ss->rt)) s0Stack.insert(ss->off);
                        else s0Stack.erase(ss->off);
                    }
                    if (s0Regs.count(ss->rt) && ss->off >= 0x20 && ss->off <= 0x80) {
                        if (s0Off < 0 || ss->off == 0x48) s0Off = ss->off;
                    }
                    continue;
                }
                if (auto const sb = decStrbUimm(w)) {
                    if (sb->rn == 31u) {
                        if (w2Regs.count(sb->rt)) w2Stack.insert(sb->off);
                        else w2Stack.erase(sb->off);
                        if (w4Regs.count(sb->rt)) w4Stack.insert(sb->off);
                        else w4Stack.erase(sb->off);
                    }
                    if (sb->off >= 0x20 && sb->off <= 0x80) {
                        if (w2Regs.count(sb->rt) && (w2Off < 0 || sb->off == 0x4c)) w2Off = sb->off;
                        if (w4Regs.count(sb->rt) && (w4Off < 0 || sb->off == 0x4e)) w4Off = sb->off;
                    }
                    continue;
                }
                if (decBrBlr(w) || arm64decode::isBl(w)) {
                    eraseCallerSaved(thisRegs);
                    eraseCallerSaved(w2Regs);
                    eraseCallerSaved(w4Regs);
                    eraseCallerSaved(vtRegs);
                    eraseCallerSaved(adrpPages);
                    eraseCallerSavedF(s0Regs);
                    continue;
                }
                if (auto const fm = decFmovSS(w)) {
                    if (s0Regs.count(fm->src)) s0Regs.insert(fm->dst);
                    else s0Regs.erase(fm->dst);
                    continue;
                }
                if (auto const ls = decLdrSUimm(w)) {
                    if (ls->rn == 31u && s0Stack.count(ls->off)) s0Regs.insert(ls->rt);
                    else s0Regs.erase(ls->rt);
                    continue;
                }
                if ((w & 0xFFE00000u) == 0x1E200000u) {
                    s0Regs.erase(static_cast<uint8_t>(w & 31u));
                    continue;
                }
                if (auto const ad = decAddXUimm(w)) {
                    auto const pit = adrpPages.find(ad->rn);
                    if (pit != adrpPages.end()) {
                        uintptr_t const addr = pit->second + static_cast<uintptr_t>(ad->imm);
                        if (addr == out.vtableBlockMatInstDesc) vtRegs.insert(ad->rd);
                        else vtRegs.erase(ad->rd);
                        if (!hasStar) {
                            auto const str = img.readRodataCstr(addr, 4u);
                            if (str && *str == "*") hasStar = true;
                        }
                    } else {
                        vtRegs.erase(ad->rd);
                    }
                    adrpPages.erase(ad->rd);
                    thisRegs.erase(ad->rd);
                    w2Regs.erase(ad->rd);
                    w4Regs.erase(ad->rd);
                } else if (auto const mv = decMovXReg(w)) {
                    propagateW(thisRegs, mv->dst, mv->src);
                    propagateW(w2Regs, mv->dst, mv->src);
                    propagateW(w4Regs, mv->dst, mv->src);
                    propagateW(vtRegs, mv->dst, mv->src);
                    adrpPages.erase(mv->dst);
                } else if (auto const mw = decMovWReg(w)) {
                    propagateW(w2Regs, mw->dst, mw->src);
                    propagateW(w4Regs, mw->dst, mw->src);
                    thisRegs.erase(mw->dst);
                    vtRegs.erase(mw->dst);
                    adrpPages.erase(mw->dst);
                } else if (auto const m1 = decAnd1OrUbfx(w)) {
                    propagateW(w2Regs, m1->dst, m1->src);
                    propagateW(w4Regs, m1->dst, m1->src);
                    thisRegs.erase(m1->dst);
                    vtRegs.erase(m1->dst);
                    adrpPages.erase(m1->dst);
                } else if (auto const mz = decMovzW(w)) {
                    if (mz->imm16 == 0x2au || mz->imm16 == 0x2a02u) hasStar = true;
                    thisRegs.erase(mz->rd);
                    w2Regs.erase(mz->rd);
                    w4Regs.erase(mz->rd);
                    vtRegs.erase(mz->rd);
                    adrpPages.erase(mz->rd);
                } else if (auto const lb = decLdrbUimm(w)) {
                    if (lb->rn == 31u && w2Stack.count(lb->off)) w2Regs.insert(lb->rt);
                    else w2Regs.erase(lb->rt);
                    if (lb->rn == 31u && w4Stack.count(lb->off)) w4Regs.insert(lb->rt);
                    else w4Regs.erase(lb->rt);
                    thisRegs.erase(lb->rt);
                    vtRegs.erase(lb->rt);
                    adrpPages.erase(lb->rt);
                } else if (auto const ld = decLdrXUimm(w)) {
                    if (ld->rn == 31u && w2Stack.count(ld->off)) w2Regs.insert(ld->rt);
                    else w2Regs.erase(ld->rt);
                    if (ld->rn == 31u && w4Stack.count(ld->off)) w4Regs.insert(ld->rt);
                    else w4Regs.erase(ld->rt);
                    thisRegs.erase(ld->rt);
                    vtRegs.erase(ld->rt);
                    adrpPages.erase(ld->rt);
                } else if (auto const ldp = decLdpXSigned(w)) {
                    for (uint8_t r : {ldp->rt1, ldp->rt2}) {
                        thisRegs.erase(r);
                        w2Regs.erase(r);
                        w4Regs.erase(r);
                        vtRegs.erase(r);
                        adrpPages.erase(r);
                    }
                } else if (auto const ld = decLdrWUimm(w)) {
                    thisRegs.erase(ld->rt);
                    w2Regs.erase(ld->rt);
                    w4Regs.erase(ld->rt);
                    vtRegs.erase(ld->rt);
                    adrpPages.erase(ld->rt);
                } else if (auto const sub = decSubXUimm(w)) {
                    thisRegs.erase(sub->rd);
                    w2Regs.erase(sub->rd);
                    w4Regs.erase(sub->rd);
                    vtRegs.erase(sub->rd);
                    adrpPages.erase(sub->rd);
                } else if (auto const cs = decCselW(w)) {
                    thisRegs.erase(cs->rd);
                    w2Regs.erase(cs->rd);
                    w4Regs.erase(cs->rd);
                    vtRegs.erase(cs->rd);
                    adrpPages.erase(cs->rd);
                }
            }

            if (!storesVt || s0Off < 0 || w2Off < 0 || w4Off < 0) continue;
            int const score = ((s0Off == 0x48 && w2Off == 0x4c && w4Off == 0x4e) ? 4 : 0)
                            + ((fsz >= 0x1c0u && fsz <= 0x3e0u) ? 2 : 0) + (hasStar ? 1 : 0);
            if (score > bestScore) {
                bestScore = score;
                bestFn    = fn;
                bestTie   = false;
            } else if (score == bestScore) {
                bestTie = true;
            }
        }
        if (bestFn != 0 && !bestTie) out.blockMatInstCtorVa = bestFn;
    }
}

int immediateArg(uint32_t const* ins, size_t call, uint8_t reg) {
    for (size_t i = call; i && call - i < 24;) {
        auto const w = ins[--i];
        if (decBrBlr(w) || arm64decode::isBl(w)) break;
        if (decMovWWzr(w) == reg) return 0;
        if (auto mv = decMovzW(w); mv && mv->rd == reg) return mv->imm16;
    }
    return -1;
}

} // namespace

void resolveBlockUpdates(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& slots,
    std::vector<uintptr_t> const& callbacks
) {
    if (callbacks.size() != 1 || slots.empty()) return;
    auto const fn                  = callbacks.front();
    auto const [size, code, count] = img.getFuncInsns(fn);
    std::unordered_map<uintptr_t, unsigned> layers;
    for (size_t i = 0; i < count; ++i) {
        auto const call = decBBl(code[i], fn + i * 4);
        if (!call || !call->isBl) continue;
        int const layer = immediateArg(code, i, 3);
        if (layer == 0 || layer == 1) layers[img.resolveVeneer(call->target)] |= 1u << layer;
    }
    std::set<std::pair<int, int>> matches;
    for (auto const& [helper, mask] : layers) {
        if (mask != 3) continue;
        auto const [sz, ins, n] = img.getFuncInsns(helper);
        // cmp <saved w3>,#1; b.eq extra; cbnz <saved w3>,skip. Only layer zero passes &context.
        unsigned layerReg = 3;
        for (size_t i = 0; i < n; ++i) {
            if ((ins[i] & 0xffffffe0u) == 0x2a0303e0u) layerReg = ins[i] & 31u;
            if (ins[i] != (0x7100041fu | (layerReg << 5))) continue;
            for (size_t j = i + 1; j + 1 < n && j <= i + 6; ++j) {
                if ((ins[j] & 0xff00001fu) != 0x54000000u || (ins[j + 1] & 0xff00001fu) != (0x35000000u | layerReg))
                    continue;
                auto branchIndex = [&](size_t k) {
                    return static_cast<size_t>(static_cast<int64_t>(k) + signExt((ins[k] >> 5) & 0x7ffffu, 19));
                };
                auto const extra = branchIndex(j), skip = branchIndex(j + 1);
                if (skip <= j + 2 || skip > n || extra < skip || extra >= n) continue;
                auto firstSlot = [&](size_t start, size_t end, bool needsContext) {
                    bool context = false;
                    for (size_t k = start; k < end; ++k) {
                        if (auto add = decAddXUimm(ins[k]); add && add->rd == 5 && add->rn == 31) context = true;
                        if (arm64decode::isBl(ins[k]) || ins[k] == kInsnRet) break;
                        if (auto br = decBrBlr(ins[k]); br && br->isBlr) {
                            int const slot = virtualSlot(ins, k);
                            if (context != needsContext || static_cast<size_t>(slot) >= slots.size()) break;
                            return img.isText(slots[slot]) ? slot : -1;
                        }
                    }
                    return -1;
                };
                int const baseSlot = firstSlot(j + 2, skip, true), extraSlot = firstSlot(extra, n, false);
                if (baseSlot >= 0 && extraSlot >= 0 && baseSlot != extraSlot) matches.emplace(baseSlot, extraSlot);
            }
        }
    }
    if (matches.size() != 1) return;
    auto const [base, extra]         = *matches.begin();
    out.blockSourceSetBlockSlot      = base;
    out.blockSourceSetBlockVa        = slots[base];
    out.blockSourceSetExtraBlockSlot = extra;
    out.blockSourceSetExtraBlockVa   = slots[extra];
}

void resolveEquipment(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& slots,
    uintptr_t                     armorHandler,
    uintptr_t                     equipmentHandler
) {
    std::set<int> armor;
    for (auto helper : directCalls(img, armorHandler, true)) {
        auto const [sz, ins, n] = img.getFuncInsns(helper);
        std::vector<int> next(slots.size());
        for (size_t i = 0; i < n; ++i) {
            int const slot = virtualSlot(ins, i);
            if (static_cast<size_t>(slot) >= slots.size() || !img.isText(slots[slot])) continue;
            int const part = immediateArg(ins, i, 1);
            next[slot]     = part == next[slot] ? part + 1 : (part == 0 ? 1 : 0);
            if (next[slot] == 5) armor.insert(slot);
        }
    }
    if (armor.size() == 1) {
        out.actorSetArmorSlot = *armor.begin();
        out.actorSetArmorVa   = slots[out.actorSetArmorSlot];
    }
    if (out.levelGetRuntimeEntitySlot < 0) return;
    auto const [bytes, code, count] = img.getFuncInsns(equipmentHandler);
    bool looksUpActor               = false;
    for (size_t i = 0; i < count; ++i) {
        if (virtualSlot(code, i) == out.levelGetRuntimeEntitySlot) {
            looksUpActor = true;
            break;
        }
    }
    if (!looksUpActor) return;
    // The packet handler dispatches a combined hand setter. Match its two public Actor wrappers by tail target.
    std::unordered_map<uintptr_t, std::array<std::vector<int>, 2>> hands;
    for (size_t i = 0; i < slots.size(); ++i) {
        auto const [ins, n] = img.getInsns(slots[i], 2);
        if (n != 2) continue;
        int const  hand = immediateArg(ins, 1, 2);
        auto const b    = decBBl(ins[1], slots[i] + 4);
        if (hand < 0 || hand > 1 || !b || b->isBl || !img.isText(b->target)) continue;
        hands[img.resolveVeneer(b->target)][hand].push_back(static_cast<int>(i));
    }
    std::set<std::pair<int, int>> pairs;
    for (auto const& [helper, byHand] : hands) {
        if (byHand[0].size() == 1 && byHand[1].size() == 1) pairs.emplace(byHand[0].front(), byHand[1].front());
    }
    if (pairs.size() != 1) return;
    auto const [main, off]      = *pairs.begin();
    out.actorSetCarriedItemSlot = main;
    out.actorSetCarriedItemVa   = slots[main];
    out.actorSetOffhandSlotSlot = off;
    out.actorSetOffhandSlotVa   = slots[off];
}

void resolveBlockEntity(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& slots,
    std::vector<uintptr_t> const& callbacks
) {
    if (callbacks.size() == 1) {
        auto const calls = directCalls(img, callbacks.front());
        if (!calls.empty()) {
            // The direct implementation and the virtual override can be distinct functions.
            auto const                direct = directCalls(img, calls.front(), true);
            std::set<uintptr_t> const signature(direct.begin(), direct.end());
            std::vector<int>          matches;
            for (size_t i = 0; i < slots.size(); ++i) {
                auto const fn = img.resolveVeneer(slots[i]);
                if (!img.isText(fn)) continue;
                std::set<uintptr_t> shared;
                for (auto target : directCalls(img, fn, true)) {
                    if (signature.count(target) && !img.isPltStub(target)) shared.insert(target);
                }
                if (fn == calls.front() || shared.size() >= 2) {
                    matches.push_back(static_cast<int>(i));
                }
            }
            if (matches.size() == 1) {
                out.blockSourceGetBlockEntitySlot = matches.front();
                out.blockSourceGetBlockEntityVa   = slots[matches.front()];
                return;
            }
        }
    }

    // Fallback: BlockSource::getBlockEntity calls getChunk via blr, masks x/z with #0xf twice,
    // and dereferences [x0, #0x18] on the returned entry.
    std::vector<int> matches;
    for (size_t i = 0; i < slots.size(); ++i) {
        auto const fn = img.resolveVeneer(slots[i]);
        if (!img.isText(fn)) continue;
        auto const [sz, ins, n] = img.getFuncInsns(fn, 64);
        if (sz > 256 || n < 12) continue;
        bool hasBlr = false, hasLdr18 = false;
        unsigned and0xf = 0;
        for (size_t j = 0; j < n; ++j) {
            uint32_t const w = ins[j];
            if (auto b = decBrBlr(w); b && b->isBlr) hasBlr = true;
            if ((w & 0xfffffc00u) == 0x12000c00u) ++and0xf; // and w?, w?, #0xf
            if (w == 0xf9400c00u) hasLdr18 = true;          // ldr x0, [x0, #0x18]
        }
        if (hasBlr && and0xf == 2 && hasLdr18) matches.push_back(static_cast<int>(i));
    }
    if (matches.size() == 1) {
        out.blockSourceGetBlockEntitySlot = matches.front();
        out.blockSourceGetBlockEntityVa   = slots[matches.front()];
    }
}

void resolveBlockClip(
    RuntimeImage const&           img,
    AndroidGameAnchors&           out,
    std::vector<uintptr_t> const& blocks,
    std::vector<uintptr_t> const& dims,
    std::vector<uintptr_t> const& commandRefs,
    std::vector<uintptr_t> const& callbacks,
    std::vector<uintptr_t> const& callbackRefs
) {
    std::set<int> commandSlots;
    for (auto pc : commandRefs) {
        auto const start = img.funcBounds(pc).first;
        for (auto off : img.extractBlrVoffs(start, (pc - start) / 4)) commandSlots.insert(off / 8);
    }
    std::set<uintptr_t> picks;
    for (auto callback : callbacks) {
        for (auto fn : directCalls(img, callback, true)) picks.insert(fn);
    }
    // When the callback is constructed inline, its vptr store is inside _pick itself.
    for (auto pc : callbackRefs) picks.insert(img.funcBounds(pc).first);
    std::map<uintptr_t, std::set<std::pair<int, int>>> clipSites;
    std::map<std::tuple<uintptr_t, int, int>, std::set<uintptr_t>> releaseSites;
    std::map<int, std::set<uintptr_t>> actors;
    std::set<std::tuple<uintptr_t, int, int32_t, int, int, uintptr_t>> matches;
    for (auto fn : picks) {
        auto const [sz, ins, n] = img.getFuncInsns(fn);
        for (size_t i = 0; i + 1 < n; ++i) {
            auto const call = decBBl(ins[i], fn + i * 4);
            if (!call || !call->isBl) continue;
            auto const vt = decLdrXUimm(ins[i + 1]);
            if (!vt || vt->rn || vt->off) continue;
            size_t j = i + 2;
            while (j < n && j <= i + 16 && !decBrBlr(ins[j]) && !arm64decode::isBl(ins[j])) ++j;
            if (j >= n || j > i + 16) continue;
            auto const br = decBrBlr(ins[j]);
            if (!br || !br->isBlr) continue;
            int const params = virtualSlot(ins, j);
            if (params < 0 || static_cast<size_t>(params) >= blocks.size()) continue;
            auto const [wrapperSize, wrapper, words] = img.getFuncInsns(blocks[params], 64);
            std::set<int> nested;
            for (size_t k = 0; k < words; ++k) {
                if (auto b = decBrBlr(wrapper[k]); b && b->isBlr) nested.insert(virtualSlot(wrapper, k));
            }
            if (nested.size() != 1 || *nested.begin() < 0) continue;
            int const clip = *nested.begin();
            if (clip == params || static_cast<size_t>(clip) >= blocks.size() || !img.isText(blocks[clip])) continue;

            auto const actor = img.resolveVeneer(call->target);
            clipSites[actor].emplace(params, clip);
            auto const [bytes, body, count] = img.getFuncInsns(actor, 96);
            std::set<int> tails;
            for (size_t k = 0; k < count; ++k) {
                if (auto b = decBrBlr(body[k]); b && !b->isBlr) tails.insert(virtualSlot(body, k));
            }
            // The moved and temporary HitResult both release a nullable control block in x0.
            std::unordered_map<uintptr_t, unsigned> releases;
            for (size_t k = j + 1; k + 1 < n && k <= j + 64; ++k) {
                if (decBrBlr(ins[k])) break;
                auto const cbz = decCbzX(ins[k], fn + k * 4);
                auto const bl  = decBBl(ins[k + 1], fn + (k + 1) * 4);
                if (!cbz || cbz->reg || cbz->target <= fn + (k + 1) * 4 || !bl || !bl->isBl) continue;
                if (!img.isText(bl->target)) continue;
                releaseSites[{actor, params, clip}].insert(bl->target);
                ++releases[bl->target];
            }
            if (tails.size() != 1 || !commandSlots.count(*tails.begin())) continue;
            int const dim = *tails.begin();
            if (static_cast<size_t>(dim) >= dims.size()) continue;
            // Preserve the command + _pick tail evidence even for an inlined Actor::getDimension.
            actors[dim].insert(actor);
            if (callbacks.empty()) continue;
            auto const [getter, len] = img.getInsns(dims[dim], 2);
            if (len != 2 || getter[1] != kInsnRet) continue;
            auto const ld = decLdrXUimm(getter[0]);
            if (!ld || ld->rt || ld->rn || !ld->off) continue;
            for (auto [target, times] : releases) {
                if (times >= 2) matches.emplace(actor, dim, ld->off, params, clip, target);
            }
        }
    }
    if (matches.size() == 1) {
        auto const [actor, dim, off, params, clip, release] = *matches.begin();
        out.actorGetDimensionBlockSourceVa                  = actor;
        out.dimGetBlockSourceSlot                           = dim;
        out.dimGetBlockSourceVa                             = dims[dim];
        out.dimBlockSourceOff                               = off;
        out.blockSourceClipParamsSlot                       = params;
        out.blockSourceClipSlot                             = clip;
        out.blockSourceClipVa                               = blocks[clip];
        out.hitResultWeakRefReleaseVa                       = release;
    }
    if (out.dimGetBlockSourceSlot >= 0) return;

    // Identify the Dimension getter independently of HitResult destruction.
    std::map<int, int32_t> getters;
    std::vector<uintptr_t> targets;
    for (size_t slot = 0; slot < dims.size(); ++slot) {
        if (!img.isText(dims[slot])) continue;
        auto const [p, n] = img.getInsns(dims[slot], 2);
        if (n != 2 || p[1] != kInsnRet) continue;
        auto const ld = decLdrXUimm(p[0]);
        if (!ld || ld->rn || ld->rt || ld->off < 0x40 || ld->off >= 0x400) continue;
        getters.emplace(static_cast<int>(slot), ld->off);
        targets.push_back(dims[slot]);
    }
    if (getters.empty()) return;
    auto consumesSource = [&](uintptr_t pc, bool anchored) {
        auto const [size, p, n] = img.getFuncInsns(pc, 16);
        ArgumentOffsets source(0);
        for (size_t i = 0; i < n; ++i) {
            if (auto b = decBBl(p[i], pc + 4 * i)) {
                auto const target = img.resolveVeneer(b->target);
                return !source.off[0] && target && (target == out.blockSourceSetBlockVa
                    || target == out.blockSourceGetBlockEntityVa || target == out.blockSourceClipVa);
            }
            if (p[i] == kInsnRet || decBrBlr(p[i])) break;
            if (auto ld = decLdrXUimm(p[i]); ld && !ld->off && !source.off[ld->rn]) {
                int const off = dispatchOffset(p, n, i);
                if (off < 0) {
                    source.step(p[i]);
                    continue;
                }
                int const slot = off / 8;
                return static_cast<size_t>(slot) < blocks.size() && img.isText(blocks[slot])
                    && (anchored || slot == out.blockSourceSetBlockSlot || slot == out.blockSourceGetBlockEntitySlot
                        || slot == out.blockSourceClipSlot);
            }
            source.step(p[i]);
        }
        return false;
    };
    std::set<int> proven;
    for (auto const& [slot, candidates] : actors) {
        if (getters.count(slot)) proven.insert(slot);
    }
    for (auto const& [target, hits] : img.findBranchCallersBatch(targets)) {
        for (auto const& hit : hits) {
            if (!hit.isBl) continue;
            for (auto [slot, off] : getters) {
                if (dims[slot] == target && consumesSource(hit.pc + 4, commandSlots.count(slot))) proven.insert(slot);
            }
        }
    }
    std::set<uintptr_t> callers = picks, wrappers;
    for (auto pc : commandRefs) callers.insert(img.funcBounds(pc).first);
    for (auto const& [actor, sites] : clipSites) wrappers.insert(actor);
    for (auto fn : callers) {
        auto const [size, p, n] = img.getFuncInsns(fn);
        for (size_t i = 0; i + 1 < n; ++i) {
            auto const next = fn + (i + 1) * 4;
            if (auto br = decBrBlr(p[i]); br && br->isBlr) {
                int const slot = virtualSlot(p, i);
                if (getters.count(slot) && consumesSource(next, commandSlots.count(slot))) proven.insert(slot);
            } else if (auto b = decBBl(p[i], next - 4); b && b->isBl && consumesSource(next, false)) {
                wrappers.insert(img.resolveVeneer(b->target));
            }
        }
    }

    if (proven.size() > 1) return;
    auto const commitGetter = [&](int slot) {
        out.dimGetBlockSourceSlot = slot;
        out.dimGetBlockSourceVa   = dims[slot];
        out.dimBlockSourceOff     = getters.at(slot);
    };
    if (!proven.empty()) commitGetter(*proven.begin());

    // A small Actor wrapper returns the getter result, or loads its field inline.
    // dimensionTypeGetterVa returns an integer ID, not a Dimension pointer.
    for (auto actor : wrappers) {
        if (!img.isText(actor) || img.isPltStub(actor)) continue;
        if (std::find(targets.begin(), targets.end(), actor) != targets.end()) continue;
        auto const [size, p, n] = img.getFuncInsns(actor, 96);
        if (size / 4 > n) continue;
        ArgumentOffsets self(0);
        for (size_t i = 0; i + 1 < n; ++i) {
            auto const call = decBBl(p[i], actor + i * 4);
            bool const onActor = self.off[0] == 0;
            self.step(p[i]);
            if (!onActor || (!arm64decode::blrReg(p[i]) && (!call || !call->isBl))) continue;
            if (call && img.resolveVeneer(call->target) == out.dimensionTypeGetterVa) continue;
            ArgumentOffsets dimension(0);
            for (size_t j = i + 1; j < n; ++j) {
                auto const b = decBBl(p[j], actor + j * 4);
                auto const br = decBrBlr(p[j]);
                auto const ld = decLdrXUimm(p[j]);
                bool const field = ld && !ld->rt && !dimension.off[ld->rn] && ld->off >= 0x40;
                if (p[j] == kInsnRet) break;
                if (!b && !br && !field) {
                    dimension.step(p[j]);
                    continue;
                }
                if (!field && dimension.off[0]) break;
                bool returns = (br && !br->isBlr) || (b && !b->isBl);
                ArgumentOffsets result(0);
                for (size_t k = j + 1; !returns && k < n; ++k) {
                    if (p[k] == kInsnRet) {
                        returns = !result.off[0];
                        break;
                    }
                    if (decBrBlr(p[k]) || decBBl(p[k], actor + k * 4)) break;
                    result.step(p[k]);
                }
                if (returns) {
                    for (auto [slot, off] : getters) {
                        if (out.dimGetBlockSourceSlot >= 0 && slot != out.dimGetBlockSourceSlot) continue;
                        if ((field && ld->off == off) || (br && virtualSlot(p, j) == slot)
                            || (b && img.resolveVeneer(b->target) == dims[slot])) {
                            actors[slot].insert(actor);
                            proven.insert(slot);
                        }
                    }
                }
                break;
            }
        }
    }
    if (proven.size() > 1) return;
    if (proven.size() != 1 || actors[*proven.begin()].size() != 1
        || clipSites[*actors[*proven.begin()].begin()].size() != 1) {
        // Fallback when Actor::getDimensionBlockSourceConst is inlined inside _pick:
        // match `blr <dimGetBlockSourceSlot>` -> `ldr x?, [x0]; ... blr <clipParamsSlot>` -> `cbz x0; bl <release>`.
        std::set<std::tuple<int, int32_t, int, int, uintptr_t>> inlinedMatches;
        for (auto fn : picks) {
            auto const [sz, ins, n] = img.getFuncInsns(fn);
            for (size_t i = 0; i + 2 < n; ++i) {
                auto const dbr = decBrBlr(ins[i]);
                if (!dbr || !dbr->isBlr) continue;
                int const dimSlot = virtualSlot(ins, i);
                if (!getters.count(dimSlot)) continue;
                if (proven.size() == 1 && dimSlot != *proven.begin()) continue;
                auto const vt = decLdrXUimm(ins[i + 1]);
                if (!vt || vt->rn || vt->off) continue;
                size_t j = i + 2;
                while (j < n && j <= i + 16 && !decBrBlr(ins[j]) && !arm64decode::isBl(ins[j])) ++j;
                if (j >= n || j > i + 16) continue;
                auto const cbr = decBrBlr(ins[j]);
                if (!cbr || !cbr->isBlr) continue;
                int const params = virtualSlot(ins, j);
                if (params < 0 || static_cast<size_t>(params) >= blocks.size()) continue;
                auto const [wrapperSize, wrapper, words] = img.getFuncInsns(blocks[params], 64);
                std::set<int> nested;
                for (size_t k = 0; k < words; ++k) {
                    if (auto b = decBrBlr(wrapper[k]); b && b->isBlr) nested.insert(virtualSlot(wrapper, k));
                }
                if (nested.size() != 1 || *nested.begin() < 0) continue;
                int const clip = *nested.begin();
                if (clip == params || static_cast<size_t>(clip) >= blocks.size() || !img.isText(blocks[clip])) continue;

                std::unordered_map<uintptr_t, unsigned> releases;
                for (size_t k = j + 1; k + 1 < n && k <= j + 64; ++k) {
                    if (decBrBlr(ins[k])) break;
                    auto const cbz = decCbzX(ins[k], fn + k * 4);
                    auto const bl  = decBBl(ins[k + 1], fn + (k + 1) * 4);
                    if (!cbz || cbz->reg || cbz->target <= fn + (k + 1) * 4 || !bl || !bl->isBl) continue;
                    auto const rel = img.resolveVeneer(bl->target);
                    if (img.isText(rel) && !img.isPltStub(rel)) ++releases[rel];
                }
                for (auto [target, times] : releases) {
                    if (times >= 2) inlinedMatches.emplace(dimSlot, getters.at(dimSlot), params, clip, target);
                }
            }
        }
        if (inlinedMatches.size() != 1) return;
        auto const [dimSlot, dimOff, params, clip, release] = *inlinedMatches.begin();
        out.dimGetBlockSourceSlot     = dimSlot;
        out.dimGetBlockSourceVa       = dims[dimSlot];
        out.dimBlockSourceOff         = dimOff;
        out.blockSourceClipParamsSlot = params;
        out.blockSourceClipSlot       = clip;
        out.blockSourceClipVa         = blocks[clip];
        out.hitResultWeakRefReleaseVa = release;

        // Locate Actor::getDimensionBlockSourceConst as the unique small Actor function tail-calling dimSlot.
        uintptr_t actorBase = out.actorSetArmorVa;
        if (!actorBase) {
            auto const ats = img.resolvePrimaryVtable("5Actor");
            if (ats.size() == 1 && !ats.front().slots.empty()) actorBase = img.resolveVeneer(ats.front().slots[0]);
        }
        if (actorBase) {
            uintptr_t const lo = actorBase > 0x40000 ? actorBase - 0x40000 : img.textRange.start;
            uintptr_t const hi = std::min(img.textRange.end, actorBase + 0x40000);
            std::vector<uintptr_t> actorCands;
            auto it = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), lo);
            for (; it != img.ehStarts.end() && *it < hi; ++it) {
                auto const [bsz, bp, bn] = img.getFuncInsns(*it, 48);
                if (bsz > 48 * 4 || bn < 8) continue;
                for (size_t k = 0; k < bn; ++k) {
                    if (auto const b = decBrBlr(bp[k]); b && !b->isBlr && virtualSlot(bp, k) == dimSlot) {
                        actorCands.push_back(*it);
                        break;
                    }
                }
            }
            if (actorCands.size() == 1) out.actorGetDimensionBlockSourceVa = actorCands.front();
        }
        return;
    }
    int const slot = *proven.begin();
    if (out.dimGetBlockSourceSlot < 0) commitGetter(slot);
    if (actors[slot].size() != 1) return;
    auto const actor = *actors[slot].begin();
    out.actorGetDimensionBlockSourceVa = actor;
    if (clipSites[actor].size() != 1) return;
    auto const [params, clip] = *clipSites[actor].begin();
    out.blockSourceClipParamsSlot = params;
    out.blockSourceClipSlot = clip;
    out.blockSourceClipVa = blocks[clip];
    auto const& releases = releaseSites[{actor, params, clip}];
    if (releases.size() == 1) out.hitResultWeakRefReleaseVa = *releases.begin();
}

void resolveWorldAccessAnchors(ResolveContext& ctx) {
    auto& img = ctx.img;
    auto& out = ctx.out;

    // resolveCoreAnchors discovers getTopScreenName *after* calling resolveScenePop.
    resolveSceneStackQuery(ctx);

    auto const& slvSlots = ctx.getSlots("ServerLevel");
    auto const& clvSlots = ctx.getSlots("ClientLevel");
    auto const& lrpSlots = ctx.getSlots("LevelRendererPlayer");

    resolveActorList(img, out, clvSlots.empty() ? ctx.getSlots("Level") : clvSlots);
    resolvePlayerEnumeration(ctx);

    auto const& exactCache = ctx.exactCache;

    // B0) Dimension::getDimensionId. On 1.26.60.4 it is the only Dimension slot shaped
    // `ldr w0, [x0, #imm]; ret`, and nothing in .text calls it (the id is read from the field),
    // so the getter both identifies the slot and yields the field offset. The local player's
    // dimension id is not an Actor field (it is the DimensionTypeComponent entt component), so
    // actorDimensionOff is left unresolved rather than guessed. Diagnostics only.
    {
        auto const&      dimSlots = ctx.getSlots("Dimension");
        std::vector<int> idSlots;
        for (size_t idx = 0; idx < dimSlots.size(); ++idx) {
            uintptr_t const fn = dimSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [ins, cnt] = img.getInsns(fn, 2u);
            if (cnt != 2u || ins[1] != kInsnRet) continue;
            auto const lw = decLdrWUimm(ins[0]);
            if (lw && lw->rt == 0 && lw->rn == 0 && lw->off >= 0x40) {
                idSlots.push_back(static_cast<int>(idx));
            }
        }
        if (idSlots.size() == 1u) {
            out.dimensionGetIdSlot = idSlots[0];
            out.dimensionGetIdVa   = dimSlots[static_cast<size_t>(idSlots[0])];
            auto const [ins, cnt]  = img.getInsns(out.dimensionGetIdVa, 1u);
            if (cnt == 1u) {
                if (auto const lw = decLdrWUimm(ins[0])) out.dimensionIdOff = lw->off;
            }
        } else if (!dimSlots.empty()) {
            ctx.addErr("Dimension::getDimensionId: expected 1 word getter, got " + std::to_string(idSlots.size()));
        }
    }

    auto const weatherTables = img.resolvePrimaryVtable("7Weather");
    uintptr_t const weatherVt = (weatherTables.size() == 1u) ? weatherTables.front().vtable : 0u;

    // Fused single-pass parallel .text scan for B0w (Weather ctor + apply), B0d (DimensionTypeComponent),
    // B6b (ParticleSystemEngine::tick), and B6c (SubChunk state getter/setter).
    // The Weather constructor initializes the Weather vtable, zeroes/initializes its weather float
    // fields, and reloads its owning Level/Dimension pointer before returning. The Dimension
    // constructor is its only caller, and the weather pointer is the `str` written right after.
    auto const isWeatherCtor = [&](uintptr_t fn) -> bool {
        auto const [sz, ins, cnt] = img.getFuncInsns(fn, 180u);
        if (ins == nullptr || cnt < 32u || cnt > 180u || sz > 180u * 4u) return false;
        bool     hasWeatherVt = (weatherVt == 0u);
        bool     reloadsPtr   = false;
        unsigned zeroed       = 0;
        unsigned floatStores  = 0;
        bool     returned     = false;
        for (size_t j = 0; j < cnt; ++j) {
            if (ins[j] == kInsnRet) {
                returned = j >= 32u;
                break;
            }
            if (!hasWeatherVt && j + 1u < cnt) {
                if (auto const ap = decAdrp(ins[j], fn + j * 4u)) {
                    for (size_t k = j + 1u; k <= j + 4u && k < cnt; ++k) {
                        if (auto const ad = decAddXUimm(ins[k]); ad && ad->rn == ap->rd
                            && ap->page + static_cast<uintptr_t>(ad->imm) == weatherVt) {
                            hasWeatherVt = true;
                            break;
                        }
                    }
                }
            }
            if (auto const ld = decLdrXUimm(ins[j]); ld && ld->off >= 0x40) reloadsPtr = true;
            if (auto const st = decStrWUimm(ins[j]); st && st->rt == 31) ++zeroed;
            if ((ins[j] & 0xFFC003E0u) == 0xAD000000u) ++zeroed; // stp qN, qM, [xR, #imm]
            if (auto const sf = decStrSUimm(ins[j]); sf && sf->off >= 0x20) ++floatStores;
        }
        return returned && hasWeatherVt && reloadsPtr && zeroed >= 1u && floatStores >= 2u;
    };

    // ldr x9, [x0, #0x10]; mov w10, #0x3816; movk w10, #0xaf99, lsl #16
    static constexpr uint8_t kDimTypePat[12] = {
        0x09,
        0x08,
        0x40,
        0xF9,
        0xCA,
        0x02,
        0x87,
        0x52,
        0x2A,
        0xF3,
        0xB5,
        0x72,
    };
    // ParticleSystemEngine::tick: ldrb w8,[x19,#0xa0]; tbz/cbz w8; ldr x8,[x19,#0xa8]; str x0,[x19,#0xa8]; sub
    // x8,x0,x8.
    static constexpr uint32_t kParticleLdrbFlag = 0x39428268u;
    static constexpr uint32_t kParticleLdrNow   = 0xF9405668u;
    static constexpr uint32_t kParticleStrNow   = 0xF9005660u;
    static constexpr uint32_t kParticleSubDelta = 0xCB080008u;
    // SubChunk state getter/setter at +0x18.
    static constexpr uint32_t kSubChunkLdrW0 = 0xB9401800u;
    static constexpr uint32_t kSubChunkStrW1 = 0xB9001801u;
    static constexpr uint32_t kSubChunkLdrW8 = 0xB9401808u;

    auto& fusedTextHits = ctx.fusedTextHits;
    if (img.textRange.start < img.textRange.end) {
        auto const*      base       = reinterpret_cast<uint8_t const*>(img.textRange.start);
        auto const*      words      = reinterpret_cast<uint32_t const*>(img.textRange.start);
        size_t const     byteLen    = static_cast<size_t>(img.textRange.end - img.textRange.start);
        size_t const     n          = byteLen / 4u;
        size_t const     patMaxEnd  = (byteLen >= sizeof(kDimTypePat)) ? (byteLen - sizeof(kDimTypePat) + 1u) : 0u;
        size_t const     numThreads = (n >= 262144u) ? img.workerCount() : 1u;
        constexpr size_t kTileWords = 65536u;

        std::vector<FusedTextScanResults> threadResults(numThreads);
        auto                              worker = [&](size_t t) {
            size_t const wStart = (n * t) / numThreads;
            size_t const wEnd   = (n * (t + 1u)) / numThreads;
            size_t const bStart = wStart * 4u;
            size_t const bEnd = (t + 1u == numThreads) ? patMaxEnd : std::min(wEnd * 4u, patMaxEnd);

            auto&                               local = threadResults[t];
            std::unordered_map<uintptr_t, bool> weatherCtorCache;

            for (size_t tileStart = wStart; tileStart < wEnd; tileStart += kTileWords) {
                size_t const tileEnd = std::min(tileStart + kTileWords, wEnd);
                for (size_t i = tileStart; i < tileEnd; ++i) {
                    uint32_t const w = words[i];
                    if ((w & 0xFFE00000u) == 0x52800000u && i + 1 < n
                        && (words[i + 1] & 0xFFE0001Fu) == (0x72A00000u | (w & 31u))) {
                        uint32_t const id = ((w >> 5) & 0xFFFFu) | ((words[i + 1] << 11) & 0xFFFF0000u);
                        if (id == kLocalPlayerDimensionWaitComponentId || id == kUserEntityIdentifierComponentId)
                            local.componentHashes.emplace_back(id, img.textRange.start + i * 4);
                    }
                    if ((w & 0xFC000000u) == 0x94000000u) {
                        int64_t const   disp = signExt(w & 0x03FFFFFFu, 26) * 4;
                        uintptr_t const target =
                            static_cast<uintptr_t>(static_cast<int64_t>(img.textRange.start + i * 4u) + disp);
                        size_t const fsz = img.funcSize(target);
                        if (img.isText(target) && fsz >= 32u * 4u && fsz <= 180u * 4u) {
                            auto [it, inserted] = weatherCtorCache.emplace(target, false);
                            if (inserted) {
                                it->second = isWeatherCtor(target);
                            }
                            if (it->second) {
                                local.weatherCtorCalls.emplace_back(target, i);
                            }
                        }
                    }
                    if (w == 0x712EE91Fu && i + 20u < n) {
                        uintptr_t const siteVa     = img.textRange.start + i * 4u;
                        auto const [fnSt, fnEn]    = img.funcBounds(siteVa);
                        size_t jEnd                = std::min(i + 96u, n);
                        if (fnEn > siteVa && fnEn <= img.textRange.end) {
                            jEnd = std::min(jEnd, static_cast<size_t>((fnEn - img.textRange.start) / 4u));
                        }
                        std::vector<int32_t> floatOffs;
                        std::vector<int32_t> zeroOffs;
                        for (size_t j = i; j < jEnd; ++j) {
                            if (auto const st = decStrSUimm(words[j]);
                                st && st->rt == 0 && st->rn == 0 && st->off >= 0x20) {
                                floatOffs.push_back(st->off);
                            }
                            if (auto const st = decStrWUimm(words[j]);
                                st && st->rt == 31 && st->rn == 0 && st->off >= 0x20) {
                                zeroOffs.push_back(st->off);
                            }
                        }
                        std::sort(floatOffs.begin(), floatOffs.end());
                        floatOffs.erase(std::unique(floatOffs.begin(), floatOffs.end()), floatOffs.end());
                        std::sort(zeroOffs.begin(), zeroOffs.end());
                        zeroOffs.erase(std::unique(zeroOffs.begin(), zeroOffs.end()), zeroOffs.end());
                        if (floatOffs.size() == 2u && zeroOffs == floatOffs) {
                            local.weatherApplyHits.push_back(
                                WeatherApplySiteHit{img.textRange.start + i * 4u, std::move(floatOffs)}
                            );
                        }
                    }
                    if (w == kParticleLdrbFlag && i + 4u < n && words[i + 2u] == kParticleLdrNow
                        && words[i + 3u] == kParticleStrNow && words[i + 4u] == kParticleSubDelta
                        && ((words[i + 1u] & 0x7F000000u) == 0x36000000u
                            || (words[i + 1u] & 0xFF000000u) == 0x34000000u)
                        && (words[i + 1u] & 0x1Fu) == 8u) {
                        local.particleTickHits.push_back(img.textRange.start + i * 4u);
                    }
                    if (w == kSubChunkLdrW0 && i + 4u < n && words[i + 1u] == kInsnRet
                        && words[i + 2u] == kSubChunkStrW1 && words[i + 3u] == kInsnRet
                        && words[i + 4u] == kSubChunkLdrW8) {
                        local.subChunkStateHits.push_back(img.textRange.start + i * 4u);
                    }
                }

                size_t const tileBStart = std::max(bStart, tileStart * 4u);
                size_t const tileBEnd = (t + 1u == numThreads && tileEnd == wEnd) ? bEnd : std::min(bEnd, tileEnd * 4u);
                size_t       pos = tileBStart;
                while (pos < tileBEnd) {
                    void const* hit = std::memchr(base + pos, kDimTypePat[0], tileBEnd - pos);
                    if (!hit) break;
                    size_t const idx = static_cast<size_t>(static_cast<uint8_t const*>(hit) - base);
                    if (std::memcmp(base + idx, kDimTypePat, sizeof(kDimTypePat)) == 0) {
                        local.dimTypePatHits.push_back(img.textRange.start + idx);
                    }
                    pos = idx + 1u;
                }
            }
        };

        if (numThreads <= 1u) {
            worker(0u);
        } else {
            std::vector<std::thread> threads;
            threads.reserve(numThreads - 1u);
            for (size_t t = 1u; t < numThreads; ++t) {
                threads.emplace_back(worker, t);
            }
            worker(0u);
            for (auto& th : threads) th.join();
        }

        for (auto& local : threadResults) {
            fusedTextHits.weatherCtorCalls.insert(
                fusedTextHits.weatherCtorCalls.end(),
                local.weatherCtorCalls.begin(),
                local.weatherCtorCalls.end()
            );
            for (auto& item : local.weatherApplyHits) {
                fusedTextHits.weatherApplyHits.push_back(std::move(item));
            }
            fusedTextHits.dimTypePatHits
                .insert(fusedTextHits.dimTypePatHits.end(), local.dimTypePatHits.begin(), local.dimTypePatHits.end());
            fusedTextHits.componentHashes.insert(
                fusedTextHits.componentHashes.end(),
                local.componentHashes.begin(),
                local.componentHashes.end()
            );
            fusedTextHits.particleTickHits.insert(
                fusedTextHits.particleTickHits.end(),
                local.particleTickHits.begin(),
                local.particleTickHits.end()
            );
            fusedTextHits.subChunkStateHits.insert(
                fusedTextHits.subChunkStateHits.end(),
                local.subChunkStateHits.begin(),
                local.subChunkStateHits.end()
            );
        }
        std::sort(
            fusedTextHits.weatherCtorCalls.begin(),
            fusedTextHits.weatherCtorCalls.end(),
            [](auto const& a, auto const& b) {
                return (a.second != b.second) ? (a.second < b.second) : (a.first < b.first);
            }
        );
        std::sort(
            fusedTextHits.weatherApplyHits.begin(),
            fusedTextHits.weatherApplyHits.end(),
            [](auto const& a, auto const& b) { return a.site < b.site; }
        );
        std::sort(fusedTextHits.dimTypePatHits.begin(), fusedTextHits.dimTypePatHits.end());
        std::sort(fusedTextHits.particleTickHits.begin(), fusedTextHits.particleTickHits.end());
        std::sort(fusedTextHits.subChunkStateHits.begin(), fusedTextHits.subChunkStateHits.end());
    }

    // B0w) Dimension::mWeather and the Weather rain/lightning targets. Optional: a miss is a note.
    // The pointer is the `str` written right after the one call to the Weather constructor, whose VA
    // comes from that call; a store inside the constructor is not a candidate. The targets are the
    // two `str s0,[x0,#imm]` immediates in the one Weather vtable slot that stores both; the slot
    // also zeroes each field.
    {
        auto const note = [&](std::string why) { out.notes.push_back("Dimension weather: " + std::move(why)); };

        std::vector<uintptr_t> ctorVas;
        ctorVas.reserve(fusedTextHits.weatherCtorCalls.size());
        for (auto const& [target, wordIdx] : fusedTextHits.weatherCtorCalls) {
            (void)wordIdx;
            ctorVas.push_back(target);
        }
        std::sort(ctorVas.begin(), ctorVas.end());
        ctorVas.erase(std::unique(ctorVas.begin(), ctorVas.end()), ctorVas.end());

        std::vector<int32_t> weatherOffs;
        if (ctorVas.size() == 1u && img.textRange.start < img.textRange.end) {
            auto const*  words = reinterpret_cast<uint32_t const*>(img.textRange.start);
            size_t const n     = static_cast<size_t>((img.textRange.end - img.textRange.start) / 4u);
            for (auto const& [target, i] : fusedTextHits.weatherCtorCalls) {
                if (target != ctorVas[0] || i + 2u >= n) continue;
                auto const off = arm64decode::dimensionWeatherStore(words + i, 3u);
                if (off) weatherOffs.push_back(*off);
            }
        }
        std::sort(weatherOffs.begin(), weatherOffs.end());
        weatherOffs.erase(std::unique(weatherOffs.begin(), weatherOffs.end()), weatherOffs.end());

        if (weatherOffs.size() != 1u) {
            note(
                "expected 1 Weather constructor store, got " + std::to_string(weatherOffs.size()) + " from "
                + std::to_string(ctorVas.size()) + " constructors"
            );
        } else {
            out.dimensionWeatherOff = weatherOffs[0];

            // The apply function compares the level event against 3001 (0xbb9) and then both stores
            // and zeroes the same two float fields. The compare is what makes it the weather apply.
            std::vector<int32_t> foundOffs;
            uintptr_t            applyFn = 0;
            int                  applyN  = 0;
            for (auto const& hit : fusedTextHits.weatherApplyHits) {
                if (applyFn == 0 || hit.site - applyFn > 0x80u) ++applyN;
                applyFn   = hit.site;
                foundOffs = hit.floatOffs;
            }
            if (applyN == 1) {
                out.weatherRainTargetOff      = foundOffs[0];
                out.weatherLightningTargetOff = foundOffs[1];
                resolveWeatherFog(ctx, ctorVas.front());
            } else {
                note("expected 1 Weather slot storing two targets, got " + std::to_string(applyN));
            }
        }
    }

    // B0c) ClientLevel::getDimension(DimensionType) -> WeakRef<Dimension>. Optional.
    // The first forwarding thunk creates a dimension. The adjacent second thunk only looks it up.
    // The body is four instructions:
    // `ldr x9,[x0,#imm]; and x1,x1,#imm; ldr x0,[x9,#imm]; b <shared>`.
    {
        auto const dimensionOffsets = [&](uintptr_t fn, bool requireMask) -> std::optional<std::pair<int32_t, int32_t>> {
            auto const [ins, cnt] = img.getInsns(fn, 4u);
            if (cnt < 3) return std::nullopt;
            auto const first = decLdrXUimm(ins[0]);
            // `and x1, x1, #imm` (N=1): the logical immediate covers the whole word, so only the
            // opcode and the two registers are checked.
            bool const masksType = cnt == 4u && (ins[1] & 0xFFE0FC00u) == 0x92407C00u && (ins[1] & 0x1Fu) == 1u
                                && ((ins[1] >> 5) & 0x1Fu) == 1u;
            if (requireMask && !masksType) return std::nullopt;
            size_t const index = masksType ? 2 : 1;
            auto const second = decLdrXUimm(ins[index]);
            auto const tail = decBBl(ins[index + 1], fn + 4 * (index + 1));
            if (!first || first->rn || first->rt == 31 || !second || second->rt || second->rn != first->rt || !tail
                || tail->isBl || !img.isText(tail->target)) return std::nullopt;
            return std::pair{first->off, second->off};
        };
        auto const matchesGetDimPrefix = [&](uintptr_t fn) { return dimensionOffsets(fn, true).has_value(); };

        auto const create = std::find_if(slvSlots.begin(), slvSlots.end(), matchesGetDimPrefix);
        if (create != slvSlots.end()) {
            out.serverLevelGetOrCreateDimensionSlot = static_cast<int>(create - slvSlots.begin());
            out.serverLevelGetOrCreateDimensionVa   = *create;
        } else out.notes.push_back("ServerLevel::getOrCreateDimension: no matching forwarding prefix");
        auto lookup = std::find_if(clvSlots.begin(), clvSlots.end(), matchesGetDimPrefix);
        if (lookup != clvSlots.end()) {
            if (lookup + 1 != clvSlots.end() && matchesGetDimPrefix(lookup[1])) ++lookup;
            out.clientLevelGetDimensionSlot = static_cast<int>(lookup - clvSlots.begin());
            out.clientLevelGetDimensionVa   = *lookup;
        } else if (!out.clientLevelGetDimensionVa && !clvSlots.empty()) {
            out.notes.push_back("ClientLevel::getDimension: no matching forwarding prefix");
        }
        if (auto offsets = dimensionOffsets(out.clientLevelGetDimensionVa, false))
            std::tie(out.levelDimensionMgrPtrOff, out.levelDimensionMgrSubOff) = *offsets;
        auto stride = [&](uint32_t id, char const* name) {
            std::set<int> candidates;
            for (auto [key, va] : fusedTextHits.componentHashes) {
                if (key != id) continue;
                if (int value = componentStride(img, va); value > 0) candidates.insert(value);
            }
            if (candidates.size() == 1) return *candidates.begin();
            out.notes.push_back(std::string(name) + ": dense stride candidates=" + std::to_string(candidates.size()));
            return -1;
        };
        out.dimensionWaitComponentStride =
            stride(kLocalPlayerDimensionWaitComponentId, "LocalPlayerDimensionWaitComponent");
        out.userEntityIdComponentStride = stride(kUserEntityIdentifierComponentId, "UserEntityIdentifierComponent");
        resolveUuidLookup(img, out, slvSlots, fusedTextHits.componentHashes);
        resolveDimensionRequest(img, out, ctx.getSlots("ServerPlayer"), slvSlots);
    }
    // B0t) Dimension::getTimeOfDay(int, float). Optional: a miss is a note.
    // Unique Dimension vtable slot converting tick time into sky phase via `movz w?, #24000`,
    // `fdiv s...`, and `fmov s?, #0.25`.
    {
        auto const&      dimSlots = ctx.getSlots("Dimension");
        std::vector<int> cands;
        for (size_t i = 0; i < dimSlots.size(); ++i) {
            uintptr_t const fn = dimSlots[i];
            if (!img.isText(fn)) continue;
            auto const [sz, ins, cnt] = img.getFuncInsns(fn, 64u);
            (void)sz;
            if (ins == nullptr || cnt < 8u) continue;
            constexpr uint32_t        kInv24000Bits = 0x382ec33eu;
            bool                      has24000      = false;
            bool                      hasFdiv       = false;
            bool                      hasFmul       = false;
            bool                      hasInv24000   = false;
            bool                      hasFmov025    = false;
            std::array<uintptr_t, 32> pages{};
            std::array<uint32_t, 32>  wVal{};
            for (size_t j = 0; j < cnt; ++j) {
                uint32_t const  w  = ins[j];
                uintptr_t const pc = fn + j * 4u;
                if (auto const mz = decMovzW(w)) {
                    if (mz->imm16 == 24000u) has24000 = true;
                    if (mz->rd < 31u) wVal[mz->rd] = mz->imm16;
                } else if ((w & 0xffe00000u) == 0x52a00000u) { // movz wD, #imm16, lsl #16
                    if (auto const rd = w & 31u; rd < 31u) wVal[rd] = ((w >> 5) & 0xffffu) << 16;
                } else if ((w & 0xffe00000u) == 0x72800000u) { // movk wD, #imm16
                    if (auto const rd = w & 31u; rd < 31u) wVal[rd] = (wVal[rd] & 0xffff0000u) | ((w >> 5) & 0xffffu);
                } else if ((w & 0xffe00000u) == 0x72a00000u) { // movk wD, #imm16, lsl #16
                    if (auto const rd = w & 31u; rd < 31u)
                        wVal[rd] = (wVal[rd] & 0x0000ffffu) | (((w >> 5) & 0xffffu) << 16);
                } else if (auto const ap = decAdrp(w, pc)) {
                    if (ap->rd < 31u) pages[ap->rd] = ap->page;
                } else if (auto const ld = decLdrSUimm(w)) {
                    if (ld->rn < 31u && pages[ld->rn] != 0) {
                        uintptr_t const addr = pages[ld->rn] + static_cast<uintptr_t>(ld->off);
                        if (img.isReadableAddr(addr, sizeof(uint32_t)) && img.readRelroU32(addr) == kInv24000Bits)
                            hasInv24000 = true;
                    }
                } else if ((w & 0xff000000u) == 0x1c000000u) { // ldr sRt, [pc, #imm]
                    uintptr_t const addr =
                        static_cast<uintptr_t>(static_cast<int64_t>(pc) + signExt((w >> 5) & 0x7ffffu, 19) * 4);
                    if (img.isReadableAddr(addr, sizeof(uint32_t)) && img.readRelroU32(addr) == kInv24000Bits)
                        hasInv24000 = true;
                } else if ((w & 0xfffffc00u) == 0x1e270000u) { // fmov sD, wN
                    if (auto const rn = (w >> 5) & 31u; rn < 31u && wVal[rn] == kInv24000Bits) hasInv24000 = true;
                }
                if (isFdivS(w)) hasFdiv = true;
                if (isFmulS(w)) hasFmul = true;
                if (isFmovS0_25(w & ~0x00100000u)) hasFmov025 = true;
                if (w == kInsnRet && j > 2u) break;
            }
            if (has24000 && (hasFdiv || (hasFmul && hasInv24000)) && hasFmov025) cands.push_back(static_cast<int>(i));
        }
        if (cands.size() == 1u) {
            out.dimensionGetTimeOfDaySlot = cands[0];
            out.dimensionGetTimeOfDayVa   = dimSlots[static_cast<size_t>(cands[0])];
        } else if (!dimSlots.empty()) {
            out.notes.push_back("Dimension::getTimeOfDay: expected 1 candidate, got " + std::to_string(cands.size()));
        }
    }

    // Height range resolution uses both Dimension anchors when available.
    resolveRegistryAnchors(ctx);
    resolveCustomBlockAnchors(ctx);

    // B0e) TheEndDimension::mEndDragonFight and TheEndDimension::tick. Optional: misses are notes.
    // mEndDragonFight offset is the `ldr xR, [xSelf, #off]` preceding the `"DragonFight"` string
    // xref in TheEndDimension::deserialize. TheEndDimension::tick is the unique overridden slot
    // that calls its super Dimension::slot[i], loads mEndDragonFight later in the body (not
    // immediately after the super call like deserialize/serialize), and does not store to it (unlike
    // init).
    {
        auto const& endSlots = ctx.getSlots("TheEndDimension");
        auto const& dimSlots = ctx.getSlots("Dimension");
        if (!endSlots.empty() && !dimSlots.empty()) {
            auto const note = [&](std::string why) { out.notes.push_back("TheEndDimension: " + std::move(why)); };

            std::vector<uintptr_t> dfVas;
            if (auto it = exactCache.find("DragonFight"); it != exactCache.end()) dfVas = it->second;
            auto const isDfVa = [&](uintptr_t va) { return std::find(dfVas.begin(), dfVas.end(), va) != dfVas.end(); };

            std::vector<int32_t> dfOffs;
            for (size_t i = 0; i < endSlots.size(); ++i) {
                uintptr_t const fn = endSlots[i];
                if (!img.isText(fn)) continue;
                if (i < dimSlots.size() && dimSlots[i] == fn) continue;
                auto const [sz, ins, cnt] = img.getFuncInsns(fn, 96u);
                (void)sz;
                if (ins == nullptr || cnt < 8u) continue;
                size_t dfRefIdx = cnt;
                for (size_t j = 0; j + 1u < cnt; ++j) {
                    auto const ap = decAdrp(ins[j], fn + j * 4u);
                    if (!ap) continue;
                    for (size_t k = j + 1u; k <= j + 2u && k < cnt; ++k) {
                        auto const ad = decAddXUimm(ins[k]);
                        if (ad && ad->rn == ap->rd && isDfVa(ap->page + static_cast<uintptr_t>(ad->imm))) {
                            dfRefIdx = j;
                            break;
                        }
                    }
                    if (dfRefIdx < cnt) break;
                }
                if (dfRefIdx >= cnt) continue;

                uint8_t selfReg = 0;
                for (size_t j = 0; j < dfRefIdx; ++j) {
                    if (auto const mv = decMovXReg(ins[j]); mv && mv->src == 0) selfReg = mv->dst;
                    if (auto const ld = decLdrXUimm(ins[j]);
                        ld && (ld->rn == selfReg || ld->rn == 0) && ld->off >= 0x100) {
                        dfOffs.push_back(ld->off);
                    }
                }
            }
            std::sort(dfOffs.begin(), dfOffs.end());
            dfOffs.erase(std::unique(dfOffs.begin(), dfOffs.end()), dfOffs.end());
            if (dfOffs.size() == 1u) {
                out.theEndDimensionDragonFightOff = dfOffs[0];
            } else {
                note("expected 1 DragonFight offset, got " + std::to_string(dfOffs.size()));
            }

            if (out.theEndDimensionDragonFightOff >= 0) {
                std::vector<int> tickCands;
                size_t const     nSlots = std::min(endSlots.size(), dimSlots.size());
                for (size_t i = 0; i < nSlots; ++i) {
                    uintptr_t const fn  = endSlots[i];
                    uintptr_t const dfn = dimSlots[i];
                    if (!img.isText(fn) || !img.isText(dfn) || fn == dfn) continue;
                    auto const [sz, ins, cnt] = img.getFuncInsns(fn, 320u);
                    (void)sz;
                    if (ins == nullptr || cnt < 24u) continue;
                    size_t superIdx = cnt;
                    for (size_t j = 0; j < std::min<size_t>(cnt, 36u); ++j) {
                        auto const call = decBBl(ins[j], fn + j * 4u);
                        if (call && call->isBl && img.resolveVeneer(call->target) == dfn) {
                            superIdx = j;
                            break;
                        }
                    }
                    if (superIdx >= cnt) continue;

                    bool hasEarlyLoad = false;
                    bool hasLateLoad  = false;
                    bool hasStore     = false;
                    for (size_t j = 0; j < cnt; ++j) {
                        if (auto const st = decStrXUimm(ins[j]); st && st->off == out.theEndDimensionDragonFightOff) {
                            hasStore = true;
                        }
                        if (auto const ld = decLdrXUimm(ins[j]);
                            ld && ld->off == out.theEndDimensionDragonFightOff) {
                            if (j > superIdx && j < superIdx + 16u) hasEarlyLoad = true;
                            else if (j >= superIdx + 16u) hasLateLoad = true;
                        }
                        if (ins[j] == kInsnRet && j > superIdx + 4u) break;
                    }
                    if (hasLateLoad && !hasEarlyLoad && !hasStore) tickCands.push_back(static_cast<int>(i));
                }
                if (tickCands.size() == 1u) {
                    out.theEndDimensionTickSlot = tickCands[0];
                    out.theEndDimensionTickVa   = endSlots[static_cast<size_t>(tickCands[0])];
                } else {
                    note("expected 1 tick override, got " + std::to_string(tickCands.size()));
                }
            }
        }
    }

    // B0r) LevelRendererPlayer::tickRain. Optional: a miss is a note.
    // Unique LevelRendererPlayer vtable slot referencing `"ambient.weather.rain"`.
    {
        std::vector<uintptr_t> rainVas;
        if (auto it = exactCache.find("ambient.weather.rain"); it != exactCache.end()) rainVas = it->second;
        auto const isRainVa = [&](uintptr_t va) {
            return std::find(rainVas.begin(), rainVas.end(), va) != rainVas.end();
        };
        std::vector<int> cands;
        if (!rainVas.empty()) {
            for (size_t i = 0; i < lrpSlots.size(); ++i) {
                uintptr_t const fn = lrpSlots[i];
                if (!img.isText(fn)) continue;
                auto const [sz, ins, cnt] = img.getFuncInsns(fn, 512u);
                (void)sz;
                if (ins == nullptr || cnt < 8u) continue;
                bool matched = false;
                for (size_t j = 0; j + 1u < cnt; ++j) {
                    auto const ap = decAdrp(ins[j], fn + j * 4u);
                    if (!ap) continue;
                    for (size_t k = j + 1u; k <= j + 2u && k < cnt; ++k) {
                        auto const ad = decAddXUimm(ins[k]);
                        if (ad && ad->rn == ap->rd && isRainVa(ap->page + static_cast<uintptr_t>(ad->imm))) {
                            matched = true;
                            break;
                        }
                    }
                    if (matched) break;
                }
                if (matched) cands.push_back(static_cast<int>(i));
            }
        }
        if (cands.size() == 1u) {
            out.lrpTickRainSlot = cands[0];
            out.lrpTickRainVa   = lrpSlots[static_cast<size_t>(cands[0])];
        } else if (!lrpSlots.empty()) {
            out.notes.push_back(
                "LevelRendererPlayer::tickRain: expected 1 candidate, got " + std::to_string(cands.size())
            );
        }
    }

    // B0b) DimensionTypeComponent getter, int(Actor*). Optional: a miss disables
    // dimension reads rather than failing anchor resolution. The 12-byte body
    // `ldr x9,[x0,#0x10]; mov w10,#0x3816; movk w10,#0xaf99,lsl #16` sits at function+8 on
    // 1.26.60.4 and is followed within a few instructions by `ldr w0,[x8,x9,lsl #2]` ... `ret`.
    // The scale is a match only (the reader calls the function; it does not recompute the stride).
    // Missing the component aborts, so the caller probes the layout and skips the call until ready.
    {
        // ldr w0, [x8, x9, lsl #2]  (0xB8697900; Rm = x9, option = 011, S = 0)
        constexpr uint32_t            kLdrW0Indexed = 0xB8697900u;
        std::vector<uintptr_t> const& hits          = fusedTextHits.dimTypePatHits;
        auto const                    reject        = [&](std::string why) {
            out.notes.push_back("DimensionTypeComponent getter: " + std::move(why));
        };
        std::vector<uintptr_t> valid;
        for (uintptr_t hit : hits) {
            if (hit < img.textRange.start + 8u || ((hit - 8u) & 3u) != 0u) continue;
            uintptr_t const fn    = hit - 8u;
            auto const [ins, cnt] = img.getInsns(fn, 1u);
            // paciasp, or stp x29, x30, [sp, #-16]! (0xA9BF7BFD) — both open the 1.26.60.4 prologue.
            auto const stp        = (cnt == 1u) ? decStpXPreIndex(ins[0]) : std::nullopt;
            bool const prologueOk = cnt == 1u
                                 && (ins[0] == 0xD503233Fu
                                     || (stp && stp->rt1 == 29 && stp->rt2 == 30 && stp->rn == 31 && stp->off == -16));
            bool indexed = false;
            bool rets    = false;
            if (prologueOk) {
                // The indexed load sits at +0xbc..+0xd0 and ret further on (pattern ends at +20).
                auto const [body, bodyCnt] = img.getInsns(fn + 20u, 64u);
                for (size_t j = 0; body && j < bodyCnt; ++j) {
                    if (body[j] == kLdrW0Indexed) indexed = true;
                    if (body[j] == kInsnRet) {
                        rets = true;
                        break;
                    }
                }
            }
            size_t const fsz = img.funcSize(fn);
            if (!prologueOk || !indexed || !rets) continue;
            if (fsz != 0 && (fsz < 0x80u || fsz > 0x140u)) continue;
            valid.push_back(fn);
        }
        if (valid.size() != 1u) {
            reject("expected 1 valid candidate from " + std::to_string(hits.size()) + " pattern hits, got "
                   + std::to_string(valid.size()));
        } else {
            out.dimensionTypeGetterVa = valid[0];
        }
    }
}

} // namespace playback::platform::android::anchors_detail
