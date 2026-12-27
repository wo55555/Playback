#include "playback/platform/android/mc/anchors/ResolveInternal.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/anchors/Arm64Decode.h"
#include "playback/platform/android/mc/anchors/PacketAnchors.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <set>
#include <string>
#include <tuple>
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

[[nodiscard]] size_t skipBtiNop(uint32_t const* ins, size_t count) noexcept {
    size_t i = 0u;
    while (i < count && (ins[i] == 0xD503245Fu || ins[i] == 0xD503201Fu)) {
        ++i;
    }
    return i;
}

[[nodiscard]] std::optional<MemOp> decLdrswUimm(uint32_t w) noexcept {
    if ((w & 0xFFC00000u) == 0xB9800000u) {
        return MemOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<int32_t>(((w >> 10) & 0xFFFu) * 4u),
        };
    }
    return std::nullopt;
}

[[nodiscard]] bool isAtomicOrExclusiveInsn(uint32_t w) noexcept {
    // 32/64-bit LDXR/LDAXR, STXR/STLXR, or LSE LDADD*/STADD*.
    return (w & 0xBFFF7C00u) == 0x885F7C00u || (w & 0xBFE07C00u) == 0x88007C00u
        || (w & 0xBF20FC00u) == 0xB8200000u;
}

[[nodiscard]] uint64_t stackSlotKey(bool isFp, int32_t disp) noexcept {
    return (static_cast<uint64_t>(isFp ? 1u : 0u) << 32) | static_cast<uint32_t>(disp);
}

[[nodiscard]] uintptr_t decodeCiToMgTarget(
    RuntimeImage const&           img,
    uintptr_t                     ciFn,
    int32_t                       ciMgOff,
    std::vector<uintptr_t> const& mgSlots
) {
    if (!img.isText(ciFn) || img.isPltStub(ciFn)) return 0;
    auto const [ins, cnt] = img.getInsns(ciFn, 12u);
    if (!ins || cnt < 2u) return 0;

    size_t const i0 = skipBtiNop(ins, cnt);
    if (i0 + 1u >= cnt) return 0;

    auto const d0 = decLdrXUimm(ins[i0]);
    if (!d0 || d0->rn != 0u || (ciMgOff >= 0 && d0->off != ciMgOff)) return 0;

    // Pattern B: ldr x0, [x0, #mgOff]; b target
    if (d0->rt == 0u) {
        if (auto const bt = decBBl(ins[i0 + 1u], ciFn + (i0 + 1u) * 4u); bt && !bt->isBl) {
            uintptr_t const tgt = img.resolveCallTarget(bt->target);
            if (img.isText(tgt) && !img.isPltStub(tgt)) return tgt;
        }
    }

    // Pattern A: ldr xM, [x0, #mgOff]; [mov x0, xM]; ldr xV, [xM]; ldr xF, [xV, #voff]; br xF
    size_t  k     = i0 + 1u;
    uint8_t mgReg = d0->rt;
    if (k < cnt) {
        if (auto const mv = decMovXReg(ins[k]); mv && mv->dst == 0u && mv->src == mgReg) {
            mgReg = 0u;
            ++k;
        }
    }
    if (k + 2u >= cnt || mgSlots.empty()) return 0;

    auto const d1 = decLdrXUimm(ins[k]);
    auto const d2 = decLdrXUimm(ins[k + 1u]);
    auto const b3 = decBrBlr(ins[k + 2u]);
    if (!d1 || !d2 || !b3 || b3->isBlr) return 0;
    if (d1->rn != mgReg || d1->off != 0) return 0;
    if (d2->rn != d1->rt || (d2->off % 8) != 0 || d2->off < 0) return 0;
    if (b3->rn != d2->rt) return 0;

    size_t const mgSlot = static_cast<size_t>(d2->off / 8);
    if (mgSlot >= mgSlots.size()) return 0;
    uintptr_t const mgFn = mgSlots[mgSlot];
    if (!img.isText(mgFn) || img.isPltStub(mgFn)) return 0;
    return mgFn;
}

[[nodiscard]] std::optional<int32_t> matchMgSimplePtrGetter(RuntimeImage const& img, uintptr_t mgFn) {
    if (!img.isText(mgFn) || img.isPltStub(mgFn)) return std::nullopt;
    auto const [ins, cnt] = img.getInsns(mgFn, 6u);
    if (!ins || cnt < 2u) return std::nullopt;

    size_t const i0 = skipBtiNop(ins, cnt);
    if (i0 + 1u >= cnt || ins[i0 + 1u] != kInsnRet) return std::nullopt;

    auto const d0 = decLdrXUimm(ins[i0]);
    if (!d0 || d0->rt != 0u || d0->rn != 0u || d0->off <= 0 || (d0->off % 8) != 0) return std::nullopt;
    return d0->off;
}

[[nodiscard]] bool matchMgGeometryGroupGetter(RuntimeImage const& img, uintptr_t mgFn) {
    if (!img.isText(mgFn) || img.isPltStub(mgFn)) return false;
    auto const [sz, ins, cnt] = img.getFuncInsns(mgFn, 128u);
    if (!ins || cnt < 3u || sz > 0x200u) return false;

    std::array<int32_t, 32> sretOff;
    sretOff.fill(-1);
    sretOff[8] = 0;

    bool                   hasAtomic    = false;
    bool                   sretBeyond24 = false;
    uint32_t               storeMask    = 0u;
    std::vector<uintptr_t> callees;

    auto recordStore = [&](uint8_t rn, int32_t off, int32_t width) {
        if (rn >= 31u || sretOff[rn] < 0) return;
        int32_t const total = sretOff[rn] + off;
        if (total < 0 || total + width > 24) {
            sretBeyond24 = true;
            return;
        }
        for (int32_t pos = total; pos < total + width; pos += 8) {
            storeMask |= (1u << (pos / 8));
        }
    };

    for (size_t i = 0u; i < cnt; ++i) {
        uint32_t const  w  = ins[i];
        uintptr_t const pc = mgFn + i * 4u;

        if (isAtomicOrExclusiveInsn(w)) hasAtomic = true;

        if (auto const stp = decStpXSigned(w)) {
            recordStore(stp->rn, stp->off, 16);
            continue;
        }
        if (auto const stx = decStrXUimm(w)) {
            recordStore(stx->rn, stx->off, 8);
            continue;
        }
        if (auto const stq = decStrQUimm(w)) {
            recordStore(stq->rn, stq->off, 16);
            continue;
        }
        if (auto const sx = decSturX(w)) {
            recordStore(sx->rn, sx->off, 8);
            continue;
        }
        if (auto const sq = decSturQ(w)) {
            recordStore(sq->rn, sq->off, 16);
            continue;
        }
        if (auto const mv = decMovXReg(w)) {
            if (mv->dst < 31u) sretOff[mv->dst] = (mv->src < 31u) ? sretOff[mv->src] : -1;
            continue;
        }
        if (auto const add = decAddXUimm(w)) {
            if (add->rd < 31u) {
                sretOff[add->rd] = (add->rn < 31u && sretOff[add->rn] >= 0) ? (sretOff[add->rn] + add->imm) : -1;
            }
            continue;
        }
        if (auto const br = decBBl(w, pc); br && br->isBl) {
            uintptr_t const tgt = img.resolveCallTarget(br->target);
            if (img.isText(tgt) && callees.size() < 4u
                && std::find(callees.begin(), callees.end(), tgt) == callees.end()) {
                callees.push_back(tgt);
            }
            for (unsigned r = 0u; r < 19u; ++r) sretOff[r] = -1;
            continue;
        }
        if (auto const br = decBrBlr(w); br && br->isBlr) {
            for (unsigned r = 0u; r < 19u; ++r) sretOff[r] = -1;
            continue;
        }
        uint32_t const writes = overwrittenGpRegMask(w);
        for (unsigned r = 0u; r < 31u; ++r) {
            if (writes & (1u << r)) sretOff[r] = -1;
        }
    }

    if (!hasAtomic && storeMask == 0b111u && !sretBeyond24) {
        for (uintptr_t callee : callees) {
            auto const [csz, cins, ccnt] = img.getFuncInsns(callee, 32u);
            if (!cins || ccnt == 0u || csz > 0x80u) continue;
            for (size_t i = 0u; i < ccnt; ++i) {
                if (isAtomicOrExclusiveInsn(cins[i])) {
                    hasAtomic = true;
                    break;
                }
            }
            if (hasAtomic) break;
        }
    }
    return hasAtomic && storeMask == 0b111u && !sretBeyond24;
}

[[nodiscard]] bool looksLikeRpmLoad(RuntimeImage const& img, uintptr_t fn, int depth = 0) {
    if (depth > 2 || !img.isText(fn) || img.isPltStub(fn)) return false;
    auto const [sz, ins, cnt] = img.getFuncInsns(fn, 192u);
    if (!ins || cnt < 2u || sz <= 4u) return false;

    uint32_t               thisRegs      = 1u << 0;
    bool                   hasBoolReturn = false;
    bool                   loadsFromThis = false;
    bool                   returnsCallW0 = false;
    bool                   sawCall       = false;
    std::vector<uintptr_t> directCalls;

    for (size_t i = 0u; i < cnt; ++i) {
        uint32_t const  w  = ins[i];
        uintptr_t const pc = fn + i * 4u;

        if (auto const ld = decLdrXUimm(w)) {
            if (ld->rn < 31u && (thisRegs & (1u << ld->rn)) && ld->off > 0 && (ld->off % 8) == 0) {
                loadsFromThis = true;
            }
            if (ld->rt < 31u) thisRegs &= ~(1u << ld->rt);
            continue;
        }
        if (decMovWWzr(w) == 0u || decMovWImm1(w) == 0u) hasBoolReturn = true;
        if ((w & 0xFFFF0FFFu) == 0x1A9F07E0u) hasBoolReturn = true; // cset w0, cond
        if ((w & 0xFFFFFC1Fu) == 0x12000000u) hasBoolReturn = true; // and w0, wN, #1
        if (auto const ldb = decLdrbUimm(w); ldb && ldb->rt == 0u) hasBoolReturn = true;
        if (auto const mv = decMovXReg(w)) {
            if (mv->dst < 31u) {
                if (mv->src < 31u && (thisRegs & (1u << mv->src))) thisRegs |= (1u << mv->dst);
                else thisRegs &= ~(1u << mv->dst);
            }
            continue;
        }
        if (auto const br = decBBl(w, pc)) {
            uintptr_t const tgt = img.resolveCallTarget(br->target);
            if (!br->isBl && (tgt < fn || tgt >= fn + sz) && img.isText(tgt) && !img.isPltStub(tgt)) {
                if (directCalls.size() < 4u) directCalls.push_back(tgt);
                if (cnt <= 24u && looksLikeRpmLoad(img, tgt, depth + 1)) return true;
            } else if (br->isBl) {
                sawCall = true;
                if (img.isText(tgt) && !img.isPltStub(tgt) && directCalls.size() < 4u) directCalls.push_back(tgt);
                if (i + 1u < cnt && ins[i + 1u] == kInsnRet) returnsCallW0 = true;
                for (unsigned r = 0u; r < 19u; ++r) thisRegs &= ~(1u << r);
            }
            continue;
        }
        if (auto const br = decBrBlr(w); br && br->isBlr) {
            for (unsigned r = 0u; r < 19u; ++r) thisRegs &= ~(1u << r);
            continue;
        }
        if (w == kInsnRet && sawCall) returnsCallW0 = true;
        thisRegs &= ~overwrittenGpRegMask(w);
    }

    if (loadsFromThis && (hasBoolReturn || returnsCallW0)) return true;
    if (depth == 0 && cnt <= 24u) {
        for (uintptr_t tgt : directCalls) {
            if (looksLikeRpmLoad(img, tgt, depth + 1)) return true;
        }
    }
    return false;
}

[[nodiscard]] uintptr_t extractVptrFromCtor(RuntimeImage const& img, uintptr_t fn, int depth = 0) {
    if (depth > 2 || !img.isText(fn) || img.isPltStub(fn)) return 0;
    auto const [sz, ins, cnt] = img.getFuncInsns(fn, 64u);
    if (!ins || cnt < 2u) return 0;

    std::array<uintptr_t, 32> pages{};
    std::array<uintptr_t, 32> addrs{};
    uint32_t                  thisRegs = 1u << 0;
    uintptr_t                 foundVt  = 0;

    auto validVt = [&](uintptr_t va) noexcept {
        if (va < img.relroRange.start || va + 24u > img.relroRange.end) return false;
        uintptr_t const slot2 = mc::stripTag(img.readRelroU64(va + 16u));
        return img.isText(slot2) && !img.isPltStub(slot2);
    };

    for (size_t i = 0u; i < cnt; ++i) {
        uint32_t const  w  = ins[i];
        uintptr_t const pc = fn + i * 4u;

        if (auto const ad = decAdrp(w, pc)) {
            pages[ad->rd] = ad->page;
            addrs[ad->rd] = 0;
            thisRegs &= ~(1u << ad->rd);
            continue;
        }
        if (auto const add = decAddXUimm(w)) {
            if (add->rn < 31u && pages[add->rn] != 0 && add->rd < 31u) {
                addrs[add->rd] = pages[add->rn] + static_cast<uintptr_t>(add->imm);
            } else if (add->rd < 31u) {
                addrs[add->rd] = 0;
            }
            if (add->rd < 31u) {
                pages[add->rd] = 0;
                thisRegs &= ~(1u << add->rd);
            }
            continue;
        }
        if (auto const mv = decMovXReg(w)) {
            if (mv->dst < 31u) {
                if (mv->src < 31u && (thisRegs & (1u << mv->src))) thisRegs |= (1u << mv->dst);
                else thisRegs &= ~(1u << mv->dst);
                pages[mv->dst] = (mv->src < 31u) ? pages[mv->src] : 0;
                addrs[mv->dst] = (mv->src < 31u) ? addrs[mv->src] : 0;
            }
            continue;
        }
        if (auto const st = decStrXUimm(w)) {
            if (st->rn < 31u && (thisRegs & (1u << st->rn)) && st->off == 0 && st->rt < 31u
                && validVt(addrs[st->rt])) {
                foundVt = addrs[st->rt];
            }
            continue;
        }
        if (auto const br = decBBl(w, pc); br && br->isBl) {
            if (thisRegs & 1u) {
                uintptr_t const sub = extractVptrFromCtor(img, img.resolveCallTarget(br->target), depth + 1);
                if (sub != 0) foundVt = sub;
            }
            for (unsigned r = 0u; r < 19u; ++r) {
                pages[r] = 0;
                addrs[r] = 0;
                thisRegs &= ~(1u << r);
            }
            continue;
        }
        uint32_t const writes = overwrittenGpRegMask(w);
        for (unsigned r = 0u; r < 31u; ++r) {
            if (writes & (1u << r)) {
                pages[r] = 0;
                addrs[r] = 0;
                thisRegs &= ~(1u << r);
            }
        }
    }
    return foundVt;
}

[[nodiscard]] std::pair<uintptr_t, uintptr_t>
findRpmVtableFromMgInit(RuntimeImage const& img, ResolveContext& ctx, int32_t mgRpmOff) {
    if (mgRpmOff < 0) return {0, 0};

    auto scanFn = [&](uintptr_t fn) -> std::pair<uintptr_t, uintptr_t> {
        if (!img.isText(fn) || img.isPltStub(fn)) return {0, 0};
        auto const [sz, ins, cnt] = img.getFuncInsns(fn, 1024u);
        if (!ins || cnt < 4u) return {0, 0};

        std::array<uintptr_t, 32> pages{};
        std::array<uintptr_t, 32> addrs{};
        std::array<uintptr_t, 32> objVt{};
        uint32_t                  mgRegs   = 1u << 0;
        int                       x0SrcReg = -1;

        auto checkVt = [&](uintptr_t vt) -> std::pair<uintptr_t, uintptr_t> {
            if (vt < img.relroRange.start || vt + 24u > img.relroRange.end) return {0, 0};
            uintptr_t const slot2 = mc::stripTag(img.readRelroU64(vt + 16u));
            if (looksLikeRpmLoad(img, slot2)) return {vt, slot2};
            return {0, 0};
        };

        for (size_t i = 0u; i < cnt; ++i) {
            uint32_t const  w  = ins[i];
            uintptr_t const pc = fn + i * 4u;

            if (auto const ad = decAdrp(w, pc)) {
                if (ad->rd == 0u) x0SrcReg = -1;
                pages[ad->rd] = ad->page;
                addrs[ad->rd] = 0;
                objVt[ad->rd] = 0;
                mgRegs &= ~(1u << ad->rd);
                continue;
            }
            if (auto const add = decAddXUimm(w)) {
                if (add->rd == 0u) x0SrcReg = -1;
                if (add->rn < 31u && pages[add->rn] != 0 && add->rd < 31u) {
                    addrs[add->rd] = pages[add->rn] + static_cast<uintptr_t>(add->imm);
                } else if (add->rd < 31u) {
                    addrs[add->rd] = 0;
                }
                if (add->rd < 31u) {
                    pages[add->rd] = 0;
                    objVt[add->rd] = 0;
                    mgRegs &= ~(1u << add->rd);
                }
                continue;
            }
            if (auto const mv = decMovXReg(w)) {
                if (mv->dst < 31u) {
                    if (mv->dst == 0u) x0SrcReg = (mv->src >= 19u && mv->src < 31u) ? static_cast<int>(mv->src) : -1;
                    if (mv->src < 31u && (mgRegs & (1u << mv->src))) mgRegs |= (1u << mv->dst);
                    else mgRegs &= ~(1u << mv->dst);
                    pages[mv->dst] = (mv->src < 31u) ? pages[mv->src] : 0;
                    addrs[mv->dst] = (mv->src < 31u) ? addrs[mv->src] : 0;
                    objVt[mv->dst] = (mv->src < 31u) ? objVt[mv->src] : 0;
                }
                continue;
            }
            if (auto const st = decStrXUimm(w)) {
                if (st->rn < 31u && st->rt < 31u) {
                    if (st->off == 0 && addrs[st->rt] != 0) {
                        if (ctx.out.vtableMinecraftGame != 0 && addrs[st->rt] == ctx.out.vtableMinecraftGame) {
                            mgRegs |= (1u << st->rn);
                        } else if (addrs[st->rt] >= img.relroRange.start
                                   && addrs[st->rt] + 24u <= img.relroRange.end) {
                            objVt[st->rn] = addrs[st->rt];
                        }
                    } else if (st->off == mgRpmOff && (mgRegs & (1u << st->rn)) && objVt[st->rt] != 0) {
                        if (auto const hit = checkVt(objVt[st->rt]); hit.first != 0) return hit;
                    }
                }
                continue;
            }
            if (auto const br = decBBl(w, pc); br && br->isBl) {
                uintptr_t const ctorVt = extractVptrFromCtor(img, img.resolveCallTarget(br->target));
                // Preserve callee-saved objVt entries; attach ctorVt to x0 if the ctor initialized it.
                for (unsigned r = 0u; r < 19u; ++r) {
                    pages[r] = 0;
                    addrs[r] = 0;
                    if (r != 0u) objVt[r] = 0;
                    mgRegs &= ~(1u << r);
                }
                objVt[0] = ctorVt;
                if (ctorVt != 0 && x0SrcReg >= 19 && x0SrcReg < 31) objVt[static_cast<size_t>(x0SrcReg)] = ctorVt;
                x0SrcReg = -1;
                continue;
            }
            uint32_t const writes = overwrittenGpRegMask(w);
            if (writes & 1u) x0SrcReg = -1;
            for (unsigned r = 0u; r < 31u; ++r) {
                if (writes & (1u << r)) {
                    pages[r] = 0;
                    addrs[r] = 0;
                    objVt[r] = 0;
                    mgRegs &= ~(1u << r);
                }
            }
        }
        return {0, 0};
    };

    std::set<uintptr_t> seen;
    for (uintptr_t fn : ctx.getSlots("MinecraftGame")) {
        if (seen.insert(fn).second) {
            if (auto const hit = scanFn(fn); hit.first != 0) return hit;
        }
    }
    if (ctx.out.vtableMinecraftGame != 0) {
        auto const xrefs = img.findAdrpAddXrefsBatch({ctx.out.vtableMinecraftGame});
        if (auto it = xrefs.find(ctx.out.vtableMinecraftGame); it != xrefs.end()) {
            for (uintptr_t pc : it->second) {
                uintptr_t const fn = img.funcBounds(pc).first;
                if (fn != 0 && seen.insert(fn).second) {
                    if (auto const hit = scanFn(fn); hit.first != 0) return hit;
                }
            }
        }
    }
    return {0, 0};
}

struct RpmExtractResult {
    int32_t   rpmStackOff                   = -1;
    int32_t   packInstanceStride            = -1;
    int32_t   packInstancePackOff           = -1;
    int32_t   packInstanceSubpackIdxOff     = -1;
    uintptr_t packGetResourceVa             = 0;
    bool      packGetResourceUsesStringView = false;
    bool      hasStringViewVerdict          = false;
    bool      foundCall                     = false;
};

struct StackAddrInfo {
    bool    valid = false;
    bool    isFp  = false;
    int32_t disp  = 0;
};

[[nodiscard]] std::optional<uintptr_t> decCondBranchTarget(uint32_t w, uintptr_t pc) noexcept {
    if ((w & 0xFF000010u) == 0x54000000u || (w & 0x7E000000u) == 0x34000000u) {
        int64_t const imm = signExt((w >> 5) & 0x7FFFFu, 19);
        return static_cast<uintptr_t>(static_cast<int64_t>(pc) + imm * 4);
    }
    if ((w & 0x7E000000u) == 0x36000000u) {
        int64_t const imm = signExt((w >> 5) & 0x3FFFu, 14);
        return static_cast<uintptr_t>(static_cast<int64_t>(pc) + imm * 4);
    }
    return std::nullopt;
}

[[nodiscard]] bool isStackStringViewPair(
    StackAddrInfo const&                         addr,
    std::unordered_map<uint64_t, uint8_t> const& writeFlags
) {
    if (!addr.valid) return false;
    auto it0 = writeFlags.find(stackSlotKey(addr.isFp, addr.disp));
    if (it0 == writeFlags.end()) return false;
    uint8_t const f0 = it0->second;
    // bit 0: non-zero stp pair; bit 1: single non-zero str; bit 4: str q (16B)
    if (f0 & 1u) return true;
    if (f0 & 2u) {
        if (auto it8 = writeFlags.find(stackSlotKey(addr.isFp, addr.disp + 8)); it8 != writeFlags.end()
            && (it8->second & 2u)) {
            return true;
        }
    }
    if (f0 & 16u) {
        auto it16 = writeFlags.find(stackSlotKey(addr.isFp, addr.disp + 16));
        if (it16 == writeFlags.end() || !(it16->second & 2u)) return true;
    }
    return false;
}

void inspectPackInstanceGetResource(
    RuntimeImage const& img,
    uintptr_t           fn,
    bool                hasCallerVerdict,
    bool                callerUsesSv,
    RpmExtractResult&   res
) {
    if (!img.isText(fn) || img.isPltStub(fn)) return;
    auto const [sz, ins, cnt] = img.getFuncInsns(fn, 64u);
    if (!ins || cnt < 2u || sz > 0x180u) return;

    uint32_t                piRegs         = 1u << 0;
    uint32_t                locRegs        = 1u << 1;
    uint32_t                locDerivedRegs = 0u;
    std::array<int32_t, 32> piPackOff;
    std::array<int32_t, 32> piSubpackOff;
    piPackOff.fill(-1);
    piSubpackOff.fill(-1);

    std::array<StackAddrInfo, 32>         stackAddr{};
    stackAddr[31] = StackAddrInfo{true, false, 0};
    stackAddr[29] = StackAddrInfo{true, true, 0};
    std::unordered_map<uint64_t, uint8_t> writeFlags;

    auto clearReg = [&](unsigned r) {
        if (r >= 31u) return;
        piRegs &= ~(1u << r);
        locRegs &= ~(1u << r);
        locDerivedRegs &= ~(1u << r);
        piPackOff[r]    = -1;
        piSubpackOff[r] = -1;
        stackAddr[r]    = StackAddrInfo{};
    };

    for (size_t i = 0u; i < cnt; ++i) {
        uint32_t const  w  = ins[i];
        uintptr_t const pc = fn + i * 4u;

        if (auto const stp = decStpXSigned(w)) {
            if ((stp->rn == 31u || stackAddr[stp->rn].valid) && !(stp->rt1 == 31u && stp->rt2 == 31u)) {
                auto const& base = stackAddr[stp->rn];
                writeFlags[stackSlotKey(base.isFp, base.disp + stp->off)] |= 1u;
            }
            continue;
        }
        if (auto const stx = decStrXUimm(w)) {
            if (stx->rn == 31u || stackAddr[stx->rn].valid) {
                auto const& base = stackAddr[stx->rn];
                if (stx->rt != 31u) writeFlags[stackSlotKey(base.isFp, base.disp + stx->off)] |= 2u;
            }
            continue;
        }
        if (auto const stq = decStrQUimm(w)) {
            if (stq->rn == 31u || stackAddr[stq->rn].valid) {
                auto const& base = stackAddr[stq->rn];
                writeFlags[stackSlotKey(base.isFp, base.disp + stq->off)] |= 16u;
            }
            continue;
        }
        if (auto const br = decBBl(w, pc)) {
            uintptr_t const tgt            = img.resolveCallTarget(br->target);
            bool const      isExternalTail = !br->isBl && (tgt < fn || tgt >= fn + sz);
            if ((br->isBl || isExternalTail) && img.isText(tgt) && !img.isPltStub(tgt) && piPackOff[0] >= 0
                && (piSubpackOff[3] >= 0 || piSubpackOff[4] >= 0)) {
                bool const svByValue          = (piSubpackOff[3] < 0 && piSubpackOff[4] >= 0);
                res.packInstancePackOff       = piPackOff[0];
                res.packInstanceSubpackIdxOff = svByValue ? piSubpackOff[4] : piSubpackOff[3];
                res.packGetResourceVa         = tgt;
                res.foundCall                 = true;
                if (svByValue || isStackStringViewPair(stackAddr[1], writeFlags)) {
                    res.packGetResourceUsesStringView = true;
                    res.hasStringViewVerdict          = true;
                } else if (hasCallerVerdict) {
                    res.packGetResourceUsesStringView = callerUsesSv;
                    res.hasStringViewVerdict          = true;
                } else if ((locRegs & (1u << 1)) || (locDerivedRegs & (1u << 1))) {
                    res.packGetResourceUsesStringView = false;
                    res.hasStringViewVerdict          = true;
                }
                return;
            }
            if (br->isBl) {
                for (unsigned r = 0u; r < 19u; ++r) clearReg(r);
            }
            continue;
        }
        if (auto const mv = decMovXReg(w)) {
            if (mv->dst < 31u) {
                uint8_t const s    = mv->src;
                bool const    isPi = s < 31u && (piRegs & (1u << s));
                bool const    isLc = s < 31u && (locRegs & (1u << s));
                bool const    isLd = s < 31u && (locDerivedRegs & (1u << s));
                int32_t const pk   = s < 31u ? piPackOff[s] : -1;
                int32_t const sp   = s < 31u ? piSubpackOff[s] : -1;
                StackAddrInfo sa   = s < 31u ? stackAddr[s] : StackAddrInfo{};
                clearReg(mv->dst);
                if (isPi) piRegs |= (1u << mv->dst);
                if (isLc) locRegs |= (1u << mv->dst);
                if (isLd) locDerivedRegs |= (1u << mv->dst);
                piPackOff[mv->dst]    = pk;
                piSubpackOff[mv->dst] = sp;
                stackAddr[mv->dst]    = sa;
            }
            continue;
        }
        if (auto const mv = decMovWReg(w)) {
            if (mv->dst < 31u) {
                int32_t const sp = mv->src < 31u ? piSubpackOff[mv->src] : -1;
                clearReg(mv->dst);
                piSubpackOff[mv->dst] = sp;
            }
            continue;
        }
        if (auto const add = decAddXUimm(w)) {
            if (add->rd < 31u) {
                bool const isLc = add->rn < 31u && ((locRegs & (1u << add->rn)) || (locDerivedRegs & (1u << add->rn)));
                StackAddrInfo sa{};
                if (add->rn == 31u || stackAddr[add->rn].valid) {
                    sa = StackAddrInfo{true, stackAddr[add->rn].isFp, stackAddr[add->rn].disp + add->imm};
                }
                clearReg(add->rd);
                if (isLc) locDerivedRegs |= (1u << add->rd);
                stackAddr[add->rd] = sa;
            }
            continue;
        }
        if (auto const ldx = decLdrXUimm(w)) {
            if (ldx->rt < 31u) {
                int32_t const pk = (ldx->rn < 31u && (piRegs & (1u << ldx->rn)) && ldx->off >= 0x80 && ldx->off < 0x180
                                    && (ldx->off % 8) == 0)
                                     ? ldx->off
                                     : -1;
                clearReg(ldx->rt);
                piPackOff[ldx->rt] = pk;
            }
            continue;
        }
        if (auto const ldw = decLdrWUimm(w) ? decLdrWUimm(w) : decLdrswUimm(w)) {
            if (ldw->rt < 31u) {
                int32_t const sp = (ldw->rn < 31u && (piRegs & (1u << ldw->rn)) && ldw->off >= 0x80 && ldw->off < 0x180
                                    && (ldw->off % 4) == 0)
                                     ? ldw->off
                                     : -1;
                clearReg(ldw->rt);
                piSubpackOff[ldw->rt] = sp;
            }
            continue;
        }
        uint32_t const writes = overwrittenGpRegMask(w);
        for (unsigned r = 0u; r < 31u; ++r) {
            if (writes & (1u << r)) clearReg(r);
        }
    }
}

void extractPackLoopFromRpmLoad(
    RuntimeImage const& img,
    uintptr_t           fn,
    bool                x0IsStack,
    bool                x1IsLoc,
    bool                x2IsOut,
    int32_t             presetStackOff,
    int                 depth,
    RpmExtractResult&   res
) {
    if (depth > 2 || !img.isText(fn) || img.isPltStub(fn)) return;
    auto const [sz, ins, cnt] = img.getFuncInsns(fn, 512u);
    if (!ins || cnt < 2u) return;

    uint32_t                thisRegs       = x0IsStack ? 0u : (1u << 0);
    uint32_t                stackRegs      = x0IsStack ? (1u << 0) : 0u;
    uint32_t                locRegs        = x1IsLoc ? (1u << 1) : 0u;
    uint32_t                locDerivedRegs = 0u;
    uint32_t                outRegs        = x2IsOut ? (1u << 2) : 0u;
    uint32_t                itRegs         = 0u;
    uint32_t                endRegs        = 0u;
    std::array<int32_t, 32> stackOffByReg;
    std::array<int32_t, 32> piPackOff;
    std::array<int32_t, 32> piSubpackOff;
    stackOffByReg.fill(-1);
    piPackOff.fill(-1);
    piSubpackOff.fill(-1);
    if (x0IsStack) stackOffByReg[0] = presetStackOff;

    std::array<StackAddrInfo, 32>         stackAddr{};
    stackAddr[31] = StackAddrInfo{true, false, 0};
    stackAddr[29] = StackAddrInfo{true, true, 0};
    std::unordered_map<uint64_t, uint8_t> writeFlags;
    // bit 0: non-zero stp pair; bit 1: non-zero str x; bit 3: saved loc ptr; bit 4: str q (16B)

    bool                   sawVecBeginLoad = false;
    int32_t                pendingStackOff = -1;
    std::vector<uintptr_t> followedTargets;

    auto clearReg = [&](unsigned r) {
        if (r >= 31u) return;
        thisRegs &= ~(1u << r);
        stackRegs &= ~(1u << r);
        locRegs &= ~(1u << r);
        locDerivedRegs &= ~(1u << r);
        outRegs &= ~(1u << r);
        itRegs &= ~(1u << r);
        endRegs &= ~(1u << r);
        stackOffByReg[r] = -1;
        piPackOff[r]     = -1;
        piSubpackOff[r]  = -1;
        stackAddr[r]     = StackAddrInfo{};
    };

    auto evalCallerSv = [&]() -> std::pair<bool, bool> {
        if (isStackStringViewPair(stackAddr[1], writeFlags)) return {true, true};
        if ((locRegs & (1u << 1)) || (locDerivedRegs & (1u << 1))) return {true, false};
        return {false, false};
    };

    struct LoopScanState {
        uint32_t                              thisRegs        = 0u;
        uint32_t                              stackRegs       = 0u;
        uint32_t                              locRegs         = 0u;
        uint32_t                              locDerivedRegs  = 0u;
        uint32_t                              outRegs         = 0u;
        uint32_t                              itRegs          = 0u;
        uint32_t                              endRegs         = 0u;
        std::array<int32_t, 32>               stackOffByReg{};
        std::array<int32_t, 32>               piPackOff{};
        std::array<int32_t, 32>               piSubpackOff{};
        std::array<StackAddrInfo, 32>         stackAddr{};
        std::unordered_map<uint64_t, uint8_t> writeFlags;
        bool                                  sawVecBeginLoad = false;
        int32_t                               pendingStackOff = -1;
    };
    auto captureState = [&]() {
        return LoopScanState{
            thisRegs,
            stackRegs,
            locRegs,
            locDerivedRegs,
            outRegs,
            itRegs,
            endRegs,
            stackOffByReg,
            piPackOff,
            piSubpackOff,
            stackAddr,
            writeFlags,
            sawVecBeginLoad,
            pendingStackOff,
        };
    };
    auto restoreState = [&](LoopScanState const& s) {
        thisRegs        = s.thisRegs;
        stackRegs       = s.stackRegs;
        locRegs         = s.locRegs;
        locDerivedRegs  = s.locDerivedRegs;
        outRegs         = s.outRegs;
        itRegs          = s.itRegs;
        endRegs         = s.endRegs;
        stackOffByReg   = s.stackOffByReg;
        piPackOff       = s.piPackOff;
        piSubpackOff    = s.piSubpackOff;
        stackAddr       = s.stackAddr;
        writeFlags      = s.writeFlags;
        sawVecBeginLoad = s.sawVecBeginLoad;
        pendingStackOff = s.pendingStackOff;
    };
    std::unordered_map<uintptr_t, LoopScanState> snaps;
    bool                                         deadFallthrough = false;

    for (size_t i = 0u; i < cnt; ++i) {
        uint32_t const  w  = ins[i];
        uintptr_t const pc = fn + i * 4u;

        // Restore entry state when crossing an unconditional branch into a cold/join block.
        if (deadFallthrough) {
            if (auto it = snaps.find(pc); it != snaps.end()) {
                restoreState(it->second);
            }
            deadFallthrough = false;
        }
        if (auto const cbt = decCondBranchTarget(w, pc)) {
            if (*cbt > pc && *cbt < fn + sz && snaps.find(*cbt) == snaps.end()) {
                snaps.emplace(*cbt, captureState());
            }
            continue;
        }

        if (auto const stp = decStpXSigned(w)) {
            if ((stp->rn == 31u || stackAddr[stp->rn].valid) && !(stp->rt1 == 31u && stp->rt2 == 31u)) {
                auto const& base = stackAddr[stp->rn];
                writeFlags[stackSlotKey(base.isFp, base.disp + stp->off)] |= 1u;
            }
            continue;
        }
        if (auto const stx = decStrXUimm(w)) {
            if (stx->rn == 31u || stackAddr[stx->rn].valid) {
                auto const& base = stackAddr[stx->rn];
                uint8_t     flag = (stx->rt != 31u) ? 2u : 0u;
                if (stx->rt < 31u && (locRegs & (1u << stx->rt))) flag |= 8u;
                if (flag != 0u) writeFlags[stackSlotKey(base.isFp, base.disp + stx->off)] |= flag;
            }
            continue;
        }
        if (auto const stq = decStrQUimm(w)) {
            if (stq->rn == 31u || stackAddr[stq->rn].valid) {
                auto const& base = stackAddr[stq->rn];
                writeFlags[stackSlotKey(base.isFp, base.disp + stq->off)] |= 16u;
            }
            continue;
        }
        if (auto const ldp = decLdpXSigned(w)) {
            bool const    fromStack = ldp->rn < 31u && (stackRegs & (1u << ldp->rn)) && ldp->off == 8;
            int32_t const sOff      = fromStack ? stackOffByReg[ldp->rn] : -1;
            clearReg(ldp->rt1);
            clearReg(ldp->rt2);
            if (fromStack) {
                if (sOff >= 0 && res.rpmStackOff < 0) res.rpmStackOff = sOff;
                if (ldp->rt1 < 31u) itRegs |= (1u << ldp->rt1);
                if (ldp->rt2 < 31u) endRegs |= (1u << ldp->rt2);
            }
            continue;
        }
        if (auto const br = decBBl(w, pc)) {
            uintptr_t const tgt            = img.resolveCallTarget(br->target);
            bool const      isExternalTail = !br->isBl && (tgt < fn || tgt >= fn + sz);
            if (br->isBl || isExternalTail) {
                if (!res.foundCall && res.rpmStackOff >= 0 && (itRegs != 0u || piPackOff[0] >= 0)) {
                    if (piPackOff[0] >= 0 && (piSubpackOff[3] >= 0 || piSubpackOff[4] >= 0)
                        && piPackOff[0] != piSubpackOff[3]) {
                        bool const svByValue          = (piSubpackOff[3] < 0 && piSubpackOff[4] >= 0);
                        res.packInstancePackOff       = piPackOff[0];
                        res.packInstanceSubpackIdxOff = svByValue ? piSubpackOff[4] : piSubpackOff[3];
                        res.packGetResourceVa         = tgt;
                        res.foundCall                 = true;
                        if (svByValue) {
                            res.packGetResourceUsesStringView = true;
                            res.hasStringViewVerdict          = true;
                        } else if (auto const [ok, sv] = evalCallerSv(); ok) {
                            res.packGetResourceUsesStringView = sv;
                            res.hasStringViewVerdict          = true;
                        }
                    } else if ((itRegs & (1u << 0)) && piPackOff[0] < 0) {
                        auto const [ok, sv] = evalCallerSv();
                        inspectPackInstanceGetResource(img, tgt, ok, sv, res);
                    }
                }
                if (!res.foundCall && depth < 2 && img.isText(tgt) && !img.isPltStub(tgt)
                    && followedTargets.size() < 4u
                    && std::find(followedTargets.begin(), followedTargets.end(), tgt) == followedTargets.end()) {
                    if ((stackRegs & 1u) && stackOffByReg[0] >= 0) {
                        followedTargets.push_back(tgt);
                        extractPackLoopFromRpmLoad(
                            img,
                            tgt,
                            true,
                            (locRegs & 2u) != 0u,
                            (outRegs & 4u) != 0u,
                            stackOffByReg[0],
                            depth + 1,
                            res
                        );
                    } else if ((thisRegs & 1u) && (isExternalTail || cnt <= 32u)) {
                        followedTargets.push_back(tgt);
                        extractPackLoopFromRpmLoad(
                            img,
                            tgt,
                            false,
                            (locRegs & 2u) != 0u,
                            (outRegs & 4u) != 0u,
                            -1,
                            depth + 1,
                            res
                        );
                    }
                }
                if (br->isBl) {
                    for (unsigned r = 0u; r < 19u; ++r) clearReg(r);
                }
            }
            if (!br->isBl) {
                if (br->target > pc && br->target < fn + sz && snaps.find(br->target) == snaps.end()) {
                    snaps.emplace(br->target, captureState());
                }
                deadFallthrough = true;
            }
            continue;
        }
        if (auto const br = decBrBlr(w); br && br->isBlr) {
            for (unsigned r = 0u; r < 19u; ++r) clearReg(r);
            continue;
        }
        if (auto const mv = decMovXReg(w)) {
            if (mv->dst < 31u) {
                uint8_t const s     = mv->src;
                bool const    isTh  = s < 31u && (thisRegs & (1u << s));
                bool const    isSt  = s < 31u && (stackRegs & (1u << s));
                bool const    isLc  = s < 31u && (locRegs & (1u << s));
                bool const    isLd  = s < 31u && (locDerivedRegs & (1u << s));
                bool const    isOu  = s < 31u && (outRegs & (1u << s));
                bool const    isIt  = s < 31u && (itRegs & (1u << s));
                bool const    isEnd = s < 31u && (endRegs & (1u << s));
                int32_t const sOff  = s < 31u ? stackOffByReg[s] : -1;
                int32_t const pk    = s < 31u ? piPackOff[s] : -1;
                int32_t const sp    = s < 31u ? piSubpackOff[s] : -1;
                StackAddrInfo sa    = s < 31u ? stackAddr[s] : StackAddrInfo{};
                clearReg(mv->dst);
                if (isTh) thisRegs |= (1u << mv->dst);
                if (isSt) {
                    stackRegs |= (1u << mv->dst);
                    stackOffByReg[mv->dst] = sOff;
                }
                if (isLc) locRegs |= (1u << mv->dst);
                if (isLd) locDerivedRegs |= (1u << mv->dst);
                if (isOu) outRegs |= (1u << mv->dst);
                if (isIt) itRegs |= (1u << mv->dst);
                if (isEnd) endRegs |= (1u << mv->dst);
                piPackOff[mv->dst]    = pk;
                piSubpackOff[mv->dst] = sp;
                stackAddr[mv->dst]    = sa;
            }
            continue;
        }
        if (auto const mv = decMovWReg(w)) {
            if (mv->dst < 31u) {
                int32_t const sp = mv->src < 31u ? piSubpackOff[mv->src] : -1;
                clearReg(mv->dst);
                piSubpackOff[mv->dst] = sp;
            }
            continue;
        }
        if (auto const add = decAddXUimm(w)) {
            if (add->rd < 31u) {
                bool const isLc = add->rn < 31u && ((locRegs & (1u << add->rn)) || (locDerivedRegs & (1u << add->rn)));
                bool const isIt = add->rn < 31u && (itRegs & (1u << add->rn));
                StackAddrInfo sa{};
                if (add->rn == 31u || stackAddr[add->rn].valid) {
                    sa = StackAddrInfo{true, stackAddr[add->rn].isFp, stackAddr[add->rn].disp + add->imm};
                }
                if (isIt && add->imm >= 0xe0 && add->imm <= 0x160 && (add->imm % 8) == 0 && res.rpmStackOff >= 0
                    && res.packInstanceStride < 0) {
                    res.packInstanceStride = add->imm;
                }
                clearReg(add->rd);
                if (isLc) locDerivedRegs |= (1u << add->rd);
                if (isIt && add->imm >= 0xe0 && add->imm <= 0x160 && (add->imm % 8) == 0) itRegs |= (1u << add->rd);
                stackAddr[add->rd] = sa;
            }
            continue;
        }
        if (auto const sub = decSubXUimm(w)) {
            if (sub->rd < 31u) {
                bool const isEnd = sub->rn < 31u && (endRegs & (1u << sub->rn));
                bool const isIt  = sub->rn < 31u && (itRegs & (1u << sub->rn));
                if ((isEnd || isIt) && sub->imm >= 0xe0 && sub->imm <= 0x160 && (sub->imm % 8) == 0
                    && res.rpmStackOff >= 0 && res.packInstanceStride < 0) {
                    res.packInstanceStride = sub->imm;
                }
                clearReg(sub->rd);
                if ((isEnd || isIt) && sub->imm >= 0xe0 && sub->imm <= 0x160 && (sub->imm % 8) == 0) {
                    itRegs |= (1u << sub->rd);
                }
            }
            continue;
        }
        if (auto const ldx = decLdrXUimm(w)) {
            if (ldx->rt < 31u) {
                bool const fromThis  = ldx->rn < 31u && (thisRegs & (1u << ldx->rn)) && ldx->off >= 0x10
                                    && ldx->off <= 0x200 && (ldx->off % 8) == 0;
                bool const fromStack = ldx->rn < 31u && (stackRegs & (1u << ldx->rn));
                int32_t const sOff   = fromStack ? stackOffByReg[ldx->rn] : -1;
                bool const fromIt    = ldx->rn < 31u && (itRegs & (1u << ldx->rn)) && ldx->off >= 0x80
                                    && ldx->off < 0x180 && (ldx->off % 8) == 0;
                bool const fromSavedLoc = (ldx->rn == 31u || stackAddr[ldx->rn].valid)
                                       && (writeFlags.count(
                                               stackSlotKey(stackAddr[ldx->rn].isFp, stackAddr[ldx->rn].disp + ldx->off)
                                           )
                                           != 0u)
                                       && ((writeFlags.at(stackSlotKey(
                                                stackAddr[ldx->rn].isFp,
                                                stackAddr[ldx->rn].disp + ldx->off
                                            ))
                                            & 8u)
                                           != 0u);
                clearReg(ldx->rt);
                if (fromThis) {
                    stackRegs |= (1u << ldx->rt);
                    stackOffByReg[ldx->rt] = ldx->off;
                } else if (fromStack && ldx->off == 8) {
                    sawVecBeginLoad = true;
                    pendingStackOff = sOff;
                    itRegs |= (1u << ldx->rt);
                } else if (fromStack && ldx->off == 16) {
                    endRegs |= (1u << ldx->rt);
                    if (sawVecBeginLoad && res.rpmStackOff < 0) {
                        res.rpmStackOff = (sOff >= 0) ? sOff : pendingStackOff;
                    }
                } else if (fromIt) {
                    piPackOff[ldx->rt] = ldx->off;
                } else if (fromSavedLoc) {
                    locRegs |= (1u << ldx->rt);
                }
            }
            continue;
        }
        if (auto const ldw = decLdrWUimm(w) ? decLdrWUimm(w) : decLdrswUimm(w)) {
            if (ldw->rt < 31u) {
                int32_t const sp = (ldw->rn < 31u && (itRegs & (1u << ldw->rn)) && ldw->off >= 0x80 && ldw->off < 0x180
                                    && (ldw->off % 4) == 0)
                                     ? ldw->off
                                     : -1;
                clearReg(ldw->rt);
                piSubpackOff[ldw->rt] = sp;
            }
            continue;
        }
        uint32_t const writes = overwrittenGpRegMask(w);
        for (unsigned r = 0u; r < 31u; ++r) {
            if (writes & (1u << r)) clearReg(r);
        }
    }
}

void resolvePackResourceAccessors(ResolveContext& ctx) {
    auto&       img     = ctx.img;
    auto&       out     = ctx.out;
    auto const& ciSlots = ctx.getSlots("ClientInstance");
    auto const& mgSlots = ctx.getSlots("MinecraftGame");

    int32_t mgRpmOff = -1;

    if (out.ciGetResourcePackRepoSlot >= 0 && !ciSlots.empty() && !mgSlots.empty()) {
        int const repoSlot = out.ciGetResourcePackRepoSlot;

        // 1) ClientInstance::getResourcePackManager (relative +1, fallback [-2..+3]).
        auto tryRpmSlot = [&](int slot) -> bool {
            if (slot < 0 || slot == repoSlot || static_cast<size_t>(slot) >= ciSlots.size()) return false;
            uintptr_t const ciFn = ciSlots[static_cast<size_t>(slot)];
            uintptr_t const mgFn = decodeCiToMgTarget(img, ciFn, out.ciMinecraftGameOff, mgSlots);
            if (mgFn == 0) return false;
            auto const off = matchMgSimplePtrGetter(img, mgFn);
            if (!off || *off == out.mgResourcePackRepoOff) return false;
            out.ciGetResourcePackMgrSlot = slot;
            out.ciGetResourcePackMgrVa   = ciFn;
            mgRpmOff                     = *off;
            return true;
        };
        if (!tryRpmSlot(repoSlot + 1)) {
            constexpr std::array<int, 4> kFallbackDeltas = {-1, 2, -2, 3};
            for (int delta : kFallbackDeltas) {
                if (tryRpmSlot(repoSlot + delta)) break;
            }
        }
        if (out.ciGetResourcePackMgrSlot < 0) {
            out.notes.push_back("ClientInstance::getResourcePackManager: not found near getResourcePackRepository");
        }

        // 2) ClientInstance::getGeometryGroup (relative -3, fallback [-6..-1]).
        auto tryGeomSlot = [&](int slot) -> bool {
            if (slot < 0 || slot == repoSlot || slot == out.ciGetResourcePackMgrSlot
                || static_cast<size_t>(slot) >= ciSlots.size()) {
                return false;
            }
            uintptr_t const ciFn = ciSlots[static_cast<size_t>(slot)];
            uintptr_t const mgFn = decodeCiToMgTarget(img, ciFn, out.ciMinecraftGameOff, mgSlots);
            if (mgFn == 0 || !matchMgGeometryGroupGetter(img, mgFn)) return false;
            out.ciGetGeometryGroupSlot = slot;
            out.ciGetGeometryGroupVa   = ciFn;
            return true;
        };
        if (!tryGeomSlot(repoSlot - 3)) {
            constexpr std::array<int, 5> kFallbackDeltas = {-1, -2, -4, -5, -6};
            for (int delta : kFallbackDeltas) {
                if (tryGeomSlot(repoSlot + delta)) break;
            }
        }
        if (out.ciGetGeometryGroupSlot < 0) {
            out.notes.push_back("ClientInstance::getGeometryGroup: not found near getResourcePackRepository");
        }
    } else {
        out.notes.push_back("ClientInstance pack/geometry accessors: skipped (missing repo slot or vtables)");
    }

    // 3) ResourcePackManager vtable & slot[2] load().
    uintptr_t rpmVt     = 0;
    uintptr_t rpmLoadVa = 0;
    for (auto const& cand : img.resolvePrimaryVtable("19ResourcePackManager")) {
        if (cand.slots.size() > 2u && looksLikeRpmLoad(img, cand.slots[2])) {
            rpmVt     = cand.vtable;
            rpmLoadVa = cand.slots[2];
            break;
        }
    }
    if (rpmLoadVa == 0 && mgRpmOff >= 0) {
        std::tie(rpmVt, rpmLoadVa) = findRpmVtableFromMgInit(img, ctx, mgRpmOff);
    }
    if (rpmVt != 0 && rpmLoadVa != 0) {
        out.rpmLoadSlot = 2;
        out.rpmLoadVa   = rpmLoadVa;
    } else {
        out.notes.push_back("ResourcePackManager::load: vtable or slot[2] not resolved");
        return;
    }

    // 4) rpmStackOff, PackInstance layout, Pack::getResource & string_view ABI.
    RpmExtractResult res;
    extractPackLoopFromRpmLoad(img, rpmLoadVa, false, true, true, -1, 0, res);

    if (res.rpmStackOff >= 0) out.rpmStackOff = res.rpmStackOff;
    else out.notes.push_back("ResourcePackManager::mStack offset not resolved");

    if (res.packInstanceStride > 0) out.packInstanceStride = res.packInstanceStride;
    else out.notes.push_back("PackInstance stride not resolved");

    if (res.packInstancePackOff >= 0) out.packInstancePackOff = res.packInstancePackOff;
    else out.notes.push_back("PackInstance::mPack offset not resolved");

    if (res.packInstanceSubpackIdxOff >= 0) out.packInstanceSubpackIdxOff = res.packInstanceSubpackIdxOff;
    else out.notes.push_back("PackInstance::mSubpackIndex offset not resolved");

    if (res.packGetResourceVa != 0) {
        out.packGetResourceVa             = res.packGetResourceVa;
        out.packGetResourceUsesStringView = res.hasStringViewVerdict ? res.packGetResourceUsesStringView : false;
    } else {
        out.notes.push_back("Pack::getResource not resolved");
    }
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

    resolvePackResourceAccessors(ctx);
}

} // namespace playback::platform::android::anchors_detail
