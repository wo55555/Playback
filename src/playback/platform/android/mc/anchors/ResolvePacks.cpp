#include "playback/platform/android/mc/anchors/ResolveInternal.h"

#include "playback/platform/android/mc/anchors/Arm64Decode.h"
#include "playback/platform/android/mc/anchors/PacketAnchors.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace playback::platform::android::anchors_detail {

namespace {

struct RprSlotInfo {
    size_t               size                   = 0;
    bool                 hasAnyIndirectBranch   = false;
    bool                 readsX1BeforeFirstCall = false;
    bool                 readsX2BeforeFirstCall = false;
    bool                 removesWorldSource     = false;
    int                  blCount                = 0;
    std::vector<int>     blrSlots;
    std::vector<int>     brSlots;
    std::vector<int32_t> x0ThisAddOffs;
};

[[nodiscard]] std::set<int> resolveBindPmfVtableSlot(
    RuntimeImage const&           img,
    std::vector<uintptr_t> const& bindVts,
    std::vector<uintptr_t> const& bindXrefs,
    size_t                        targetSlotCount
) {
    struct StackLoc {
        bool    valid = false;
        bool    isFp  = false;
        int32_t disp  = 0;
    };
    struct PageVal {
        bool      valid = false;
        uintptr_t page  = 0;
    };

    std::set<int> slots;
    for (uintptr_t adrpPc : bindXrefs) {
        auto const [fStart, fEnd] = img.funcBounds(adrpPc);
        if (!img.isText(fStart) || fEnd <= fStart || (fEnd - fStart) < 0x200u) continue;

        auto const [hdrIns, hdrCnt] = img.getInsns(adrpPc, 16u);
        if (!hdrIns || hdrCnt < 2u) continue;
        auto const ad0 = decAdrp(hdrIns[0], adrpPc);
        if (!ad0) continue;

        int vptrReg = -1;
        for (size_t k = 1u; k < hdrCnt; ++k) {
            auto const ad1 = decAddXUimm(hdrIns[k]);
            if (ad1 && ad1->rn == ad0->rd) {
                uintptr_t const candVa = ad0->page + static_cast<uintptr_t>(ad1->imm);
                if (std::find(bindVts.begin(), bindVts.end(), candVa) != bindVts.end()) {
                    vptrReg = static_cast<int>(ad1->rd);
                    break;
                }
            }
            if (auto const otherAd = decAdrp(hdrIns[k], adrpPc + k * 4u); otherAd && otherAd->rd == ad0->rd) {
                break;
            }
        }
        if (vptrReg < 0) continue;

        uintptr_t const scanStart = ((fEnd - fStart) <= 0x4000u)
                                      ? fStart
                                      : std::max(fStart, adrpPc - std::min<uintptr_t>(adrpPc - fStart, 0x800u));
        uintptr_t const scanEnd   = std::min(fEnd, adrpPc + 0x100u);
        size_t const    scanCnt   = static_cast<size_t>((scanEnd - scanStart) / 4u);
        auto const [ins, insCnt]  = img.getInsns(scanStart, scanCnt);
        if (!ins || insCnt == 0) continue;

        std::array<StackLoc, 32>  stackReg{};
        std::array<PageVal, 32>   pageReg{};
        std::array<uintptr_t, 32> qRodata{};
        stackReg[31] = StackLoc{true, false, 0};
        stackReg[29] = StackLoc{true, true, 0};

        auto pmfKey = [](bool isFp, int32_t disp) noexcept {
            return (static_cast<uint64_t>(isFp ? 1u : 0u) << 32) | static_cast<uint32_t>(disp);
        };
        std::unordered_map<uint64_t, uintptr_t> pmfStores;
        StackLoc                                objLoc{};

        for (size_t i = 0u; i < insCnt; ++i) {
            uintptr_t const pc = scanStart + i * 4u;
            uint32_t const  w  = ins[i];

            if (auto const br = decBBl(w, pc); br && br->isBl) {
                if (objLoc.valid) break;
                pageReg.fill(PageVal{});
                qRodata.fill(0);
                for (size_t r = 0u; r < 19u; ++r) {
                    stackReg[r].valid = false;
                }
                continue;
            }
            if (auto const ad = decAdrp(w, pc)) {
                pageReg[ad->rd]        = PageVal{true, ad->page};
                stackReg[ad->rd].valid = false;
                continue;
            }
            if (auto const add = decAddXUimm(w)) {
                if (add->rn == 31u || (add->rn < 31u && stackReg[add->rn].valid)) {
                    StackLoc const& base = stackReg[add->rn];
                    stackReg[add->rd]    = StackLoc{true, base.isFp, base.disp + add->imm};
                } else if (add->rd < 31u) {
                    stackReg[add->rd].valid = false;
                }
                if (add->rd < 31u) pageReg[add->rd].valid = false;
                continue;
            }
            if (auto const sub = decSubXUimm(w)) {
                if (sub->rn == 31u || (sub->rn < 31u && stackReg[sub->rn].valid)) {
                    StackLoc const& base = stackReg[sub->rn];
                    stackReg[sub->rd]    = StackLoc{true, base.isFp, base.disp - sub->imm};
                } else if (sub->rd < 31u) {
                    stackReg[sub->rd].valid = false;
                }
                if (sub->rd < 31u) pageReg[sub->rd].valid = false;
                continue;
            }
            if (auto const mv = decMovXReg(w)) {
                if (mv->dst < 31u) {
                    stackReg[mv->dst]      = (mv->src < 31u) ? stackReg[mv->src] : StackLoc{};
                    pageReg[mv->dst].valid = false;
                }
                continue;
            }
            if (auto const lq = decLdrQUimm(w)) {
                if (lq->rn < 31u && pageReg[lq->rn].valid) {
                    uintptr_t const va = pageReg[lq->rn].page + static_cast<uintptr_t>(lq->off);
                    qRodata[lq->rt]    = img.isRodata(va) ? va : 0;
                } else {
                    qRodata[lq->rt] = 0;
                }
                continue;
            }
            if (auto const sq = decStrQUimm(w) ? decStrQUimm(w) : decSturQ(w)) {
                if (qRodata[sq->rt] != 0 && stackReg[sq->rn].valid) {
                    StackLoc const& base                              = stackReg[sq->rn];
                    pmfStores[pmfKey(base.isFp, base.disp + sq->off)] = qRodata[sq->rt];
                }
                continue;
            }
            if (pc > adrpPc && !objLoc.valid) {
                if (auto const sx = decStrXUimm(w) ? decStrXUimm(w) : decSturX(w);
                    sx && static_cast<int>(sx->rt) == vptrReg && stackReg[sx->rn].valid) {
                    StackLoc const& base = stackReg[sx->rn];
                    objLoc               = StackLoc{true, base.isFp, base.disp + sx->off};
                    continue;
                }
            }
            if (auto const lx = decLdrXUimm(w)) {
                if (lx->rt < 31u) {
                    stackReg[lx->rt].valid = false;
                    pageReg[lx->rt].valid  = false;
                }
            } else if (auto const lw = decLdrWUimm(w)) {
                if (lw->rt < 31u) {
                    stackReg[lw->rt].valid = false;
                    pageReg[lw->rt].valid  = false;
                }
            } else if (auto const lb = decLdrbUimm(w)) {
                if (lb->rt < 31u) {
                    stackReg[lb->rt].valid = false;
                    pageReg[lb->rt].valid  = false;
                }
            }
        }

        if (!objLoc.valid) continue;
        auto const it = pmfStores.find(pmfKey(objLoc.isFp, objLoc.disp + 8));
        if (it == pmfStores.end()) continue;
        uintptr_t const pmfVa = it->second;
        if (!img.isReadableAddr(pmfVa, 16u)) continue;

        int64_t pmf[2] = {0, 0};
        std::memcpy(pmf, reinterpret_cast<void const*>(pmfVa), sizeof(pmf));
        if ((pmf[1] & 1) == 1 && pmf[0] >= 0 && (pmf[0] % 8) == 0) {
            size_t const slot = static_cast<size_t>(pmf[0] / 8);
            if (slot < targetSlotCount) {
                slots.insert(static_cast<int>(slot));
            }
        }
    }
    return slots;
}

[[nodiscard]] RprSlotInfo analyzeRprSlot(RuntimeImage const& img, uintptr_t fn, size_t rprSlotCount) {
    RprSlotInfo info;
    if (!img.isText(fn) || img.isPltStub(fn)) return info;
    auto const [sz, ins, cnt] = img.getFuncInsns(fn, 512u);
    info.size                 = sz;
    if (!ins || cnt == 0) return info;

    std::array<bool, 32> isThis{};
    std::array<bool, 32> isVptr{};
    std::array<int, 32>  loadedSlot{};
    isThis[0] = true;
    loadedSlot.fill(-1);
    bool seenCall = false;
    int32_t firstFieldOff = -1;
    bool hasTwoFields = false;
    bool worldOrigin = false;
    bool seenBlr = false;

    auto clearScratch = [&]() {
        for (unsigned r = 0; r < 19u; ++r) {
            isThis[r]     = false;
            isVptr[r]     = false;
            loadedSlot[r] = -1;
        }
    };

    for (size_t i = 0u; i < cnt; ++i) {
        uint32_t const  w  = ins[i];
        uintptr_t const pc = fn + i * 4u;

        if (w == 0x528000c2u) worldOrigin = true; // mov w2, #6 (PackOrigin::World)
        if (!seenCall && (w & 0x7e00001fu) == 0x34000001u) info.readsX1BeforeFirstCall = true; // cbz/cbnz x1/w1
        if (auto const br = decBBl(w, pc); br && br->isBl) {
            ++info.blCount;
            if (seenBlr && worldOrigin && hasTwoFields) info.removesWorldSource = true;
            seenCall = true;
            clearScratch();
            continue;
        }
        if (auto const br = decBrBlr(w)) {
            info.hasAnyIndirectBranch = true;
            int const slot            = loadedSlot[br->rn];
            if (slot >= 0 && static_cast<size_t>(slot) < rprSlotCount) {
                if (br->isBlr) {
                    info.blrSlots.push_back(slot);
                } else {
                    info.brSlots.push_back(slot);
                }
            }
            if (br->isBlr) {
                seenBlr = true;
                seenCall = true;
                clearScratch();
            }
            continue;
        }
        if (auto const mv = decMovXReg(w)) {
            if (!seenCall && mv->src == 1u) info.readsX1BeforeFirstCall = true;
            if (!seenCall && mv->src == 2u) info.readsX2BeforeFirstCall = true;
            if (mv->dst < 31u) {
                isThis[mv->dst]     = (mv->src < 31u && isThis[mv->src]);
                isVptr[mv->dst]     = false;
                loadedSlot[mv->dst] = -1;
            }
            continue;
        }
        if (auto const ld = decLdrXUimm(w)) {
            if (!seenCall && ld->rn == 1u) info.readsX1BeforeFirstCall = true;
            if (!seenCall && ld->rn == 2u) info.readsX2BeforeFirstCall = true;
            if (ld->rt < 31u) {
                if (ld->off > 0 && isThis[ld->rn]) {
                    if (firstFieldOff < 0) firstFieldOff = ld->off;
                    else if (ld->off != firstFieldOff) hasTwoFields = true;
                }
                if (ld->off == 0 && ld->rn < 31u && isThis[ld->rn]) {
                    isVptr[ld->rt]     = true;
                    isThis[ld->rt]     = false;
                    loadedSlot[ld->rt] = -1;
                } else if (ld->rn < 31u && isVptr[ld->rn] && (ld->off % 8) == 0
                           && static_cast<size_t>(ld->off / 8) < rprSlotCount) {
                    loadedSlot[ld->rt] = ld->off / 8;
                    isVptr[ld->rt]     = false;
                    isThis[ld->rt]     = false;
                } else {
                    isThis[ld->rt]     = false;
                    isVptr[ld->rt]     = false;
                    loadedSlot[ld->rt] = -1;
                }
            }
            continue;
        }
        if (auto const add = decAddXUimm(w)) {
            if (!seenCall && add->rn == 1u) info.readsX1BeforeFirstCall = true;
            if (!seenCall && add->rn == 2u) info.readsX2BeforeFirstCall = true;
            if (add->rd == 0u && add->rn < 31u && isThis[add->rn] && add->imm >= 0x40 && add->imm < 0x400) {
                if (std::find(info.x0ThisAddOffs.begin(), info.x0ThisAddOffs.end(), add->imm)
                    == info.x0ThisAddOffs.end()) {
                    info.x0ThisAddOffs.push_back(add->imm);
                }
            }
            if (add->rd < 31u) {
                isThis[add->rd]     = false;
                isVptr[add->rd]     = false;
                loadedSlot[add->rd] = -1;
            }
            continue;
        }
        if (auto const st = decStrXUimm(w)) {
            if (!seenCall && st->rt == 1u) info.readsX1BeforeFirstCall = true;
            if (!seenCall && st->rt == 2u) info.readsX2BeforeFirstCall = true;
        }
    }
    return info;
}

// Check sources before destinations: even `ldr x8, [x8]` consumes the incoming x8.
[[nodiscard]] bool rprMayReadX8(uint32_t w) noexcept {
    uint32_t const rt = w & 31u;
    uint32_t const rn = (w >> 5) & 31u;
    uint32_t const rm = (w >> 16) & 31u;
    if ((w & 0x0A000000u) == 0x08000000u) { // Load/store
        bool const pair = (w & 0x38000000u) == 0x28000000u;
        if (rn == 8u || ((w & 0x3B200C00u) == 0x38200800u && rm == 8u)) return true;
        return !(w & 0x04400000u) && (rt == 8u || (pair && ((w >> 10) & 31u) == 8u));
    }
    if ((w & 0x0E000000u) == 0x0A000000u) { // Register arithmetic, including MOV
        return rn == 8u || rm == 8u || ((w & 0x1F000000u) == 0x1B000000u && ((w >> 10) & 31u) == 8u);
    }
    if ((w & 0x1C000000u) == 0x10000000u) { // Immediate arithmetic, ADR(P), wide moves
        if ((w & 0x1F800000u) == 0x12800000u) return (w & 0x60000000u) == 0x60000000u && rt == 8u; // MOVK
        return (w & 0x1F000000u) != 0x10000000u && rn == 8u;
    }
    if (auto const br = decBrBlr(w)) return br->rn == 8u;
    return (w & 0xFFFFF01Fu) != 0xD503201Fu && (w & 0xFFF00000u) != 0xD5300000u; // Hints / MRS
}

[[nodiscard]] bool matchesRprPackLookup(RuntimeImage const& img, uintptr_t target, bool inlined) {
    if (!img.isText(target) || img.isPltStub(target)) return false;
    auto const [size, ins, count] = img.getFuncInsns(target, 256u);
    if (!ins || !count) return false;

    // Merge possible register values at branch targets. The empty-vector exit can
    // reach the shared epilogue with x8 still live, unlike the comparison loop.
    struct State {
        uint32_t               unknown = 0, zero = 0, one = 0, origin = 0;
        bool                   liveX8 = false;
        std::optional<int64_t> x1Off;
    };
    std::vector<State>  states(count);
    std::vector<size_t> pending{0};
    states[0]  = {0x7FFFFFFFu, 0x80000000u, 0, inlined ? 0u : 1u << 3, true, 0}; // WZR is always zero.
    auto merge = [&](size_t i, State const& s) {
        if (i >= count) return false;
        auto& d = states[i];
        // Every reachable state contains WZR. Keep an offset only if all incoming paths agree.
        if (!d.zero) d.x1Off = s.x1Off;
        bool const lostX1 = d.x1Off && d.x1Off != s.x1Off;
        if ((s.unknown & ~d.unknown) || (s.zero & ~d.zero) || (s.one & ~d.one) || (s.origin & ~d.origin)
            || (s.liveX8 && !d.liveX8) || lostX1) {
            if (lostX1) d.x1Off.reset();
            d.unknown |= s.unknown;
            d.zero    |= s.zero;
            d.one     |= s.one;
            d.origin  |= s.origin;
            d.liveX8  |= s.liveX8;
            pending.push_back(i);
        }
        return true;
    };
    bool uuid = false, origin = false, returnsZero = false, returnsOne = false;
    while (!pending.empty()) {
        size_t const i = pending.back();
        pending.pop_back();
        State          s = states[i];
        uint32_t const w = ins[i];
        if (w == kInsnRet) {
            if (s.unknown & 1u) return false;
            returnsZero |= (s.zero & 1u) != 0;
            returnsOne  |= (s.one & 1u) != 0;
            continue;
        }
        auto const direct = decBBl(w, i * 4u);
        if (direct && !direct->isBl) {
            if (!merge(direct->target / 4u, s)) return false;
            continue;
        }
        bool const cb = (w & 0x7E000000u) == 0x34000000u, tb = (w & 0x7E000000u) == 0x36000000u;
        if (cb || tb || (w & 0xFF000010u) == 0x54000000u) {
            if (s.liveX8 && (cb || tb) && (w & 31u) == 8u) return false;
            auto const delta = tb ? signExt((w >> 5) & 0x3FFFu, 14) : signExt((w >> 5) & 0x7FFFFu, 19);
            if (!merge(i + delta, s) || !merge(i + 1u, s)) return false;
            continue;
        }
        if (auto const br = decBrBlr(w); br && !br->isBlr) return false;
        if (s.liveX8 && !direct && rprMayReadX8(w)) return false;
        if (auto ld = decLdpXSigned(w); ld && ld->rn == 1u && ld->off == 0) uuid = true;
        auto const byte = decLdrbUimm(w);
        auto const rn   = (w >> 5) & 31u;
        auto const cmp  = w & 0xFFE0FC1Fu; // CMP Wn, Wm [UXTB], with origin on either side.
        if ((cmp == 0x6B00001Fu || cmp == 0x6B20001Fu) && (s.origin & ((1u << rn) | (1u << ((w >> 16) & 31u))))) {
            origin = true;
        }

        uint32_t const writes = overwrittenGpRegMask(w);
        if (s.x1Off && (writes & (1u << 1))) {
            if (rn == 1u && (w & 0x3FA00400u) == 0x38000400u && (w & 31u) != 1u) { // Pre/post-index LDR/STR
                *s.x1Off += signExt((w >> 12) & 0x1FFu, 9);
            } else if (rn == 1u && (w & 0xBF800000u) == 0x91000000u) { // ADD/SUB X1, X1, #imm
                int64_t const imm  = ((w >> 10) & 0xFFFu) << ((w & 0x00400000u) ? 12 : 0);
                *s.x1Off          += (w & 0x40000000u) ? -imm : imm;
            } else {
                s.x1Off.reset(); // Includes BL/BLR.
            }
        }
        if (writes & (1u << 8)) s.liveX8 = false; // Includes caller-saved clobbers on BL/BLR.
        auto const mv       = decMovWReg(w);
        auto       transfer = [&](uint32_t mask) {
            return (mask & ~writes) | (mv && (mask & (1u << mv->src)) ? writes : 0u);
        };
        s.zero   = transfer(s.zero);
        s.one    = transfer(s.one);
        s.origin = transfer(s.origin);
        if (inlined && byte && byte->rn == 2u && !byte->off) s.origin |= writes;
        if (mv) {
            s.unknown = transfer(s.unknown);
        } else if ((w & 0xFFFF0FE0u) == 0x1A9F07E0u) { // CSET Wd, cond
            s.unknown &= ~writes;
            s.zero    |= writes;
            s.one     |= writes;
        } else if (auto const mz = decMovzW(w); mz && mz->imm16 <= 1u) {
            s.unknown                    &= ~writes;
            (mz->imm16 ? s.one : s.zero) |= writes;
        } else {
            s.unknown |= writes;
        }
        if (!merge(i + 1u, s)) return false;
    }
    if (!(uuid && origin && returnsZero && returnsOne)) return false;
    // Check mAnyVersion after convergence: a later predecessor can invalidate an earlier x1 offset.
    // Inline bodies may advance PackIdVersion by 0x18 before LDURB [x1, #-1]. Outlined ones take SemVersion in x2.
    for (size_t i = 0; i < count; ++i) {
        auto const& s = states[i];
        if (!s.zero) continue;
        uint32_t const w    = ins[i];
        auto const     byte = decLdrbUimm(w);
        if (!inlined) {
            if (byte && byte->rn == 2u && byte->off == 7) return true;
        } else if (s.x1Off) {
            if (byte && byte->rn == 1u && *s.x1Off + byte->off == 0x17) return true;
            if ((w & 0xFFE00C00u) == 0x38400000u && ((w >> 5) & 31u) == 1u
                && *s.x1Off + signExt((w >> 12) & 0x1FFu, 9) == 0x17)
                return true;
        }
    }
    return false;
}

[[nodiscard]] bool matchesRprIsResourcePackLoaded(RuntimeImage const& img, uintptr_t fn) {
    if (!img.isText(fn) || img.isPltStub(fn)) return false;
    auto const [size, ins, count] = img.getFuncInsns(fn, 6u);
    bool packs = false, origin = false, version = false;
    for (size_t i = 0; i < count; ++i) {
        uint32_t const w = ins[i];
        if (w == 0xD503245Fu || w == 0xD503201Fu) continue; // BTI c / NOP
        if (auto ld = decLdrXUimm(w); ld && !packs && ld->rn == 0u && ld->rt == 0u && ld->off > 0) {
            packs = true;
        } else if (auto byte = decLdrbUimm(w); byte && !origin && byte->rn == 2u && byte->rt == 3u && !byte->off) {
            origin = true;
        } else if (auto add = decAddXUimm(w);
                   add && origin && !version && add->rn == 1u && add->rd == 2u && add->imm == 0x10) {
            version = true; // x2 now points past the UUID, to PackIdVersion::mVersion.
        } else {
            auto const tail = decBBl(w, fn + i * 4u);
            if (packs && origin && version && tail && !tail->isBl)
                return matchesRprPackLookup(img, tail->target, false);
            return matchesRprPackLookup(img, fn, true);
        }
    }
    return false;
}

} // namespace

void resolveResourcePackAnchors(ResolveContext& ctx) {
    auto&       img        = ctx.img;
    auto&       out        = ctx.out;
    auto const& ciSlots    = ctx.getSlots("ClientInstance");
    auto const& mgSlots    = ctx.getSlots("MinecraftGame");
    auto const& rprBindVts = ctx.rprBindVts;

    // A5.6) ResourcePackRepository & accessors (optional)
    {
        if (!rprBindVts.empty() && !mgSlots.empty()) {
            auto const bindXrefs   = ctx.collectXrefs(rprBindVts);
            auto const mgSlotCands = resolveBindPmfVtableSlot(img, rprBindVts, bindXrefs, mgSlots.size());
            if (mgSlotCands.size() == 1u) {
                int const       slot = *mgSlotCands.begin();
                uintptr_t const fn   = mgSlots[static_cast<size_t>(slot)];
                if (img.isText(fn)) {
                    out.mgGetResourcePackRepoSlot = slot;
                    out.mgGetResourcePackRepoVa   = fn;
                    auto const [ins2, cnt2]       = img.getInsns(fn, 2u);
                    if (cnt2 == 2u && ins2[1] == kInsnRet) {
                        if (auto const d0 = decLdrXUimm(ins2[0]); d0 && d0->rt == 0u && d0->rn == 0u) {
                            out.mgResourcePackRepoOff = d0->off;
                        }
                    }
                    if (out.mgResourcePackRepoOff < 0) {
                        out.notes.push_back("MinecraftGame::mResourcePackRepository offset not decoded");
                    }
                }
            } else {
                out.notes.push_back(
                    "MinecraftGame::getResourcePackRepository: expected 1 slot, got "
                    + std::to_string(mgSlotCands.size())
                );
            }
        } else {
            out.notes.push_back("MinecraftGame::getResourcePackRepository: bind RTTI vtable absent");
        }

        if (out.mgGetResourcePackRepoSlot >= 0 && out.ciMinecraftGameOff >= 0 && !ciSlots.empty()) {
            int32_t const    wantVoff = out.mgGetResourcePackRepoSlot * 8;
            std::vector<int> ciCands;
            for (size_t idx = 0u; idx < ciSlots.size(); ++idx) {
                uintptr_t const fn = ciSlots[idx];
                if (!img.isText(fn)) continue;
                auto const [ins4, cnt4] = img.getInsns(fn, 4u);
                if (cnt4 != 4u) continue;
                auto const d0 = decLdrXUimm(ins4[0]);
                auto const d1 = decLdrXUimm(ins4[1]);
                auto const d2 = decLdrXUimm(ins4[2]);
                auto const b3 = decBrBlr(ins4[3]);
                if (d0 && d0->rt == 0u && d0->rn == 0u && d0->off == out.ciMinecraftGameOff && d1 && d1->rn == 0u
                    && d1->off == 0 && d2 && d2->rn == d1->rt && d2->off == wantVoff && b3 && !b3->isBlr
                    && b3->rn == d2->rt) {
                    ciCands.push_back(static_cast<int>(idx));
                }
            }
            if (ciCands.size() == 1u) {
                out.ciGetResourcePackRepoSlot = ciCands[0];
                out.ciGetResourcePackRepoVa   = ciSlots[static_cast<size_t>(ciCands[0])];
            } else {
                out.notes.push_back(
                    "ClientInstance::getResourcePackRepository: expected 1 slot, got " + std::to_string(ciCands.size())
                );
            }
        }

        auto const& rprSlots = ctx.getSlots("ResourcePackRepository");
        if (out.vtableResourcePackRepository != 0 && !rprSlots.empty()) {
            std::vector<RprSlotInfo> slotInfos;
            slotInfos.reserve(rprSlots.size());
            std::unordered_map<int, std::vector<int>> tailCallers;
            std::vector<int>                          loadedCands;
            for (size_t s = 0u; s < rprSlots.size(); ++s) {
                if (matchesRprIsResourcePackLoaded(img, rprSlots[s])) loadedCands.push_back(static_cast<int>(s));
                slotInfos.push_back(analyzeRprSlot(img, rprSlots[s], rprSlots.size()));
                std::set<int> uniqBr(slotInfos.back().brSlots.begin(), slotInfos.back().brSlots.end());
                for (int tgt : uniqBr) {
                    tailCallers[tgt].push_back(static_cast<int>(s));
                }
            }

            if (loadedCands.size() == 1u) {
                out.rprIsResourcePackLoadedSlot = loadedCands[0];
                out.rprIsResourcePackLoadedVa   = rprSlots[static_cast<size_t>(loadedCands[0])];
            } else {
                out.notes.push_back(
                    "ResourcePackRepository::isResourcePackLoaded: expected 1 slot, got "
                    + std::to_string(loadedCands.size())
                );
            }

            std::vector<int> refreshCands;
            for (auto const& [tgtSlot, callers] : tailCallers) {
                if (callers.size() < 2u) continue;
                int smallSingleBlr = 0;
                for (int cs : callers) {
                    auto const& ci = slotInfos[static_cast<size_t>(cs)];
                    if (ci.size > 0u && ci.size <= 0x48u && ci.blrSlots.size() == 1u) {
                        ++smallSingleBlr;
                    }
                }
                if (smallSingleBlr >= 2) {
                    refreshCands.push_back(tgtSlot);
                }
            }

            if (refreshCands.size() == 1u) {
                out.rprRefreshPacksSlot = refreshCands[0];
                out.rprRefreshPacksVa   = rprSlots[static_cast<size_t>(refreshCands[0])];

                struct WorldPackPair {
                    int     wrapperSlot  = -1;
                    int     subSlot      = -1;
                    int32_t worldPathOff = -1;
                };
                std::vector<WorldPackPair> worldPackCands;
                for (int cs : tailCallers[out.rprRefreshPacksSlot]) {
                    auto const& ci = slotInfos[static_cast<size_t>(cs)];
                    if (ci.size == 0u || ci.size > 0x48u || ci.blrSlots.size() != 1u) continue;
                    int const   subSlot = ci.blrSlots[0];
                    auto const& si      = slotInfos[static_cast<size_t>(subSlot)];
                    if (!si.readsX2BeforeFirstCall && si.x0ThisAddOffs.size() == 1u) {
                        worldPackCands.push_back(WorldPackPair{cs, subSlot, si.x0ThisAddOffs[0]});
                    }
                }
                if (worldPackCands.size() == 1u) {
                    out.rprAddWorldResourcePacksSlot = worldPackCands[0].wrapperSlot;
                    out.rprAddWorldResourcePacksVa   = rprSlots[static_cast<size_t>(worldPackCands[0].wrapperSlot)];
                    out.rprAddWorldPackSourceSlot    = worldPackCands[0].subSlot;
                    out.rprAddWorldPackSourceVa      = rprSlots[static_cast<size_t>(worldPackCands[0].subSlot)];
                    out.rprCurrentWorldPathOff       = worldPackCands[0].worldPathOff;
                } else {
                    out.notes.push_back(
                        "ResourcePackRepository::addWorldResourcePacks/addWorldPackSource: expected 1 pair, got "
                        + std::to_string(worldPackCands.size())
                    );
                }
            } else {
                out.notes.push_back(
                    "ResourcePackRepository::refreshPacks: expected 1 slot, got " + std::to_string(refreshCands.size())
                );
            }

            if (out.rprCurrentWorldPathOff >= 0) {
                std::vector<int> removeCands;
                for (size_t s = 0u; s < slotInfos.size(); ++s) {
                    auto const& si = slotInfos[s];
                    if (si.hasAnyIndirectBranch || si.x0ThisAddOffs.size() < 2u) continue;
                    if (std::find(si.x0ThisAddOffs.begin(), si.x0ThisAddOffs.end(), out.rprCurrentWorldPathOff)
                        != si.x0ThisAddOffs.end()) {
                        removeCands.push_back(static_cast<int>(s));
                    }
                }
                // Older repositories remove the world source and tail-call refreshPacks.
                if (removeCands.empty()) {
                    for (int cs : tailCallers[out.rprRefreshPacksSlot]) {
                        auto const& ci = slotInfos[static_cast<size_t>(cs)];
                        if (cs == out.rprAddWorldResourcePacksSlot || (ci.size <= 0x48u && ci.blrSlots.size() == 1u))
                            continue;
                        if (ci.removesWorldSource && !ci.readsX1BeforeFirstCall && ci.blCount == 1)
                            removeCands.push_back(cs);
                    }
                }
                if (removeCands.size() == 1u) {
                    out.rprRemovePacksLoadedFromWorldSlot = removeCands[0];
                    out.rprRemovePacksLoadedFromWorldVa   = rprSlots[static_cast<size_t>(removeCands[0])];
                } else {
                    out.notes.push_back(
                        "ResourcePackRepository::removePacksLoadedFromWorld: expected 1 slot, got "
                        + std::to_string(removeCands.size())
                    );
                }
            }
        }
    }
}

} // namespace playback::platform::android::anchors_detail
