#include "playback/platform/android/mc/anchors/ResolveInternal.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/anchors/Arm64Decode.h"
#include "playback/platform/android/mc/anchors/PacketAnchors.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::platform::android::anchors_detail {

// Returns a bitmask of GP registers (bits 0..30) overwritten by instruction `w`.
// Call instructions (`bl`/`blr`) conservatively clobber caller-saved x0..x18 and x30.
[[nodiscard]] uint32_t overwrittenGpRegMask(uint32_t w) noexcept {
    auto bit = [](uint8_t r) noexcept -> uint32_t { return (r < 31u) ? (uint32_t{1} << r) : 0u; };

    if (auto const br = decBBl(w, 0); br && br->isBl) {
        return 0x4007FFFFu;
    }
    if (auto const rbr = decBrBlr(w); rbr && rbr->isBlr) {
        return 0x4007FFFFu;
    }
    // Branches / system / barriers (bits[28:26] == 101): only `mrs Xt, sysreg` writes GP Rt.
    if ((w & 0x1C000000u) == 0x14000000u) {
        if ((w & 0xFFF00000u) == 0xD5300000u) {
            return bit(static_cast<uint8_t>(w & 0x1Fu));
        }
        return 0u;
    }
    // Data Processing -- Immediate (bits[28:26] == 100): writes Rd (Rd=31 is SP or XZR).
    if ((w & 0x1C000000u) == 0x10000000u) {
        return bit(static_cast<uint8_t>(w & 0x1Fu));
    }
    // Data Processing -- Register (bits[27:25] == 101): writes Rd except ccmp/ccmn.
    if ((w & 0x0E000000u) == 0x0A000000u) {
        if ((w & 0x1FE00800u) == 0x1A400000u) return 0u;
        return bit(static_cast<uint8_t>(w & 0x1Fu));
    }
    // Data Processing -- Scalar FP / SIMD (bits[27:25] == 111): FP/SIMD->GP moves & converts.
    if ((w & 0x0E000000u) == 0x0E000000u) {
        if ((w & 0x5F20FC00u) == 0x1E200000u && ((w >> 16) & 7u) != 7u) {
            return bit(static_cast<uint8_t>(w & 0x1Fu));
        }
        if ((w & 0xBF20FC00u) == 0x0E003C00u) {
            return bit(static_cast<uint8_t>(w & 0x1Fu));
        }
        return 0u;
    }
    // Load / Store (bit 27 == 1, bit 25 == 0).
    if ((w & 0x0A000000u) == 0x08000000u) {
        uint32_t       mask = 0u;
        uint32_t const top3 = (w >> 27) & 7u;
        bool const     isV  = (w & 0x04000000u) != 0u;
        if (top3 == 5u) {
            if (!isV && (w & 0x00400000u) != 0u) {
                mask |= bit(static_cast<uint8_t>(w & 0x1Fu));
                mask |= bit(static_cast<uint8_t>((w >> 10) & 0x1Fu));
            }
            uint32_t const mode = (w >> 23) & 3u;
            if (mode == 1u || mode == 3u) {
                mask |= bit(static_cast<uint8_t>((w >> 5) & 0x1Fu));
            }
        } else if (top3 == 3u) {
            if (!isV && ((w >> 30) & 3u) != 3u) {
                mask |= bit(static_cast<uint8_t>(w & 0x1Fu));
            }
        } else if (top3 == 7u) {
            uint32_t const size = (w >> 30) & 3u;
            uint32_t const opc  = (w >> 22) & 3u;
            if (!isV && opc != 0u && !(size == 3u && opc == 2u)) {
                mask |= bit(static_cast<uint8_t>(w & 0x1Fu));
            }
            if ((w & 0x01200000u) == 0u) {
                uint32_t const wb = (w >> 10) & 3u;
                if (wb == 1u || wb == 3u) {
                    mask |= bit(static_cast<uint8_t>((w >> 5) & 0x1Fu));
                }
            }
        } else if (top3 == 1u && (w & 0x01000000u) == 0u) {
            if ((w & 0x00400000u) != 0u) {
                mask |= bit(static_cast<uint8_t>(w & 0x1Fu));
                if ((w & 0x00200000u) != 0u) {
                    mask |= bit(static_cast<uint8_t>((w >> 10) & 0x1Fu));
                }
            } else {
                mask |= bit(static_cast<uint8_t>((w >> 16) & 0x1Fu));
            }
        }
        return mask;
    }
    return 0u;
}

namespace {

[[nodiscard]] uint32_t updateTrackedRegMask(uint32_t mask, uint32_t w) noexcept {
    if (auto const mv = decMovXReg(w); mv && mv->dst < 31u) {
        if (mv->src < 31u && ((mask >> mv->src) & 1u) != 0u) {
            return mask | (uint32_t{1} << mv->dst);
        }
        return mask & ~(uint32_t{1} << mv->dst);
    }
    if (auto const add0 = decAddXUimm(w); add0 && add0->imm == 0 && add0->rd < 31u && add0->rn < 31u) {
        if (((mask >> add0->rn) & 1u) != 0u) {
            return mask | (uint32_t{1} << add0->rd);
        }
        return mask & ~(uint32_t{1} << add0->rd);
    }
    return mask & ~overwrittenGpRegMask(w);
}

} // namespace

// GuiData initializes the scale to 3.0f and stores its floating-point reciprocal next to it.
// The compiler can reorder the stores, use STP, or copy both floats from a constant pool.
void collectGuiScaleOffsets(
    RuntimeImage const& img,
    uintptr_t           fn,
    uint32_t const*     ins,
    size_t              count,
    std::set<int32_t>&  offsets
) {
    struct Store {
        size_t  index;
        int32_t off;
        bool    scale;
        bool    fp;
    };
    std::vector<Store>        stores;
    uint32_t                  thisRegs = 1u; // x0
    uint32_t                  threeW   = 0;
    uint32_t                  threeS   = 0;
    std::array<uintptr_t, 32> pages{};
    uint32_t                  pageRegs = 0, packedX = 0, packedD = 0;
    for (size_t i = 0; i < count; ++i) {
        uint32_t const w = ins[i];
        // D and X loads/stores differ only in the V bit for these addressing modes.
        bool const     simd  = (w & 0x04000000u) != 0u;
        uint32_t const gpOp  = w & ~0x04000000u;
        auto           store = decStrXUimm(gpOp);
        if (!store) store = decSturX(gpOp);
        if (store && ((simd ? packedD : packedX) & (1u << store->rt)) && (thisRegs & (1u << store->rn))
            && store->off >= 0x10 && store->off <= 0x200) {
            offsets.insert(store->off);
        }
        auto record = [&](uint8_t base, int32_t off, uint8_t rt, bool fp) {
            if (!(thisRegs & (1u << base)) || off < 0x10 || off > 0x200 + 4) return;
            bool const scale = ((fp ? threeS : threeW) & (1u << rt)) != 0u;
            if (!scale && !fp) return;
            for (auto it = stores.rbegin(); it != stores.rend() && i - it->index <= 32u; ++it) {
                if (scale && it->fp && it->off == off + 4) offsets.insert(off);
                if (fp && it->scale && off == it->off + 4) offsets.insert(it->off);
            }
            stores.push_back({i, off, scale, fp});
        };
        if (auto const sw = decStrWUimm(w)) {
            record(sw->rn, sw->off, sw->rt, false);
        } else if (auto const ss = decStrSUimm(w)) {
            record(ss->rn, ss->off, ss->rt, true);
        } else if (auto const pair = decStpWSigned(w & ~0x04000000u)) {
            // STP S and STP W share the signed offset encoding apart from the V bit.
            bool const fp = (w & 0x04000000u) != 0u;
            record(pair->rn, pair->off, pair->rt1, fp);
            record(pair->rn, pair->off + 4, pair->rt2, fp);
        }

        thisRegs = updateTrackedRegMask(thisRegs, w);
        if (!thisRegs) break;
        uint32_t const dst      = 1u << (w & 31u);
        uint32_t const src      = 1u << ((w >> 5) & 31u);
        uint32_t       fpWrites = 0;
        if ((w & 0x0E000000u) == 0x0E000000u || (w & 0x0E400000u) == 0x0C400000u) {
            fpWrites = dst;
            if ((w & 0x3E000000u) == 0x2C000000u) fpWrites |= 1u << ((w >> 10) & 31u);
        }
        packedD &= ~fpWrites;
        if ((w & 0x3F000000u) == 0x1C000000u) packedD &= ~dst;         // SIMD literal load
        if ((w & 0xFFFFFFE0u) == 0x1E211000u                           // FMOV Sd, #3.0
            || ((w & 0xFFFFFC00u) == 0x1E270000u && (threeW & src))) { // FMOV Sd, Wn
            threeS |= dst;
        } else {
            threeS &= ~fpWrites;
        }
        auto const bl  = decBBl(w, 0);
        auto const blr = decBrBlr(w);
        if ((bl && bl->isBl) || (blr && blr->isBlr)) {
            threeS  &= 0x0000FF00u; // s8-s15 are preserved
            packedD &= 0x0000FF00u;
        }
        uint32_t const overwritten  = overwrittenGpRegMask(w);
        threeW                     &= ~overwritten;
        if ((w & 0xFFFFFFE0u) == 0x52A80800u && (w & 31u) != 31u) { // MOVZ Wd, #0x4040, LSL #16
            threeW |= dst;
        }

        // Resolve the address before invalidating the base for LDR Xn, [Xn, #imm].
        uintptr_t const pc   = fn + i * 4u;
        uintptr_t       pool = 0;
        if (auto const ld = decLdrXUimm(gpOp); ld && (pageRegs & src)) {
            pool = pages[ld->rn] + ld->off;
        } else if ((gpOp & 0xFF000000u) == 0x58000000u) { // LDR Xt/Dt, literal
            pool = pc + signExt((w >> 5) & 0x7FFFFu, 19) * 4;
        }
        pageRegs &= ~overwritten;
        packedX  &= ~overwritten;
        if (auto const ad = decAdrp(w, pc); ad && ad->rd < 31u) {
            pages[ad->rd]  = ad->page;
            pageRegs      |= dst;
        }
        if (pool && img.isRodata(pool) && img.isReadableAddr(pool, sizeof(uint64_t))
            && img.readRelroU64(pool) == 0x3EAAAAAB40400000ULL) {
            if (simd) packedD |= dst;
            else if ((w & 31u) != 31u) packedX |= dst;
        }
    }
}

namespace {

// Scans [startIdx, endIdx) for consecutive 32-bit loads at `+offW` and `+(offW + 4)`
// (`0 <= offW <= 0x80`) from `resReg` before `xRes` is overwritten.
[[nodiscard]] std::optional<int32_t>
findResolutionWidthOffset(uint32_t const* ins, size_t startIdx, size_t endIdx, uint8_t resReg) noexcept {
    if (resReg >= 31u) return std::nullopt;
    constexpr int32_t kMaxOffW  = 0x80;
    constexpr size_t  kNumSlots = static_cast<size_t>(kMaxOffW / 4 + 3);

    std::array<int, kNumSlots> firstLdr{};
    std::array<int, kNumSlots> firstLdp{};
    firstLdr.fill(-1);
    firstLdp.fill(-1);

    uint32_t resRegs = uint32_t{1} << resReg;
    for (size_t k = startIdx; k < endIdx; ++k) {
        uint32_t const w = ins[k];
        if (w == kInsnRet) break;
        if (auto const br = decBrBlr(w); br && !br->isBlr) break;

        if (auto const ld = decLdrWUimm(w);
            ld && ld->rn < 31u && ((resRegs >> ld->rn) & 1u) != 0u && ld->off >= 0 && ld->off <= kMaxOffW + 8) {
            size_t const idx = static_cast<size_t>(ld->off / 4);
            if (firstLdr[idx] < 0) firstLdr[idx] = static_cast<int>(k);
        } else if (auto const ldp = decLdpWSigned(w); ldp && ldp->rn < 31u && ((resRegs >> ldp->rn) & 1u) != 0u
                                                      && ldp->off >= 0 && ldp->off <= kMaxOffW + 4) {
            size_t const idx = static_cast<size_t>(ldp->off / 4);
            if (firstLdp[idx] < 0) firstLdp[idx] = static_cast<int>(k);
        }

        resRegs = updateTrackedRegMask(resRegs, w);
        if (resRegs == 0u) break;
    }

    int     bestPos  = 0x7FFFFFFF;
    int32_t bestOffW = -1;
    auto    consider = [&](int32_t offW, int pos) noexcept {
        if (pos < bestPos || (pos == bestPos && (bestOffW < 0 || offW < bestOffW))) {
            bestPos  = pos;
            bestOffW = offW;
        }
    };

    for (size_t i = 0u; i + 1u < kNumSlots; ++i) {
        int32_t const offW = static_cast<int32_t>(i * 4u);
        if (offW > kMaxOffW) break;
        // Flags follow height, either loaded separately or as the second half of a pair.
        if (firstLdr[i + 2] < 0 && firstLdp[i + 1] < 0) continue;
        if (firstLdr[i] >= 0 && firstLdr[i + 1u] >= 0) {
            consider(offW, std::max(firstLdr[i], firstLdr[i + 1u]));
        }
        if (firstLdr[i] >= 0 && firstLdp[i + 1u] >= 0) {
            consider(offW, std::max(firstLdr[i], firstLdp[i + 1u]));
        }
        if (firstLdp[i] >= 0) {
            int const  diff              = (i > 0u && firstLdr[i - 1u] >= 0) ? (firstLdr[i - 1u] - firstLdp[i]) : 100;
            bool const pairedWithPrevLdr = (diff >= -12 && diff <= 12);
            if (!pairedWithPrevLdr) {
                consider(offW, firstLdp[i]);
            }
        }
    }
    if (bestOffW >= 0) return bestOffW;
    return std::nullopt;
}

struct BgfxResolutionOffsets {
    int32_t resolutionOff = -1;
    int32_t widthOff      = -1;
    int32_t heightOff     = -1;
    int32_t flagsOff      = -1;
};

[[nodiscard]] std::optional<BgfxResolutionOffsets>
extractBgfxRenderFrameResolution(RuntimeImage const& img, uintptr_t submitVa) noexcept {
    auto const [bytes, ins, cnt] = img.getFuncInsns(submitVa, 256u);
    if (!ins || cnt == 0u) return std::nullopt;

    uint32_t rfRegs = uint32_t{1} << 1u; // x1 = RenderFrame*
    int32_t  spill  = -1;
    for (size_t i = 0u; i < cnt && (rfRegs != 0u || spill >= 0); ++i) {
        uint32_t const w = ins[i];
        if (auto st = decStrXUimm(w); st && st->rn == 31) {
            if (rfRegs & (1u << st->rt)) spill = st->off;
            else if (spill == st->off) spill = -1;
        }
        if (auto ld = decLdrXUimm(w); ld && ld->rn == 31 && ld->off == spill && ld->rt < 31) {
            rfRegs |= 1u << ld->rt;
            continue;
        }
        // Large frame offsets can be materialized with MOVZ/MOVK before the register ADD.
        if ((w & 0xffe0fc00u) == 0x8b000000u && (rfRegs & (1u << ((w >> 5) & 31u)))) {
            uint32_t const reg  = (w >> 16) & 31u;
            uint32_t       high = 0;
            for (size_t j = i; j > 0 && i - j < 40;) {
                uint32_t const part = ins[--j];
                if ((part & 0xfff0001fu) == (0x72a00000u | reg) && !high) {
                    high = ((part >> 5) & 0x7fffu) << 16;
                    continue;
                }
                if (auto lo = decMovzW(part); lo && lo->rd == reg && high) {
                    if (auto width = findResolutionWidthOffset(ins, i + 1, std::min(cnt, i + 128), w & 31u)) {
                        return BgfxResolutionOffsets{
                            static_cast<int32_t>(high | lo->imm16),
                            *width,
                            *width + 4,
                            *width + 8
                        };
                    }
                    break;
                }
                if (overwrittenGpRegMask(part) & (1u << reg)) break;
            }
        }
        if (auto const addHi = decAddXUimmLsl12(w);
            addHi && addHi->imm > 0 && addHi->rd < 31u && addHi->rn < 31u && ((rfRegs >> addHi->rn) & 1u) != 0u) {
            uint8_t const xTmp     = addHi->rd;
            size_t const  loWinEnd = std::min(cnt, i + 13u);
            for (size_t j = i + 1u; j < loWinEnd; ++j) {
                uint32_t const wLo = ins[j];
                if (wLo == kInsnRet) break;
                if (auto const br = decBrBlr(wLo); br && !br->isBlr) break;

                if (auto const addLo = decAddXUimm(wLo); addLo && addLo->rd < 31u && addLo->rn == xTmp) {
                    int32_t const baseOff = static_cast<int32_t>(
                        (static_cast<uint32_t>(addHi->imm) << 12) | static_cast<uint32_t>(addLo->imm)
                    );
                    size_t const resWinEnd = std::min(cnt, j + 128u);
                    if (auto const offW = findResolutionWidthOffset(ins, j + 1u, resWinEnd, addLo->rd)) {
                        return BgfxResolutionOffsets{baseOff, *offW, *offW + 4, *offW + 8};
                    }
                }
                if ((overwrittenGpRegMask(wLo) & (uint32_t{1} << xTmp)) != 0u) break;
            }
        }
        rfRegs = updateTrackedRegMask(rfRegs, w);
    }
    return std::nullopt;
}

struct GlResize {
    uintptr_t resize = 0;
    int32_t   fbo    = -1;
    int32_t   msaa   = -1;
};

std::optional<GlResize> extractGlResize(RuntimeImage const& img, uintptr_t update) {
    auto const [bytes, code, n] = img.getFuncInsns(update, 160);
    GlResize result;
    for (size_t i = 0; i + 4 < n; ++i) {
        auto const a = decLdrWUimm(code[i]);
        auto const b = decLdrWUimm(code[i + 1]);
        if (!a || !b || a->rn != b->rn || b->off != a->off + 4 || a->rt == b->rt) continue;
        size_t cmp = i + 2;
        if (auto addr = decAddXUimm(code[cmp]); addr && addr->rn == b->rn && addr->imm == b->off) ++cmp;
        if (cmp + 2 >= n || code[cmp] != (0x6b00001fu | (uint32_t(b->rt) << 16) | (uint32_t(a->rt) << 5))
            || (code[cmp + 1] & 0xff00001fu) != 0x54000000u || (code[cmp + 2] & 0xff00001fu) != (0x34000000u | b->rt))
            continue;
        for (size_t j = i; j > 0;) {
            auto const hi = decAddXUimmLsl12(code[--j]);
            if (!hi || hi->rd != a->rn || hi->rn != 0) continue;
            if (result.fbo >= 0) return std::nullopt;
            result.fbo  = (hi->imm << 12) + a->off;
            result.msaa = (hi->imm << 12) + b->off;
            break;
        }
    }
    if (result.fbo < 0) return std::nullopt;
    // The initialized path computes the sample count immediately after resizing.
    for (size_t i = 4; i + 3 < n; ++i) {
        auto const call = decBBl(code[i], update + i * 4);
        if (!call || !call->isBl || !img.isText(call->target) || (code[i - 4] & 0xffe0fc1fu) != 0x8b000000u) continue;
        auto const flags = decMovWReg(code[i - 1]);
        if (!flags || flags->dst != 3 || (code[i + 1] & ~31u) != 0x528000e0u || (code[i + 2] & ~31u) != 0x52800020u)
            continue;
        if ((code[i + 3] & ~31u) != (0x6a401000u | (uint32_t(flags->src) << 16) | ((code[i + 1] & 31u) << 5))) continue;
        if (result.resize) return std::nullopt;
        result.resize = call->target;
    }
    if (!result.resize) return std::nullopt;
    return result;
}

void resolveGlExport(RuntimeImage const& img, AndroidGameAnchors& out, std::vector<uintptr_t> const& slots) {
    std::vector<std::tuple<int, BgfxResolutionOffsets, uintptr_t, GlResize>> matches;
    for (size_t s = 0; s < slots.size(); ++s) {
        auto const res = extractBgfxRenderFrameResolution(img, slots[s]);
        if (!res) continue;
        auto const [bytes, code, n] = img.getFuncInsns(slots[s], 384);
        for (size_t i = 0; i < n; ++i) {
            auto const call = decBBl(code[i], slots[s] + i * 4);
            if (!call || !call->isBl || !img.isText(call->target)) continue;
            if (auto gl = extractGlResize(img, call->target))
                matches.emplace_back(static_cast<int>(s), *res, call->target, *gl);
        }
    }
    if (matches.size() != 1) {
        if (!slots.empty())
            out.notes.push_back(
                "RendererContextGL::submit: expected one resolution and resize chain, got "
                + std::to_string(matches.size())
            );
        return;
    }
    auto const& [slot, res, update, gl] = matches.front();
    out.bgfxGlSubmitSlot                = slot;
    out.bgfxGlSubmitVa                  = slots[slot];
    out.bgfxRenderFrameResolutionOff    = res.resolutionOff;
    out.bgfxRenderFrameWidthOff         = res.widthOff;
    out.bgfxRenderFrameHeightOff        = res.heightOff;
    out.bgfxRenderFrameFlagsOff         = res.flagsOff;
    out.bgfxGlUpdateResolutionVa        = update;
    out.bgfxGlContextResizeVa           = gl.resize;
    out.bgfxGlBackBufferFboOff          = gl.fbo;
    out.bgfxGlMsaaBackBufferFboOff      = gl.msaa;
}

// Permit entry hints and a frame record around the otherwise trivial setter.
std::optional<int32_t> lowFreqSetterOffset(RuntimeImage const& img, uintptr_t fn) {
    auto const [size, ins, count] = img.getFuncInsns(fn, 16u);
    if (!ins || size > 16u * 4u) return std::nullopt;
    std::optional<int32_t> offset;
    for (size_t i = 0; i < count; ++i) {
        uint32_t const w = ins[i];
        if (w == kInsnRet) return offset;
        if ((w & 0xFFFFF01Fu) == 0xD503201Fu) continue; // HINT (including BTI/PAC)
        if ((w & 0xFFC003FFu) == 0xD10003FFu || (w & 0xFFC003FFu) == 0x910003FFu
            || (w & 0xFFC003FFu) == 0x910003FDu) continue; // sub/add sp or set fp
        if ((w & 0xFE407FFFu) == 0xA8007BFDu || (w & 0xFE407FFFu) == 0xA8407BFDu) continue; // stp/ldp fp,lr
        auto const st = decStrbUimm(w);
        if (offset || !st || st->rn != 0u || st->rt != 1u || st->off <= 0) break;
        offset = st->off;
    }
    return std::nullopt;
}

// Track register value identities so a reload or a call cannot reuse a stale receiver.
void collectInlineLowFreqOffsets(uint32_t const* ins, size_t count, size_t call, std::set<int32_t>& offsets) {
    constexpr size_t radius = 32u;
    std::array<size_t, 31> values{};
    size_t next = 0;
    for (auto& value : values) value = ++next;
    size_t receiver = 0;
    std::vector<std::pair<size_t, int32_t>> stores;
    for (size_t i = call > radius ? call - radius : 0; i < std::min(count, call + radius + 1u); ++i) {
        uint32_t const w = ins[i];
        if (i == call) receiver = values[0];
        auto const direct = decBBl(w, 0);
        auto const indirect = decBrBlr(w);
        if (w == kInsnRet || (direct && !direct->isBl) || (indirect && !indirect->isBlr)) {
            if (i > call) break;
            stores.clear();
            for (auto& value : values) value = ++next;
            continue;
        }
        if (auto st = decStrbUimm(w); st && st->rn < 31u && st->off >= 0x100 && st->off <= 0x600) {
            stores.emplace_back(values[st->rn], st->off);
        }
        if (auto mv = decMovXReg(w); mv && mv->dst < 31u && mv->src < 31u) {
            values[mv->dst] = values[mv->src];
        } else {
            uint32_t const writes = overwrittenGpRegMask(w);
            for (size_t r = 0; r < values.size(); ++r) {
                if (writes & (1u << r)) values[r] = ++next;
            }
        }
    }
    for (auto const& [base, off] : stores) {
        if (base == receiver) offsets.insert(off);
    }
}

bool hasVirtualDispatch(RuntimeImage const& img, uintptr_t fn) {
    auto const [start, end] = img.funcBounds(fn);
    auto const [ins, count] = img.getInsns(start, (end - start) / 4u);
    uint32_t tables = 0, slots = 0;
    for (size_t i = 0; i < count; ++i) {
        uint32_t const w = ins[i];
        auto const br = decBrBlr(w);
        if (br && (slots & (1u << br->rn))) return true;
        auto const direct = decBBl(w, 0);
        if (w == kInsnRet || (br && !br->isBlr) || (direct && !direct->isBl)) {
            tables = slots = 0;
            continue;
        }
        auto const ld = decLdrXUimm(w);
        bool const fromTable = ld && (tables & (1u << ld->rn));
        tables = updateTrackedRegMask(tables, w);
        slots  = updateTrackedRegMask(slots, w);
        if (ld && ld->rt < 31u && ld->rn < 31u) {
            if (fromTable) slots |= 1u << ld->rt;
            if (ld->off == 0) tables |= 1u << ld->rt;
        }
    }
    return false;
}

} // namespace

void resolveGraphicsAndRenderChunkAnchors(ResolveContext& ctx) {
    auto&       img                      = ctx.img;
    auto&       out                      = ctx.out;
    auto const& ciSlots                  = ctx.getSlots("ClientInstance");
    auto const& lrcSlots                 = ctx.getSlots("LevelRendererCamera");
    auto const& hitsClearColorDepthScene = ctx.hitsClearColorDepthScene;
    auto const& hitsLrcRenderSky         = ctx.hitsLrcRenderSky;
    auto const& hitsLrcRenderClouds      = ctx.hitsLrcRenderClouds;
    auto const& hitsRenderChunkBuild     = ctx.hitsRenderChunkBuild;
    auto const& branchCallerMap          = ctx.branchCallerMap;
    auto const& mgUpdateGraphicsBodyVa   = ctx.mgUpdateGraphicsBodyVa;
    auto const& mcFrameUpdateVa          = ctx.mcFrameUpdateVa;

    // G) Export frame / throttling (A5.1) & Solid Sky SceneClearPass (A5.5) anchors (optional;
    // misses append to out.notes, never out.errors).
    {
        // G1) GameRenderer::setLowFrequencyUIRender & offset from non-updateGraphics BL callers of
        // GameRenderer::renderCurrentFrame.
        if (out.gameRendererRenderCurrentFrameVa != 0) {
            std::set<uintptr_t>    callerFns;
            std::vector<uintptr_t> veneerTargets;
            if (auto it = branchCallerMap.find(out.gameRendererRenderCurrentFrameVa); it != branchCallerMap.end()) {
                for (BranchCallerHit const& hit : it->second) {
                    if (hit.isBl) {
                        uintptr_t const cf = img.funcBounds(hit.pc).first;
                        if (img.isText(cf) && cf != mgUpdateGraphicsBodyVa && cf != mcFrameUpdateVa) {
                            callerFns.insert(cf);
                        }
                    } else if (img.resolveVeneer(hit.pc) == out.gameRendererRenderCurrentFrameVa) {
                        veneerTargets.push_back(hit.pc);
                    }
                }
            }
            if (!veneerTargets.empty()) {
                auto const veneerCallers = img.findBranchCallersBatch(veneerTargets);
                for (auto const& [vPc, vHits] : veneerCallers) {
                    (void)vPc;
                    for (BranchCallerHit const& hit : vHits) {
                        if (!hit.isBl) continue;
                        uintptr_t const cf = img.funcBounds(hit.pc).first;
                        if (img.isText(cf) && cf != mgUpdateGraphicsBodyVa && cf != mcFrameUpdateVa) {
                            callerFns.insert(cf);
                        }
                    }
                }
            }

            std::set<std::pair<uintptr_t, int32_t>> lowFreqHits;
            for (uintptr_t callerFn : callerFns) {
                auto const [sz, insns, cnt] = img.getFuncInsns(callerFn, 4096u);
                (void)sz;
                if (!insns) continue;
                for (size_t i = 0u; i < cnt; ++i) {
                    auto const br = decBBl(insns[i], callerFn + i * 4u);
                    if (!br || !br->isBl) continue;
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (!img.isText(tgt) || img.isPltStub(tgt) || img.funcSize(tgt) != 8u) continue;
                    auto const [lIns, lCnt] = img.getInsns(tgt, 2u);
                    if (lCnt != 2u || lIns[1] != 0xD65F03C0u) continue;
                    auto const st = decStrbUimm(lIns[0]);
                    if (st && st->rt == 1u && st->rn == 0u && st->off > 0) {
                        lowFreqHits.emplace(tgt, st->off);
                    }
                }
            }
            if (lowFreqHits.size() == 1u) {
                out.gameRendererSetLowFreqUIRenderVa = lowFreqHits.begin()->first;
                out.gameRendererLowFreqUIRenderOff   = lowFreqHits.begin()->second;
            }
            if (out.gameRendererSetLowFreqUIRenderVa == 0) {
                auto const callers = img.findBranchCallersBatch({out.gameRendererRenderCurrentFrameVa});
                for (auto const& [target, hits] : callers) {
                    (void)target;
                    for (auto const& hit : hits) {
                        if (!hit.isBl) continue;
                        uintptr_t const fn = img.funcBounds(hit.pc).first;
                        if (img.isText(fn) && !img.isPltStub(fn)) callerFns.insert(fn);
                    }
                }
                std::set<int32_t> inlineOffsets;
                for (uintptr_t fn : callerFns) {
                    auto const [start, end] = img.funcBounds(fn);
                    auto const [ins, count] = img.getInsns(start, (end - start) / 4u);
                    for (size_t i = 0; i < count; ++i) {
                        auto const br = decBBl(ins[i], start + i * 4u);
                        if (!br || !br->isBl) continue;
                        uintptr_t const tgt = img.resolveVeneer(br->target);
                        if (tgt == out.gameRendererRenderCurrentFrameVa) {
                            collectInlineLowFreqOffsets(ins, count, i, inlineOffsets);
                        } else if (img.isText(tgt) && !img.isPltStub(tgt)) {
                            if (auto off = lowFreqSetterOffset(img, tgt)) lowFreqHits.emplace(tgt, *off);
                        }
                    }
                }
                if (lowFreqHits.size() == 1u) {
                    out.gameRendererSetLowFreqUIRenderVa = lowFreqHits.begin()->first;
                    out.gameRendererLowFreqUIRenderOff   = lowFreqHits.begin()->second;
                } else {
                    if (inlineOffsets.size() == 1u) out.gameRendererLowFreqUIRenderOff = *inlineOffsets.begin();
                    out.notes.push_back(
                        "GameRenderer::setLowFrequencyUIRender: expected 1 candidate, got "
                        + std::to_string(lowFreqHits.size()) + "; inline offsets: " + std::to_string(inlineOffsets.size())
                    );
                }
            }
        }

        // G2) ClientInstance::setClientUpdateAndRenderThrottling & 3 field offsets.
        if (ciSlots.size() >= 4u) {
            struct ThrottlingCand {
                int       slot      = -1;
                uintptr_t va        = 0;
                int32_t   enabled   = -1;
                int32_t   tickFreq  = -1;
                int32_t   renderFrq = -1;
            };
            std::vector<ThrottlingCand> cands;
            for (size_t idx = 0u; idx + 3u < ciSlots.size(); ++idx) {
                uintptr_t const fn = img.resolveVeneer(ciSlots[idx]);
                if (!img.isText(fn) || img.isPltStub(fn) || img.funcSize(fn) != 16u) continue;
                auto const [ins, cnt] = img.getInsns(fn, 4u);
                if (cnt != 4u || ins[3] != 0xD65F03C0u) continue;

                int32_t offB = -1;
                int32_t offW = -1;
                int32_t offS = -1;
                for (size_t k = 0u; k < 3u; ++k) {
                    if (auto const sb = decStrbUimm(ins[k]); sb && sb->rt == 1u && sb->rn == 0u) {
                        offB = sb->off;
                    } else if (auto const sw = decStrWUimm(ins[k]); sw && sw->rt == 2u && sw->rn == 0u) {
                        offW = sw->off;
                    } else if (auto const ss = decStrSUimm(ins[k]); ss && ss->rt == 0u && ss->rn == 0u) {
                        offS = ss->off;
                    }
                }
                if (offB <= 0 || offW != offB + 4 || offS != offB + 8) continue;

                uintptr_t const g1 = img.resolveVeneer(ciSlots[idx + 1u]);
                uintptr_t const g2 = img.resolveVeneer(ciSlots[idx + 2u]);
                uintptr_t const g3 = img.resolveVeneer(ciSlots[idx + 3u]);
                if (!img.isText(g1) || !img.isText(g2) || !img.isText(g3)) continue;

                auto const [g1Ins, g1Cnt] = img.getInsns(g1, 2u);
                auto const [g2Ins, g2Cnt] = img.getInsns(g2, 2u);
                auto const [g3Ins, g3Cnt] = img.getInsns(g3, 2u);
                if (g1Cnt < 1u || g2Cnt != 2u || g3Cnt != 2u) continue;

                auto const ld1 = decLdrbUimm(g1Ins[0]);
                auto const ld2 = decLdrWUimm(g2Ins[0]);
                auto const ld3 = decLdrSUimm(g3Ins[0]);
                if (!ld1 || ld1->rn != 0u || ld1->off != offB) continue;
                if (!ld2 || ld2->rt != 0u || ld2->rn != 0u || ld2->off != offW || g2Ins[1] != 0xD65F03C0u) continue;
                if (!ld3 || ld3->rt != 0u || ld3->rn != 0u || ld3->off != offS || g3Ins[1] != 0xD65F03C0u) continue;
                if (img.funcSize(g2) != 8u || img.funcSize(g3) != 8u) continue;

                cands.push_back({static_cast<int>(idx), fn, offB, offW, offS});
            }
            if (cands.size() == 1u) {
                out.ciSetThrottlingSlot       = cands[0].slot;
                out.ciSetThrottlingVa         = cands[0].va;
                out.ciThrottlingEnabledOff    = cands[0].enabled;
                out.ciThrottlingTickFreqOff   = cands[0].tickFreq;
                out.ciThrottlingRenderFreqOff = cands[0].renderFrq;
            } else {
                out.notes.push_back(
                    "ClientInstance::setClientUpdateAndRenderThrottling: expected 1 candidate, got "
                    + std::to_string(cands.size())
                );
            }
        }

        // G3) Solid Sky SceneClearPass (`"[ClearColorDepth][Scene]"` -> create -> vtable[+0x30]
        // execute -> bgfx::setViewClear).
        auto decAddXSpImm = [](uint32_t w) noexcept -> std::optional<AddImmOp> {
            if ((w & 0xFF800000u) != 0x91000000u) return std::nullopt;
            uint8_t const rn = static_cast<uint8_t>((w >> 5) & 0x1Fu);
            if (rn != 31u) return std::nullopt;
            int32_t imm = static_cast<int32_t>((w >> 10) & 0xFFFu);
            if ((w & 0x00400000u) != 0u) imm <<= 12;
            return AddImmOp{static_cast<uint8_t>(w & 0x1Fu), rn, imm};
        };

        // Render graph closures store the vtable address point; slot 6 executes the pass.
        enum class ClosureScan { Direct, IncludeStack, FirstInPass };
        auto closureExecutors = [&](uintptr_t start, size_t limit, ClosureScan mode = ClosureScan::Direct) {
            std::set<uintptr_t> result;
            auto const [size, ins, count] = img.getFuncInsns(start, limit);
            (void)size;
            for (size_t i = 0; i + 2u < count; ++i) {
                auto const ad = decAdrp(ins[i], start + i * 4u);
                if (!ad) continue;
                for (size_t j = i + 1u; j < std::min(count, i + 8u); ++j) {
                    auto const add = decAddXUimm(ins[j]);
                    if (!add || add->rn != ad->rd) continue;
                    uintptr_t vt       = ad->page + static_cast<uintptr_t>(add->imm);
                    uint8_t   reg      = add->rd;
                    bool      adjusted = false;
                    for (size_t k = j + 1u; k < std::min(count, j + 8u); ++k) {
                        if (decBBl(ins[k], start + k * 4u)) break;
                        if (auto const adj = decAddXUimm(ins[k]);
                            !adjusted && adj && adj->rn == reg && (adj->imm == 8 || adj->imm == 16)) {
                            vt       += static_cast<uintptr_t>(adj->imm);
                            reg       = adj->rd;
                            adjusted  = true;
                            continue;
                        }
                        auto const st = decStrXUimm(ins[k]);
                        if (mode != ClosureScan::Direct) {
                            // Heap closures can pair the vptr with a capture; small closures live on the stack.
                            auto const pair = decStpXSigned(ins[k]);
                            if (!(st && st->rt == reg && (st->off == 0 || st->rn == 31u))
                                && !(pair && pair->rt1 == reg && (pair->off == 0 || pair->rn == 31u)))
                                continue;
                        } else if (!st || st->rt != reg || st->off != 0) continue;
                        if (vt < img.relroRange.start + 16u || vt + 0x38u > img.relroRange.end) break;
                        if (img.readRelroI64(vt - 16u) != 0) break;
                        auto const ti = mc::stripTag(img.readRelroU64(vt - 8u));
                        if (!img.isReadableAddr(ti, 16u)) break;
                        auto const raw  = mc::stripTag(img.readRelroU64(vt + 0x30u));
                        auto const exec = img.resolveVeneer(raw);
                        if (img.isText(exec) && !img.isPltStub(exec)) {
                            result.insert(exec);
                            if (mode == ClosureScan::FirstInPass) return result;
                        }
                        break;
                    }
                    break;
                }
            }
            return result;
        };

        auto const clearXrefs = ctx.collectXrefs(hitsClearColorDepthScene);
        if (clearXrefs.size() != 1u) {
            out.notes.push_back(
                "SceneClearPass: expected 1 xref for [ClearColorDepth][Scene], got " + std::to_string(clearXrefs.size())
            );
        } else {
            uintptr_t const xrefPc      = clearXrefs[0];
            auto const [fnStart, fnEnd] = img.funcBounds(xrefPc);
            size_t const availCnt       = (fnEnd > xrefPc) ? static_cast<size_t>((fnEnd - xrefPc) / 4u) : 0u;
            auto const [xIns, xCnt]     = img.getInsns(xrefPc, std::min<size_t>(availCnt, 64u));
            uint8_t strReg              = 31u;
            size_t  strAddIdx           = 0u;
            if (xIns && xCnt >= 2u) {
                if (auto const ad = decAdrp(xIns[0], xrefPc)) {
                    for (size_t j = 1u; j < std::min<size_t>(xCnt, 16u); ++j) {
                        if (auto const add = decAddXUimm(xIns[j]); add && add->rn == ad->rd) {
                            strReg    = add->rd;
                            strAddIdx = j;
                            break;
                        }
                    }
                }
            }

            // Locate the std::string construction on the stack (`add x0, sp, #spOff; mov x1, strReg; bl`),
            // then follow forward to the first non-PLT BL passing `add x1, sp, #spOff` as x1.
            std::optional<int32_t> strSpOff;
            size_t                 ctorBlIdx = 0u;
            if (strReg != 31u) {
                for (size_t i = strAddIdx + 1u; i < xCnt; ++i) {
                    auto const br = decBBl(xIns[i], xrefPc + i * 4u);
                    if (!br || !br->isBl) continue;
                    size_t const           winStart = (i > 4u) ? (i - 4u) : (strAddIdx + 1u);
                    bool                   passStr  = (strReg == 1u);
                    std::optional<int32_t> spOff;
                    for (size_t k = winStart; k < i; ++k) {
                        if (decBBl(xIns[k], xrefPc + k * 4u)) {
                            passStr = (strReg == 1u);
                            spOff.reset();
                            continue;
                        }
                        if (auto const mv = decMovXReg(xIns[k]); mv && mv->dst == 1u && mv->src == strReg) {
                            passStr = true;
                        }
                        if (auto const add = decAddXSpImm(xIns[k]); add && add->rd == 0u) {
                            spOff = add->imm;
                        }
                    }
                    if (passStr && spOff) {
                        strSpOff  = *spOff;
                        ctorBlIdx = i;
                        break;
                    }
                }
            }

            if (strSpOff) {
                for (size_t i = ctorBlIdx + 1u; i < xCnt; ++i) {
                    auto const br = decBBl(xIns[i], xrefPc + i * 4u);
                    if (!br || !br->isBl) continue;
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (!img.isText(tgt) || img.isPltStub(tgt)) continue;
                    size_t const winStart = (i > 6u) ? (i - 6u) : (ctorBlIdx + 1u);
                    bool         passX1   = false;
                    for (size_t k = i; k-- > winStart;) {
                        if (decBBl(xIns[k], xrefPc + k * 4u)) break;
                        if (auto const add = decAddXSpImm(xIns[k]); add && add->rd == 1u && add->imm == *strSpOff) {
                            passX1 = true;
                            break;
                        }
                    }
                    if (passX1) {
                        out.sceneClearPassCreateVa     = tgt;
                        out.sceneClearPassNameArgIndex = 1;
                        break;
                    }
                }
            }

            // Inline string construction can interleave the stack stores and argument setup.
            // Identify the stack slot(s) holding the heap-allocated [ClearColorDepth][Scene] string,
            // then require one unambiguous (target, nameArg) pair across the scan window.
            if (!out.sceneClearPassCreateVa && strReg != 31u) {
                std::set<int32_t>                        qStores;
                std::vector<std::pair<uint8_t, int32_t>> xSpStores;
                uint32_t                                 qFromStrMask = 0;
                uint32_t                                 heapRegMask  = 0;
                for (size_t i = strAddIdx + 1u; i < xCnt; ++i) {
                    auto const w = xIns[i];
                    if (w == kInsnRet) break;
                    if (auto const br = decBBl(w, 0); br && br->isBl) {
                        heapRegMask &= ~0x7FFFFu;
                    } else if (auto const brr = decBrBlr(w); brr && brr->isBlr) {
                        heapRegMask &= ~0x7FFFFu;
                    } else if (auto const mv = decMovXReg(w); mv && mv->dst < 31u) {
                        if (mv->src < 31u && (heapRegMask & (1u << mv->src)) != 0u) {
                            heapRegMask |= (1u << mv->dst);
                        } else {
                            heapRegMask &= ~(1u << mv->dst);
                        }
                    } else {
                        auto clearHeapReg = [&](uint8_t rd) {
                            if (rd < 31u) heapRegMask &= ~(1u << rd);
                        };
                        if (auto const op = decAddXUimm(w)) clearHeapReg(op->rd);
                        else if (auto const op = decAddXSpImm(w)) clearHeapReg(op->rd);
                        else if (auto const op = decAdrp(w, 0)) clearHeapReg(op->rd);
                        else if (auto const op = decLdrXUimm(w)) clearHeapReg(op->rt);
                        else if (auto const op = decLdrWUimm(w)) clearHeapReg(op->rt);
                        else if (auto const op = decLdrbUimm(w)) clearHeapReg(op->rt);
                        else if (auto const op = decMovzW(w)) clearHeapReg(op->rd);
                        else if (auto const op = decMovWReg(w)) clearHeapReg(op->dst);
                        else if (auto const op = decMovWWzr(w)) clearHeapReg(*op);
                    }
                    if (auto const ld = decLdrQUimm(w)) {
                        if (ld->rn == strReg && ld->off == 0) {
                            qFromStrMask |= (1u << ld->rt);
                        } else {
                            qFromStrMask &= ~(1u << ld->rt);
                        }
                    }
                    if (auto const st = decStrQUimm(w)) {
                        if (st->rn == 31u) {
                            qStores.insert(st->off);
                        } else if ((qFromStrMask & (1u << st->rt)) != 0u) {
                            heapRegMask |= (1u << st->rn);
                        }
                    }
                    if (auto const st = decStpXSigned(w); st && st->rn == 31u) {
                        qStores.insert(st->off);
                    }
                    if (auto const st = decStrXUimm(w); st && st->rn == 31u && st->off >= 0x10) {
                        xSpStores.emplace_back(st->rt, st->off);
                    }
                }
                std::set<int32_t> stringSlots;
                for (auto const& [rt, off] : xSpStores) {
                    if ((heapRegMask & (1u << rt)) != 0u && qStores.contains(off - 0x10)) {
                        stringSlots.insert(off - 0x10);
                    }
                }

                std::set<std::pair<uintptr_t, int32_t>> candidates;
                std::array<std::optional<int32_t>, 4>   args{};
                for (size_t i = 0; i < xCnt; ++i) {
                    auto const w = xIns[i];
                    if (w == kInsnRet) break;
                    if (auto const br = decBBl(w, xrefPc + i * 4u)) {
                        if (br->isBl) {
                            auto const tgt = img.resolveVeneer(br->target);
                            if (i > strAddIdx && img.isText(tgt) && !img.isPltStub(tgt)) {
                                int32_t reg = 0;
                                for (size_t j = 0; j < args.size(); ++j) {
                                    auto const& arg = args[j];
                                    if (!arg || !stringSlots.contains(*arg)) continue;
                                    if (reg != 0) {
                                        reg = -1;
                                        break;
                                    }
                                    reg = static_cast<int32_t>(j + 1u);
                                }
                                if (reg == 1 || reg == 3 || reg == 4) candidates.emplace(tgt, reg);
                            }
                        }
                        args = {};
                        continue;
                    }
                    if (decBrBlr(w)) {
                        args = {};
                        continue;
                    }
                    if (auto const add = decAddXSpImm(w); add && add->rd >= 1u && add->rd <= 4u) {
                        args[add->rd - 1u] = add->imm;
                    } else {
                        auto clearArgReg = [&](uint8_t rd) {
                            if (rd >= 1u && rd <= 4u) args[rd - 1u].reset();
                        };
                        if (auto const op = decMovXReg(w)) clearArgReg(op->dst);
                        else if (auto const op = decAddXUimm(w)) clearArgReg(op->rd);
                        else if (auto const op = decAdrp(w, 0)) clearArgReg(op->rd);
                        else if (auto const op = decLdrXUimm(w)) clearArgReg(op->rt);
                        else if (auto const op = decLdrWUimm(w)) clearArgReg(op->rt);
                        else if (auto const op = decLdrbUimm(w)) clearArgReg(op->rt);
                        else if (auto const op = decMovzW(w)) clearArgReg(op->rd);
                        else if (auto const op = decMovWReg(w)) clearArgReg(op->dst);
                        else if (auto const op = decMovWWzr(w)) clearArgReg(*op);
                    }
                }
                if (candidates.size() == 1u) {
                    out.sceneClearPassCreateVa     = candidates.begin()->first;
                    out.sceneClearPassNameArgIndex = candidates.begin()->second;
                }
            }

            if (out.sceneClearPassCreateVa == 0) {
                out.notes.push_back("SceneClearPass: create function BL not found after [ClearColorDepth][Scene]");
            } else {
                std::set<std::pair<uintptr_t, uintptr_t>> execAndClear;
                auto findClear = [&](uintptr_t execVa) {
                    auto const [eSz, eIns, eCnt] = img.getFuncInsns(execVa, 256u);
                    (void)eSz;
                    std::set<uintptr_t> clearTargets;
                    for (size_t m = 0u; eIns && m < eCnt; ++m) {
                        auto const br = decBBl(eIns[m], execVa + m * 4u);
                        if (!br) continue;
                        uintptr_t const bt = img.resolveVeneer(br->target);
                        if (!img.isText(bt) || img.isPltStub(bt)) continue;
                        size_t const wStart = (m > 8u) ? (m - 8u) : 0u;
                        bool         hasS0  = false;
                        bool         hasW3  = false;
                        bool         hasW2  = false;
                        for (size_t p = m; p-- > wStart;) {
                            if (decBBl(eIns[p], execVa + p * 4u)) break;
                            if (auto const ls = decLdrSUimm(eIns[p]); ls && ls->rt == 0u) hasS0 = true;
                            if (auto const lb = decLdrbUimm(eIns[p]); lb && lb->rt == 3u) hasW3 = true;
                            if (auto const lw = decLdrWUimm(eIns[p]); lw && lw->rt == 2u) hasW2 = true;
                        }
                        if (hasS0 && hasW3 && hasW2) {
                            clearTargets.insert(bt);
                        }
                    }
                    if (clearTargets.size() == 1u) {
                        execAndClear.emplace(execVa, *clearTargets.begin());
                    }
                };
                auto const direct = closureExecutors(out.sceneClearPassCreateVa, 1024u);
                for (auto execVa : direct) findClear(execVa);
                if (execAndClear.empty()) {
                    auto const all = closureExecutors(out.sceneClearPassCreateVa, 1024u, ClosureScan::IncludeStack);
                    for (auto execVa : all) {
                        if (!direct.contains(execVa)) findClear(execVa);
                    }
                    // An inlined clear has no separate target. Only accept an unambiguous slot 6.
                    if (execAndClear.empty() && all.size() == 1u) out.sceneClearPassExecuteVa = *all.begin();
                }
                if (execAndClear.size() == 1u) {
                    out.sceneClearPassExecuteVa = execAndClear.begin()->first;
                    out.bgfxSetViewClearVa      = execAndClear.begin()->second;
                } else if (out.sceneClearPassExecuteVa) {
                    out.notes.push_back("SceneClearPass: no unique standalone bgfx::setViewClear target");
                } else {
                    out.notes.push_back(
                        "SceneClearPass: expected 1 (execute, bgfx::setViewClear) pair, got "
                        + std::to_string(execAndClear.size())
                    );
                }
            }
        }

        auto resolveLrcClosure = [&](auto const& hits, std::string_view label) -> uintptr_t {
            std::set<uintptr_t> candidates;
            auto const          refs = ctx.collectXrefs(hits);
            for (auto pc : refs) {
                auto const [start, end] = img.funcBounds(pc);
                if (end <= pc + 4u) continue;
                // Try inline construction, then the cold initializer's jump back to the pass.
                uintptr_t block = pc + 4u;
                for (unsigned path = 0; path < 2u; ++path) {
                    auto const [ins, count] = img.getInsns(block, std::min<size_t>(64u, (end - block) / 4u));
                    uintptr_t resume        = 0;
                    size_t    len           = 0;
                    for (; len < count; ++len) {
                        auto const at = block + len * 4u;
                        // LDARB starts the next static guard; TBZ alone also occurs in allocation checks.
                        if (ins[len] == kInsnRet || (ins[len] & 0xFFFFFC00u) == 0x08DFFC00u) break;
                        auto const br = decBBl(ins[len], at);
                        if (!br || br->isBl) continue;
                        if (br->target >= start && br->target < end) resume = br->target;
                        break;
                    }
                    auto found = closureExecutors(block, len, ClosureScan::FirstInPass);
                    if (!found.empty()) {
                        candidates.merge(found);
                        break;
                    }
                    if (!resume) break;
                    block = resume;
                }
            }
            if (candidates.size() == 1u) return *candidates.begin();
            out.notes.push_back(
                std::string(label) + ": expected 1 closure executor, got " + std::to_string(candidates.size())
            );
            return 0;
        };

        out.lrcRenderCloudsVa  = resolveLrcClosure(hitsLrcRenderClouds, kStrLrcRenderClouds);
        auto const skyLambdaVa = resolveLrcClosure(hitsLrcRenderSky, kStrLrcRenderSky);
        if (skyLambdaVa != 0) {
            auto const [start, end] = img.funcBounds(skyLambdaVa);
            auto const [ins, count] = img.getInsns(skyLambdaVa, end > skyLambdaVa ? (end - skyLambdaVa) / 4u : 0u);
            std::set<uintptr_t> targets;
            // Only the tail call before the first RET has the four-argument sky ABI.
            for (size_t i = 0; i < count && ins[i] != kInsnRet; ++i) {
                auto const br = decBBl(ins[i], skyLambdaVa + i * 4u);
                if (!br || br->isBl || (br->target >= start && br->target < end)) continue;
                auto const target = img.resolveVeneer(br->target);
                if (!img.isText(target) || img.isPltStub(target) || (target >= start && target < end)) continue;
                for (size_t d = 1; d <= 4u && d <= i; ++d) {
                    auto const w     = ins[i - d];
                    auto const pair  = decLdpXSigned(w);
                    auto const add   = decAddXSpImm(w);
                    auto const op    = w & 0xFFC003E0u;
                    bool const popSp = op == 0xA8C003E0u || op == 0x6CC003E0u; // LDP X/D pair, [SP], #imm
                    if ((pair && pair->rt1 == 29u && pair->rt2 == 30u) || popSp || (add && add->rd == 31u)) {
                        targets.insert(target);
                        break;
                    }
                }
            }
            if (targets.size() == 1u) {
                out.lrcRenderSkyVa = *targets.begin();
            } else {
                out.notes.push_back(
                    "Render sky: expected 1 downstream tail target, got " + std::to_string(targets.size())
                );
            }
        }
    }

    // H) Particle clearing and RenderChunk cleanup/rebuild (optional).
    {
        // H1) Particle clearing: ParticleEngine::clear & ParticleSystemEngine::clear +
        // LevelRenderer member offsets.
        if (out.particleEngineClearVa == 0) {
            out.notes.push_back("ParticleEngine::clear not found");
        } else {
            std::vector<uintptr_t> blCallPcs;
            std::vector<uintptr_t> veneerTargets;
            if (auto it = branchCallerMap.find(out.particleEngineClearVa); it != branchCallerMap.end()) {
                for (BranchCallerHit const& hit : it->second) {
                    if (hit.isBl) {
                        blCallPcs.push_back(hit.pc);
                    } else if (img.resolveVeneer(hit.pc) == out.particleEngineClearVa) {
                        veneerTargets.push_back(hit.pc);
                    }
                }
            }
            if (!veneerTargets.empty()) {
                auto const veneerCallers = img.findBranchCallersBatch(veneerTargets);
                for (auto const& [vPc, vHits] : veneerCallers) {
                    (void)vPc;
                    for (BranchCallerHit const& hit : vHits) {
                        if (hit.isBl) blCallPcs.push_back(hit.pc);
                    }
                }
            }

            std::set<int32_t> peOffs;
            for (uintptr_t callPc : blCallPcs) {
                auto const [fnStart, fnEnd] = img.funcBounds(callPc);
                (void)fnEnd;
                if (!img.isText(fnStart) || callPc < fnStart + 4u) continue;
                auto const [prev, pCnt] = img.getInsns(callPc - 4u, 1u);
                if (pCnt != 1u) continue;
                auto const ld = decLdrXUimm(prev[0]);
                if (!ld || ld->rt != 0u || ld->rn < 19u || ld->rn > 28u || ld->off < 0x10) continue;

                // Verify NonOwnerPointer null/validity guard `[xR, #off - 0x10]` within the
                // preceding 32 instructions (covers release and assert-instrumented builds).
                bool         hasGuard = false;
                size_t const maxBack  = std::min<size_t>(32u, static_cast<size_t>((callPc - fnStart) / 4u));
                for (size_t k = 2u; k <= maxBack; ++k) {
                    auto const [wPtr, wCnt] = img.getInsns(callPc - k * 4u, 1u);
                    if (wCnt != 1u) break;
                    auto const guardLd = decLdrXUimm(wPtr[0]);
                    if (guardLd && guardLd->rn == ld->rn && guardLd->off == ld->off - 0x10) {
                        hasGuard = true;
                        break;
                    }
                }
                if (hasGuard) {
                    peOffs.insert(ld->off);
                }
            }
            if (peOffs.size() == 1u) {
                out.lrParticleEngineOff = *peOffs.begin();
            } else {
                out.notes.push_back(
                    "LevelRenderer->ParticleEngine offset: expected 1 candidate, got " + std::to_string(peOffs.size())
                );
            }
        }

        if (out.particleSystemEngineClearVa == 0) {
            out.notes.push_back("ParticleSystemEngine::clear not found");
        }

        if (out.particleEngineTickVa != 0) {
            auto const             tickCallers = img.findBranchCallersBatch({out.particleEngineTickVa});
            std::vector<uintptr_t> blCallPcs;
            std::vector<uintptr_t> veneerTargets;
            if (auto it = tickCallers.find(out.particleEngineTickVa); it != tickCallers.end()) {
                for (BranchCallerHit const& hit : it->second) {
                    if (hit.isBl) {
                        blCallPcs.push_back(hit.pc);
                    } else if (img.resolveVeneer(hit.pc) == out.particleEngineTickVa) {
                        veneerTargets.push_back(hit.pc);
                    }
                }
            }
            if (!veneerTargets.empty()) {
                auto const veneerCallers = img.findBranchCallersBatch(veneerTargets);
                for (auto const& [vPc, vHits] : veneerCallers) {
                    (void)vPc;
                    for (BranchCallerHit const& hit : vHits) {
                        if (hit.isBl) blCallPcs.push_back(hit.pc);
                    }
                }
            }

            std::set<int32_t> pseOffs;
            for (uintptr_t callPc : blCallPcs) {
                auto const [fnStart, fnEnd] = img.funcBounds(callPc);
                (void)fnEnd;
                if (!img.isText(fnStart) || callPc <= fnStart) continue;
                uint8_t      curReg  = 0u;
                size_t const maxBack = std::min<size_t>(24u, static_cast<size_t>((callPc - fnStart) / 4u));
                for (size_t k = 1u; k <= maxBack; ++k) {
                    uintptr_t const pc      = callPc - k * 4u;
                    auto const [wPtr, wCnt] = img.getInsns(pc, 1u);
                    if (wCnt != 1u) break;
                    uint32_t const w = wPtr[0];
                    if (curReg == 0u) {
                        if (auto const mv = decMovXReg(w); mv && mv->dst == 0u && mv->src >= 19u && mv->src <= 28u) {
                            curReg = mv->src;
                            continue;
                        }
                    }
                    if (auto const ld = decLdrXUimm(w);
                        ld && ld->rt == curReg && ld->rn >= 19u && ld->rn <= 28u && ld->off > 0) {
                        pseOffs.insert(ld->off);
                        break;
                    }
                    if (curReg == 0u && (decBBl(w, pc).has_value() || decBrBlr(w).has_value())) {
                        break;
                    }
                }
            }
            if (pseOffs.size() == 1u) {
                out.lrParticleSystemEngineOff = *pseOffs.begin();
            } else {
                out.notes.push_back(
                    "LevelRenderer->ParticleSystemEngine offset: expected 1 candidate, got "
                    + std::to_string(pseOffs.size())
                );
            }
        }

        // H2) RenderChunk cleanup & rebuild: RenderChunkShared::clearMeshData,
        // RenderChunkGeometry::reset, and RenderChunkShared::endRebuild.
        if (!lrcSlots.empty()) {
            std::set<uintptr_t> depth1;
            for (uintptr_t slotFn : lrcSlots) {
                uintptr_t const fn = img.resolveVeneer(slotFn);
                if (!img.isText(fn) || img.isPltStub(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 4096u);
                (void)sz;
                if (!insns) continue;
                for (size_t i = 0u; i < cnt; ++i) {
                    auto const br = decBBl(insns[i], fn + i * 4u);
                    if (!br || !br->isBl) continue;
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (img.isText(tgt) && !img.isPltStub(tgt)) depth1.insert(tgt);
                }
            }
            std::set<uintptr_t> depth2 = depth1;
            for (uintptr_t fn : depth1) {
                if (img.funcSize(fn) > 0x1000u) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 1024u);
                (void)sz;
                if (!insns) continue;
                for (size_t i = 0u; i < cnt; ++i) {
                    auto const br = decBBl(insns[i], fn + i * 4u);
                    if (!br || !br->isBl) continue;
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (img.isText(tgt) && !img.isPltStub(tgt)) depth2.insert(tgt);
                }
            }

            std::set<std::pair<uintptr_t, uintptr_t>> rcHits;
            for (uintptr_t cand : depth2) {
                auto const [cSz, cIns, cCnt] = img.getFuncInsns(cand, 256u);
                if (!cIns || cSz > 0x400u || cCnt < 8u) continue;
                std::unordered_map<uintptr_t, int> resetCounts;
                for (size_t i = 0u; i + 1u < cCnt; ++i) {
                    // `cbz x0, label` followed immediately by `bl <subtarget>`
                    if ((cIns[i] & 0xFF00001Fu) != 0xB4000000u) continue;
                    auto const br = decBBl(cIns[i + 1u], cand + (i + 1u) * 4u);
                    if (!br || !br->isBl) continue;
                    uintptr_t const sub = img.resolveVeneer(br->target);
                    if (img.isText(sub) && !img.isPltStub(sub)) {
                        ++resetCounts[sub];
                    }
                }
                for (auto const& [sub, count] : resetCounts) {
                    if (count == 4) {
                        rcHits.emplace(cand, sub);
                    }
                }
            }
            if (rcHits.size() == 1u) {
                out.renderChunkClearMeshDataVa = rcHits.begin()->first;
                out.renderChunkGeometryResetVa = rcHits.begin()->second;
            } else {
                out.notes.push_back(
                    "RenderChunkShared::clearMeshData / Geometry::reset: expected 1 candidate, got "
                    + std::to_string(rcHits.size())
                );
            }
        }

        if (out.renderChunkClearMeshDataVa != 0) {
            auto const          rcBuildXrefs = ctx.collectXrefs(hitsRenderChunkBuild);
            std::set<uintptr_t> visitedTables;
            std::set<uintptr_t> endRebuildCands;
            std::set<uintptr_t> builderTargets;
            for (uintptr_t xrefPc : rcBuildXrefs) {
                auto const [insns, cnt] = img.getInsns(xrefPc, 1024u);
                if (!insns || cnt < 2u) continue;
                uintptr_t regVals[32]{};
                bool      regValid[32]{};
                for (size_t i = 0u; i < cnt; ++i) {
                    uintptr_t const pc = xrefPc + i * 4u;
                    if (auto const ad = decAdrp(insns[i], pc)) {
                        if (ad->rd < 31u) {
                            regVals[ad->rd]  = ad->page;
                            regValid[ad->rd] = true;
                        }
                        continue;
                    }
                    if (auto const add = decAddXUimm(insns[i]); add && add->rn < 31u && regValid[add->rn]) {
                        uintptr_t const addr = regVals[add->rn] + static_cast<uintptr_t>(add->imm);
                        if (add->rd < 31u) {
                            regVals[add->rd]  = addr;
                            regValid[add->rd] = true;
                        }
                        if ((addr & 7u) != 0u || addr < img.relroRange.start || addr + 8u > img.relroRange.end) {
                            continue;
                        }
                        if (!visitedTables.insert(addr).second) continue;

                        for (size_t k = 0u; k < 16u; ++k) {
                            uintptr_t const entryVa = addr + k * 8u;
                            if (entryVa + 8u > img.relroRange.end) break;
                            uintptr_t const rawFn  = mc::stripTag(img.readRelroU64(entryVa));
                            uintptr_t const slotFn = img.resolveVeneer(rawFn);
                            if (!img.isText(slotFn) || img.isPltStub(slotFn)) break;

                            auto const [fSz, fIns, fCnt] = img.getFuncInsns(slotFn, 4096u);
                            (void)fSz;
                            if (!fIns) continue;
                            for (size_t m = 0u; m < fCnt; ++m) {
                                auto const br = decBBl(fIns[m], slotFn + m * 4u);
                                if (!br || !br->isBl) continue;
                                uintptr_t const tgt = img.resolveVeneer(br->target);
                                if (!img.isText(tgt) || img.isPltStub(tgt)) continue;
                                builderTargets.insert(tgt);
                                uintptr_t const diff = (tgt >= out.renderChunkClearMeshDataVa)
                                                         ? (tgt - out.renderChunkClearMeshDataVa)
                                                         : (out.renderChunkClearMeshDataVa - tgt);
                                if (diff > 0x10000u) continue;

                                auto const [tSz, tIns, tCnt] = img.getFuncInsns(tgt, 128u);
                                (void)tSz;
                                for (size_t p = 0u; tIns && p < tCnt; ++p) {
                                    // LDAR / LDARB / LDARH: `size 001000 1 1 0 11111 1 11111 Rn Rt`
                                    if ((tIns[p] & 0x3FFFFC00u) == 0x08DFFC00u) {
                                        endRebuildCands.insert(tgt);
                                        break;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (endRebuildCands.size() == 1u) {
                out.renderChunkEndRebuildVa = *endRebuildCands.begin();
            }
            if (out.renderChunkEndRebuildVa == 0) {
                // Include direct calls from the build string owners as well as the table methods above.
                std::set<uintptr_t> builders;
                for (uintptr_t pc : rcBuildXrefs) builders.insert(img.funcBounds(pc).first);
                for (uintptr_t fn : builders) {
                    auto const [start, end] = img.funcBounds(fn);
                    auto const [ins, count] = img.getInsns(start, (end - start) / 4u);
                    for (size_t i = 0; i < count; ++i) {
                        auto const br = decBBl(ins[i], start + i * 4u);
                        if (br && br->isBl) builderTargets.insert(img.resolveVeneer(br->target));
                    }
                }
                std::set<uintptr_t> candidates;
                auto const callers = img.findBranchCallersBatch({out.renderChunkClearMeshDataVa});
                for (auto const& [target, hits] : callers) {
                    for (auto const& hit : hits) {
                        if (!hit.isBl) continue;
                        auto const [fn, end] = img.funcBounds(hit.pc);
                        if (!img.isText(fn) || img.isPltStub(fn) || hit.pc >= end || fn == target) continue;
                        // funcBounds synthesizes a range starting at the call if unwind data is absent.
                        if (!std::binary_search(img.ehStarts.begin(), img.ehStarts.end(), fn)) continue;
                        if (builderTargets.contains(fn) || hasVirtualDispatch(img, fn)) candidates.insert(fn);
                    }
                }
                if (candidates.size() > 1u) {
                    // Exclude cleanup/unregister wrappers that dispatch through a global singleton (adrp).
                    std::set<uintptr_t> filtered;
                    for (uintptr_t fn : candidates) {
                        auto const [fSz, fIns, fCnt] = img.getFuncInsns(fn, 256u);
                        (void)fSz;
                        bool hasAdrp = false;
                        for (size_t i = 0; fIns && i < fCnt; ++i) {
                            if (decAdrp(fIns[i], fn + i * 4u)) {
                                hasAdrp = true;
                                break;
                            }
                        }
                        if (!hasAdrp) filtered.insert(fn);
                    }
                    if (!filtered.empty()) candidates = std::move(filtered);
                }
                if (candidates.size() == 1u) {
                    out.renderChunkEndRebuildVa = *candidates.begin();
                } else {
                    out.notes.push_back(
                        "RenderChunkShared::endRebuild: expected 1 candidate, got " + std::to_string(endRebuildCands.size())
                        + "; clearMeshData callers: " + std::to_string(candidates.size())
                    );
                }
            }
        }
    }
}

void resolveGlExportAnchors(ResolveContext& ctx) {
    resolveGlExport(ctx.img, ctx.out, ctx.getSlots("RendererContextGL"));
}

} // namespace playback::platform::android::anchors_detail
