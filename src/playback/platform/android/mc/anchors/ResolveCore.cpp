#include "playback/platform/android/mc/anchors/ResolveInternal.h"

#include "playback/platform/android/mc/anchors/Arm64Decode.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <optional>

namespace playback::platform::android::anchors_detail {
namespace {

[[nodiscard]] bool isTimerControlFlowInsn(uint32_t w) noexcept {
    if (w == kInsnRet || decBBl(w, 0) || decBrBlr(w)) return true;
    if ((w & 0xFF000010u) == 0x54000000u) return true; // b.cond
    if ((w & 0x7E000000u) == 0x34000000u) return true; // cbz / cbnz
    if ((w & 0x7E000000u) == 0x36000000u) return true; // tbz / tbnz
    return false;
}

[[nodiscard]] bool writesTimerGPReg32(uint32_t w, uint8_t reg) noexcept {
    if (reg >= 31u) return false;
    if (auto const mz = decMovzW(w); mz && mz->rd == reg) return true;
    if (auto const mvW = decMovWReg(w); mvW && mvW->dst == reg) return true;
    if (decMovWWzr(w) == reg) return true;
    if (auto const mvX = decMovXReg(w); mvX && mvX->dst == reg) return true;
    if (auto const ldw = decLdrWUimm(w); ldw && ldw->rt == reg) return true;
    if (auto const ldx = decLdrXUimm(w); ldx && ldx->rt == reg) return true;
    if (auto const ldb = decLdrbUimm(w); ldb && ldb->rt == reg) return true;
    if (auto const add = decAddXUimm(w); add && add->rd == reg) return true;
    if (auto const sub = decSubXUimm(w); sub && sub->rd == reg) return true;
    if (auto const fc = decFcvtzsWS(w); fc && fc->dst == reg) return true;
    if (auto const cs = decCselW(w); cs && cs->rd == reg) return true;
    return false;
}

// Older _clientUpdate bodies materialize 1/60.f before advancing two adjacent timer pointers.
[[nodiscard]] uintptr_t findClientUpdateTimer(ResolveContext const& ctx) {
    auto const&            img = ctx.img;
    std::vector<uintptr_t> tables;
    for (auto const& [va, name] : img.findRodataCstrSubstr("MinecraftGame13_clientUpdate")) {
        RodataExactCache const cache{{name, {va}}};
        for (auto const& vt : img.resolvePrimaryVtable(name, &cache, false)) tables.push_back(vt.vtable);
    }
    if (tables.empty()) return 0;

    std::set<uintptr_t> functions;
    for (auto const& [table, pcs] : img.findAdrpAddXrefsBatch(tables, 32u)) {
        for (auto pc : pcs) functions.insert(img.funcBounds(pc).first);
    }
    std::set<uintptr_t> targets;
    for (auto fn : functions) {
        if (!ctx.concreteEntry(fn)) continue;
        auto const [size, ins, count] = img.getFuncInsns(fn, 8192u);
        if (!ins) continue;
        auto timerArg = [&](size_t call) -> std::optional<MemOp> {
            size_t const start   = call > 12u ? call - 12u : 0u;
            uint8_t      wantReg = 0;
            for (size_t k = call; k-- > start;) {
                if (auto const mv = decMovXReg(ins[k]); mv && mv->dst == wantReg && mv->src < 31u) {
                    wantReg = mv->src;
                    continue;
                }
                auto const ld = decLdrXUimm(ins[k]);
                if (ld && ld->rt == wantReg && ld->rn >= 19 && ld->rn <= 29 && ld->off >= 0x100) return ld;
                if (writesTimerGPReg32(ins[k], wantReg) || isTimerControlFlowInsn(ins[k])) break;
            }
            return std::nullopt;
        };
        for (size_t i = 0; i < count; ++i) {
            auto const lo = decMovzW(ins[i]);
            if (!lo || lo->imm16 != 0x8889u || lo->rd == 31) continue;
            // MOVK Wn, #0x3c88, LSL #16. FMOV Sd, Wn transfers these bits unchanged.
            uint32_t const hi = 0x72A00000u | (0x3C88u << 5) | lo->rd;
            size_t         j  = i + 1u;
            for (; j < count && ins[j] != hi; ++j) {
                if (writesTimerGPReg32(ins[j], lo->rd) || isTimerControlFlowInsn(ins[j])) break;
            }
            if (j == count || ins[j] != hi) continue;

            uintptr_t            firstTarget = 0;
            std::optional<MemOp> firstArg;
            size_t const         end = std::min(count, j + 48u);
            for (++j; j < end; ++j) {
                auto const br = decBBl(ins[j], fn + j * 4u);
                if (!br) {
                    if (decBrBlr(ins[j]) || ins[j] == kInsnRet) break;
                    continue;
                }
                if (!br->isBl) break;
                auto const arg = timerArg(j);
                if (!arg) break;
                auto const target = img.resolveVeneer(br->target);
                if (!img.isText(target) || img.isPltStub(target)) break;
                if (firstArg) {
                    if (target == firstTarget && arg->rn == firstArg->rn && arg->off == firstArg->off + 8) {
                        targets.insert(target);
                    }
                    break;
                }
                firstTarget = target;
                firstArg    = arg;
            }
        }
    }
    return targets.size() == 1u ? *targets.begin() : 0;
}

void extractTimerAdvanceTimeOffsets(RuntimeImage const& img, AndroidGameAnchors& out) {
    if (out.timerAdvanceTimeVa == 0) return;
    // funcBounds can close early on an inner ret, so scan a fixed window and stop at a new prologue.
    auto const [ins, cnt] = img.getInsns(out.timerAdvanceTimeVa, 256u);
    if (!ins || cnt == 0u) return;

    size_t scanCnt = cnt;
    for (size_t i = 8u; i < cnt; ++i) {
        uint32_t const prev      = ins[i - 1u];
        bool const     prevEnded = prev == kInsnRet || (decBBl(prev, 0) && !decBBl(prev, 0)->isBl);
        if (!prevEnded) continue;
        auto const stpPre = decStpXPreIndex(ins[i]);
        auto const subSp  = decSubXUimm(ins[i]);
        if ((stpPre && stpPre->rn == 31u) || (subSp && subSp->rd == 31u && subSp->rn == 31u) || ins[i] == 0xD503237Fu) {
            scanCnt = i;
            break;
        }
    }

    // Track registers holding Timer* `this` (starts in x0, typically copied to callee-saved x19/x20).
    std::vector<uint32_t> baseMaskAt(scanCnt, 0u);
    uint32_t              timerRegs = 1u << 0;
    for (size_t i = 0; i < scanCnt; ++i) {
        baseMaskAt[i]    = timerRegs;
        uint32_t const w = ins[i];
        if (auto const mv = decMovXReg(w); mv && mv->dst < 31u) {
            if (mv->src < 31u && (timerRegs & (1u << mv->src)) != 0u) {
                timerRegs |= (1u << mv->dst);
            } else {
                timerRegs &= ~(1u << mv->dst);
            }
        } else if (auto const add = decAddXUimm(w); add && add->rd < 31u) {
            if (add->imm == 0 && add->rn < 31u && (timerRegs & (1u << add->rn)) != 0u) {
                timerRegs |= (1u << add->rd);
            } else {
                timerRegs &= ~(1u << add->rd);
            }
        } else if (auto const br = decBBl(w, 0); br && br->isBl) {
            timerRegs &= ~0x7FFFFu; // caller-saved x0..x18 clobbered
        } else if (auto const rbr = decBrBlr(w); rbr && rbr->isBlr) {
            timerRegs &= ~0x7FFFFu; // caller-saved x0..x18 clobbered
        } else {
            auto clearReg = [&](uint8_t reg) {
                if (reg < 31u) timerRegs &= ~(1u << reg);
            };
            if (auto const sub = decSubXUimm(w)) clearReg(sub->rd);
            else if (auto const addHi = decAddXUimmLsl12(w)) clearReg(addHi->rd);
            else if (auto const adrp = decAdrp(w, 0)) clearReg(adrp->rd);
            else if (auto const mz = decMovzW(w)) clearReg(mz->rd);
            else if (auto const ld = decLdrXUimm(w); ld && ld->rn != 31u) clearReg(ld->rt);
            else if (auto const ldw = decLdrWUimm(w); ldw && ldw->rn != 31u) clearReg(ldw->rt);
            else if (auto const ldb = decLdrbUimm(w); ldb && ldb->rn != 31u) clearReg(ldb->rt);
            else if (auto const mvW = decMovWReg(w)) clearReg(mvW->dst);
        }
    }

    constexpr int32_t kMaxTimerFieldOff = 0x60;
    auto const isValidOff = [](int32_t off) noexcept { return off >= 0 && off <= kMaxTimerFieldOff && (off % 4) == 0; };
    auto const isBaseAt   = [&](size_t idx, uint8_t reg) noexcept {
        return reg < 31u && (baseMaskAt[idx] & (1u << reg)) != 0u;
    };

    std::set<int32_t> earlyTicksCands;
    std::set<int32_t> fcvtTicksCands;
    for (size_t i = 0; i < scanCnt; ++i) {
        if (auto const reg1 = decMovWImm1(ins[i])) {
            uint8_t const wN  = *reg1;
            size_t const  end = std::min(scanCnt, i + 6u);
            for (size_t j = i + 1u; j < end; ++j) {
                uint32_t const wj = ins[j];
                if (isTimerControlFlowInsn(wj)) break;
                if (auto const st = decStrWUimm(wj); st && st->rt == wN && isBaseAt(j, st->rn) && isValidOff(st->off)) {
                    earlyTicksCands.insert(st->off);
                    break;
                }
                if (writesTimerGPReg32(wj, wN)) break;
            }
        }

        if (auto const fcvt = decFcvtzsWS(ins[i]); fcvt && fcvt->dst < 31u) {
            uint8_t const wN     = fcvt->dst;
            size_t const  cmpEnd = std::min(scanCnt, i + 8u);
            size_t        cmpIdx = scanCnt;
            for (size_t j = i + 1u; j < cmpEnd; ++j) {
                auto cmpRn = decCmpWImm(ins[j], 0xAu);
                if (!cmpRn) cmpRn = decCmpWImm(ins[j], 0xBu);
                if (cmpRn && *cmpRn == wN) {
                    cmpIdx = j;
                    break;
                }
                if (writesTimerGPReg32(ins[j], wN)) break;
            }
            if (cmpIdx < scanCnt) {
                uint32_t     tickRegs = 1u << wN;
                size_t const strEnd   = std::min(scanCnt, cmpIdx + 12u);
                for (size_t k = i + 1u; k < strEnd; ++k) {
                    uint32_t const wk = ins[k];
                    if (wk == kInsnRet) break;
                    if (auto const br = decBBl(wk, 0); br && br->isBl) break;
                    if (auto const rbr = decBrBlr(wk); rbr && rbr->isBlr) break;
                    if (auto const st = decStrWUimm(wk); st && st->rt < 31u && (tickRegs & (1u << st->rt)) != 0u
                                                         && isBaseAt(k, st->rn) && isValidOff(st->off)) {
                        fcvtTicksCands.insert(st->off);
                        break;
                    }
                    if (auto const cs = decCselW(wk); cs && cs->rd < 31u) {
                        if ((cs->rn < 31u && (tickRegs & (1u << cs->rn)) != 0u)
                            || (cs->rm < 31u && (tickRegs & (1u << cs->rm)) != 0u)) {
                            tickRegs |= (1u << cs->rd);
                        } else {
                            tickRegs &= ~(1u << cs->rd);
                        }
                    } else if (auto const mv = decMovWReg(wk); mv && mv->dst < 31u) {
                        if (mv->src < 31u && (tickRegs & (1u << mv->src)) != 0u) {
                            tickRegs |= (1u << mv->dst);
                        } else {
                            tickRegs &= ~(1u << mv->dst);
                        }
                    }
                }
            }
        }
    }

    int32_t ticksOff = -1;
    if (fcvtTicksCands.size() == 1u) {
        int32_t const cand = *fcvtTicksCands.begin();
        if (earlyTicksCands.empty() || earlyTicksCands.count(cand) != 0u) {
            ticksOff = cand;
        }
    } else if (fcvtTicksCands.empty() && earlyTicksCands.size() == 1u) {
        ticksOff = *earlyTicksCands.begin();
    } else if (!fcvtTicksCands.empty() && !earlyTicksCands.empty()) {
        std::vector<int32_t> common;
        for (int32_t off : fcvtTicksCands) {
            if (earlyTicksCands.count(off) != 0u) common.push_back(off);
        }
        if (common.size() == 1u) ticksOff = common[0];
    }

    if (ticksOff < 0) {
        out.notes.push_back(
            "Timer::advanceTime: mTicks offset unresolved (early=" + std::to_string(earlyTicksCands.size())
            + ", fcvtzs=" + std::to_string(fcvtTicksCands.size()) + ")"
        );
        return;
    }
    out.timerTicksOff = ticksOff;

    std::set<std::pair<int32_t, int32_t>> alphaPassedCands;
    for (size_t i = 0; i < scanCnt; ++i) {
        auto const stZ = decStrWUimm(ins[i]);
        if (!stZ || stZ->rt != 31u || !isBaseAt(i, stZ->rn) || stZ->off != ticksOff) continue;

        std::vector<int32_t> floatOffs;
        size_t const         end = std::min(scanCnt, i + 10u);
        for (size_t j = i + 1u; j < end; ++j) {
            uint32_t const wj = ins[j];
            if (isTimerControlFlowInsn(wj)) break;
            if (auto const stW = decStrWUimm(wj); stW && isBaseAt(j, stW->rn) && stW->off == ticksOff) break;
            if (auto const stS = decStrSUimm(wj); stS && isBaseAt(j, stS->rn) && isValidOff(stS->off)
                                                  && stS->off != ticksOff && stS->off != out.timerTimeScaleOff
                                                  && stS->off != out.timerTicksPerSecondOff) {
                if (std::find(floatOffs.begin(), floatOffs.end(), stS->off) == floatOffs.end()) {
                    floatOffs.push_back(stS->off);
                    if (floatOffs.size() == 2u) break;
                }
            }
        }
        if (floatOffs.size() == 2u && floatOffs[0] < floatOffs[1]) {
            alphaPassedCands.emplace(floatOffs[0], floatOffs[1]);
        }
    }

    if (alphaPassedCands.size() == 1u) {
        out.timerAlphaOff      = alphaPassedCands.begin()->first;
        out.timerPassedTimeOff = alphaPassedCands.begin()->second;
    } else {
        out.notes.push_back(
            "Timer::advanceTime: mAlpha/mPassedTime offsets expected 1 candidate pair, got "
            + std::to_string(alphaPassedCands.size())
        );
    }
}

// The constructor clears the active flag and previous weak pointer, then passes
// a temporary weak pointer on the stack to set(this, temporary).
[[nodiscard]] bool isScopedItemRegistryCtor(RuntimeImage const& img, uintptr_t fn, uintptr_t set = 0) {
    auto const [size, ins, count] = img.getFuncInsns(fn, 128);
    bool activeZero = false, weakZero = false;
    int  temporary = -1;
    for (size_t i = 0; i < count; ++i) {
        // STRB WZR, [X0], #8 followed by an outlined weak pointer initializer.
        if (ins[i] == 0x3800841fu && i + 1 < count) {
            auto b = decBBl(ins[i + 1], fn + (i + 1) * 4);
            if (!b || !b->isBl) return false;
            auto [body, n] = img.getInsns(b->target, 1);
            if (!n) return false;
            auto s     = decStpXSigned(body[0]);
            activeZero = weakZero = s && !s->rn && !s->off && s->rt1 == 31 && s->rt2 == 31;
        }
        if (auto s = decStrbUimm(ins[i]); s && s->rn == 0 && s->off == 0 && s->rt == 31) activeZero = true;
        if (auto s = decStpXSigned(ins[i]); s && s->rn == 0 && s->off == 8 && s->rt1 == 31 && s->rt2 == 31)
            weakZero = true;
        if (auto a = decAddXUimm(ins[i]); a && a->rd == 1 && a->rn == 31) temporary = a->imm;
        if (auto b = decBBl(ins[i], fn + i * 4); b && b->isBl) {
            if (!activeZero || !weakZero) return false;
            if (temporary >= 0 && img.isText(b->target) && (!set || set == b->target)) {
                for (size_t j = i; j && i - j < 8; --j) {
                    auto s = decStpXSigned(ins[j - 1]);
                    if (s && s->rn == 31 && s->off == temporary) return true;
                }
            }
            temporary = -1;
        }
    }
    return false;
}

struct RegistryCleanup {
    uintptr_t reset   = 0;
    uintptr_t release = 0;
};

[[nodiscard]] RegistryCleanup registryCleanup(RuntimeImage const& img, uintptr_t fn) {
    auto const [size, ins, count] = img.getFuncInsns(fn, 32);
    if (size > 32 * sizeof(uint32_t)) return {};
    int       saved    = -1;
    uintptr_t reset    = 0;
    uintptr_t skip     = 0;
    bool      outlined = false;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t const pc = fn + i * 4;
        if (skip && pc >= skip) break;
        if (!reset) {
            if (auto m = decMovXReg(ins[i]); m && m->src == 0 && m->dst >= 19 && m->dst <= 28) saved = m->dst;
        } else if (i + 1 < count) {
            if (auto a = decAddXUimm(ins[i]); a && !a->rd && a->rn == saved && a->imm == 8) outlined = true;
            auto l = decLdrXUimm(ins[i]);
            auto z = decCbzX(ins[i + 1], pc + 4);
            if (l && l->rt == 0 && l->rn == saved && l->off == 16 && z && z->reg == 0) skip = z->target;
        }
        if (auto b = decBBl(ins[i], pc)) {
            if (!img.isText(b->target)) return {};
            if (skip) return {reset, b->target};
            if (outlined) {
                auto [body, n] = img.getInsns(b->target, 3);
                if (n < 3) return {};
                auto l    = decLdrXUimm(body[0]);
                auto z    = decCbzX(body[1], b->target + 4);
                auto tail = decBBl(body[2], b->target + 8);
                if (l && !l->rt && !l->rn && l->off == 8 && z && !z->reg && tail && img.isText(tail->target))
                    return {reset, tail->target};
                return {};
            }
            if (reset || saved < 0 || !b->isBl) return {};
            reset = b->target;
        }
    }
    return {};
}

struct RegistryTls {
    uintptr_t           helper = 0;
    std::set<uintptr_t> descriptors;
    bool                returnsPair = false;
};

[[nodiscard]] RegistryTls registryTls(RuntimeImage const& img, uintptr_t fn, uintptr_t helper = 0) {
    auto const [size, ins, count] = img.getFuncInsns(fn, 128);
    RegistryTls tls;
    tls.helper = helper;
    int result = -1;
    for (size_t i = 0; i < count; ++i) {
        if (auto m = decMovXReg(ins[i]); m && m->src == 8 && m->dst >= 19 && m->dst <= 28) result = m->dst;
        if (auto s = decStpXSigned(ins[i]); s && s->rn == result && s->off == 0) tls.returnsPair = true;
        // The pair copy can also be outlined as copy(savedResult, &temporary).
        if (auto m = decMovXReg(ins[i]); m && !m->dst && m->src == result && i + 1 < count) {
            auto b = decBBl(ins[i + 1], fn + (i + 1) * 4);
            if (!b || !b->isBl) continue;
            auto [body, n] = img.getInsns(b->target, 2);
            if (n < 2) continue;
            auto l = decLdpXSigned(body[0]);
            auto s = decStpXSigned(body[1]);
            if (l && s && l->rn == 1 && !l->off && !s->rn && !s->off && l->rt1 == s->rt1 && l->rt2 == s->rt2)
                tls.returnsPair = true;
        }
        auto page = decAdrp(ins[i], fn + i * 4);
        if (!page || i + 2 >= count) continue;
        auto add = decAddXUimm(ins[i + 1]);
        if (!add || add->rn != page->rd || add->rd != 0) continue;
        // A save of the indirect result register can be scheduled before BL.
        for (size_t j = i + 2; j < count && j <= i + 4; ++j) {
            auto b = decBBl(ins[j], fn + j * 4);
            if (!b) continue;
            if (b->isBl && img.isText(b->target)) {
                if (!tls.helper) tls.helper = b->target;
                if (b->target == tls.helper) tls.descriptors.insert(page->page + add->imm);
            }
            break;
        }
    }
    return tls;
}

[[nodiscard]] uintptr_t findItemRegistryGet(RuntimeImage const& img, uintptr_t reset) {
    auto const tls = registryTls(img, reset);
    if (tls.descriptors.size() != 2) return 0;
    constexpr uintptr_t radius = 0x4000;
    auto      it    = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), reset - std::min(reset, radius));
    uintptr_t match = 0;
    for (; it != img.ehStarts.end() && *it <= reset + radius; ++it) {
        if (*it == reset) continue;
        auto const candidate = registryTls(img, *it, tls.helper);
        if (!candidate.returnsPair || candidate.descriptors != tls.descriptors) continue;
        if (match && match != *it) return 0;
        match = *it;
    }
    return match;
}

void resolveScopedItemRegistryAnchors(RuntimeImage const& img, AndroidGameAnchors& out, uintptr_t frame) {
    auto const [size, ins, count] = img.getFuncInsns(frame, 8192);
    struct StackCall {
        uintptr_t fn;
        int       slot;
        int       source;
    };
    std::vector<StackCall> calls;
    for (size_t i = 0; i < count; ++i) {
        auto b = decBBl(ins[i], frame + i * 4);
        if (!b || !b->isBl || !img.isText(b->target)) continue;
        int args[] = {-1, -1};
        for (size_t j = i; j && i - j < 8; --j) {
            auto w = ins[j - 1];
            if (decBBl(w, frame + (j - 1) * 4) || decBrBlr(w)) break;
            if (auto a = decAddXUimm(w); a && a->rn == 31 && a->rd < 2 && args[a->rd] < 0) args[a->rd] = a->imm;
        }
        if (args[0] >= 0) calls.push_back({b->target, args[0], args[1]});
    }
    for (auto ctor = calls.begin(); ctor != calls.end(); ++ctor) {
        if (ctor->source < 0 || ctor->slot - ctor->source != 16 || !isScopedItemRegistryCtor(img, ctor->fn)) continue;
        for (auto dtor = std::next(ctor); dtor != calls.end(); ++dtor) {
            if (dtor->slot != ctor->slot || dtor->fn == ctor->fn) continue;
            auto const cleanup = registryCleanup(img, dtor->fn);
            if (!cleanup.reset) continue;
            out.scopedItemRegistryCtorVa = ctor->fn;
            out.scopedItemRegistryDtorVa = dtor->fn;
            out.weakPtrReleaseWeakVa     = cleanup.release;
            out.itemRegistryGetVa        = findItemRegistryGet(img, cleanup.reset);
            return;
        }
    }
    // Inlined scope management calls set and reset directly on the same stack
    // slot. Recover the out-of-line wrappers by matching their callees.
    for (auto set = calls.begin(); set != calls.end(); ++set) {
        for (auto reset = std::next(set); reset != calls.end(); ++reset) {
            if (reset->slot != set->slot || reset->fn == set->fn) continue;
            auto get = findItemRegistryGet(img, reset->fn);
            if (!get) continue;
            uintptr_t ctor = 0, dtor = 0, release = 0;
            auto      it = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), reset->fn - 0x4000u);
            for (; it != img.ehStarts.end() && *it <= reset->fn + 0x4000u; ++it) {
                if (isScopedItemRegistryCtor(img, *it, set->fn)) ctor = *it;
                if (auto c = registryCleanup(img, *it); c.reset == reset->fn) {
                    dtor    = *it;
                    release = c.release;
                }
            }
            if (!ctor || !dtor) continue;
            out.scopedItemRegistryCtorVa = ctor;
            out.scopedItemRegistryDtorVa = dtor;
            out.weakPtrReleaseWeakVa     = release;
            out.itemRegistryGetVa        = get;
            return;
        }
    }
}

} // namespace

void resolveCoreAnchors(ResolveContext& ctx) {
    auto& img = ctx.img;
    auto& out = ctx.out;

    auto const& ciSlots  = ctx.getSlots("ClientInstance");
    auto const& mgSlots  = ctx.getSlots("MinecraftGame");
    auto const& mcSlots  = ctx.getSlots("Minecraft");
    auto const& lvSlots  = ctx.getSlots("Level");
    auto const& slvSlots = ctx.getSlots("ServerLevel");
    auto const& clvSlots = ctx.getSlots("ClientLevel");

    auto const& exactCache                     = ctx.exactCache;
    auto const& ciMap                          = ctx.ciMap;
    auto const& lvMap                          = ctx.lvMap;
    auto const& pickHits                       = ctx.pickHits;
    auto const& blockHits                      = ctx.blockHits;
    auto const& updateHits                     = ctx.updateHits;
    auto const& lvIlgdLamVts                   = ctx.lvIlgdLamVts;
    auto const& lpLamSlot6Fns                  = ctx.lpLamSlot6Fns;
    auto const& gevLamSlot6Fns                 = ctx.gevLamSlot6Fns;
    auto const& hitsIgpsRender                 = ctx.hitsIgpsRender;
    auto const& hitsPtr                        = ctx.hitsPtr;
    auto const& hitsReqLeave                   = ctx.hitsReqLeave;
    auto const& hitsReqLeaveAsy                = ctx.hitsReqLeaveAsy;
    auto const& hitsPauseScreen                = ctx.hitsPauseScreen;
    auto const& hitsNoBlockSource              = ctx.hitsNoBlockSource;
    auto const& hitsProgressScreen             = ctx.hitsProgressScreen;
    auto const& hitsWorldLoadingProgressScreen = ctx.hitsWorldLoadingProgressScreen;
    auto const& hitsLvTick                     = ctx.hitsLvTick;
    auto const& hitsMcFrameUpdate              = ctx.hitsMcFrameUpdate;
    auto const& hitsMcOuterUpdate              = ctx.hitsMcOuterUpdate;
    auto const& hitsUpdateGraphics             = ctx.hitsUpdateGraphics;
    auto const& extraLvTickScope               = ctx.extraLvTickScope;
    auto const& extraIgpsScope                 = ctx.extraIgpsScope;
    auto const& pickVts                        = ctx.pickVts;
    auto const& popEventVts                    = ctx.popEventVts;
    auto const& guiDataCtorFns                 = ctx.guiDataCtorFns;
    auto const& lvTickStructCands              = ctx.lvTickStructCands;
    auto const& branchCallerMap                = ctx.branchCallerMap;
    auto const& lrLo                           = ctx.lrLo;
    auto const& lrHi                           = ctx.lrHi;
    auto const& mgUpdateGraphicsBodyVa         = ctx.mgUpdateGraphicsBodyVa;

    // -------------------------------------------------------------------------
    // 4. Core Engine & Lifecycle Anchors
    // -------------------------------------------------------------------------

    // A1) Minecraft::setSimTimeScale / setSimTimePause / getSimPaused / Timer
    {
        std::vector<std::pair<int, uintptr_t>> scaleCands;
        for (size_t idx = 0; idx < mcSlots.size(); ++idx) {
            uintptr_t const fn = mcSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 40u);
            (void)sz;
            for (size_t j = 0; j < cnt; ++j) {
                auto const rd = isFmovS1_0(insns[j]);
                if (rd && *rd == 1) {
                    scaleCands.emplace_back(static_cast<int>(idx), fn);
                    break;
                }
            }
        }
        if (scaleCands.size() != 1u || scaleCands[0].first <= 0
            || static_cast<size_t>(scaleCands[0].first + 1) >= mcSlots.size()) {
            ctx.addErr(
                "Minecraft::setSimTimeScale: expected 1 valid candidate, got " + std::to_string(scaleCands.size())
            );
        } else {
            int const       sScale    = scaleCands[0].first;
            uintptr_t const fnScale   = scaleCands[0].second;
            out.mcSetSimTimeScaleSlot = sScale;
            out.mcSetSimTimeScaleVa   = fnScale;
            out.mcSetSimTimePauseSlot = sScale - 1;
            out.mcSetSimTimePauseVa   = mcSlots[static_cast<size_t>(sScale - 1)];
            out.mcGetSimPausedSlot    = sScale + 1;
            out.mcGetSimPausedVa      = mcSlots[static_cast<size_t>(sScale + 1)];

            auto const [szScale, insnsScale, cntScale] = img.getFuncInsns(fnScale, 40u);
            int     simTimerReg                        = -1;
            int32_t simTimerOff                        = -1;
            for (size_t j = 0; j < cntScale; ++j) {
                auto const dl = decLdrXUimm(insnsScale[j]);
                if (dl && dl->rn == 0) {
                    simTimerReg = dl->rt;
                    simTimerOff = dl->off;
                    break;
                }
            }
            if (simTimerOff >= 0) {
                out.mcSimTimerOff = simTimerOff;
            } else {
                ctx.addErr("Minecraft::mSimTimer: not found in setSimTimeScale");
            }

            std::vector<uintptr_t> blTargets;
            std::vector<uintptr_t> bExtTargets;
            for (size_t j = 0; j < cntScale; ++j) {
                auto const br = decBBl(insnsScale[j], fnScale + j * 4u);
                if (!br) continue;
                if (br->isBl) {
                    blTargets.push_back(br->target);
                } else if (!(br->target >= fnScale && br->target < fnScale + szScale)) {
                    bExtTargets.push_back(br->target);
                }
            }

            if (blTargets.size() == 1u && bExtTargets.size() == 1u) {
                out.timerInlined        = false;
                out.timerGetTimeScaleVa = blTargets[0];
                out.timerSetTimeScaleVa = bExtTargets[0];

                int32_t getOff          = -1;
                auto const [gIns, gCnt] = img.getInsns(out.timerGetTimeScaleVa, 4u);
                if (gCnt >= 2u && gIns[1] == kInsnRet) {
                    if (auto const dl = decLdrSUimm(gIns[0]); dl && dl->rt == 0 && dl->rn == 0) {
                        getOff = dl->off;
                    }
                }
                int32_t setOff               = -1;
                auto const [sSz, sIns, sCnt] = img.getFuncInsns(out.timerSetTimeScaleVa, 20u);
                (void)sSz;
                for (size_t j = 0; j < sCnt; ++j) {
                    if (auto const ds = decStrSUimm(sIns[j]); ds && ds->rn == 0) {
                        setOff = ds->off;
                    }
                }
                if (getOff >= 0 && getOff == setOff) {
                    out.timerTimeScaleOff = getOff;
                } else {
                    ctx.addErr("Timer::mTimeScale mismatch between getTimeScale and setTimeScale");
                }
            } else if (blTargets.empty() && bExtTargets.empty() && simTimerReg >= 0) {
                out.timerInlined = true;
                std::set<int32_t> ldrOffs;
                std::set<int32_t> strOffs;
                for (size_t j = 0; j < cntScale; ++j) {
                    if (auto const dl = decLdrSUimm(insnsScale[j]); dl && dl->rn == simTimerReg) {
                        ldrOffs.insert(dl->off);
                    }
                    if (auto const ds = decStrSUimm(insnsScale[j]); ds && ds->rn == simTimerReg) {
                        strOffs.insert(ds->off);
                    }
                }
                std::vector<int32_t> both;
                for (int32_t off : ldrOffs) {
                    if (strOffs.count(off) != 0) both.push_back(off);
                }
                if (both.size() == 1u) {
                    out.timerTimeScaleOff = both[0];
                } else {
                    ctx.addErr("Timer::mTimeScale (inlined): expected 1 shared offset");
                }
            } else {
                ctx.addErr("Timer::getTimeScale: unexpected branch layout in setSimTimeScale");
            }

            // Timer::mTicksPerSecond via setSimTimePause
            auto const [pSz, pIns, pCnt] = img.getFuncInsns(out.mcSetSimTimePauseVa, 80u);
            (void)pSz;
            std::vector<uintptr_t> pauseBls;
            for (size_t j = 0; j < pCnt; ++j) {
                auto const br = decBBl(pIns[j], out.mcSetSimTimePauseVa + j * 4u);
                if (br && br->isBl) pauseBls.push_back(br->target);
            }
            uint32_t const* scanPtr = pIns;
            size_t          scanCnt = pCnt;
            if (!out.timerInlined && pauseBls.size() >= 2u) {
                auto const [tSz, tIns, tCnt] = img.getFuncInsns(pauseBls[1], 40u);
                (void)tSz;
                if (tIns && tCnt > 0) {
                    scanPtr = tIns;
                    scanCnt = tCnt;
                }
            }
            for (size_t j = 0; j < scanCnt; ++j) {
                auto const dl = decLdrSUimm(scanPtr[j]);
                if (!dl) continue;
                size_t const kEnd    = std::min(scanCnt, j + 6u);
                bool         hasFdiv = false;
                for (size_t k = j + 1u; k < kEnd; ++k) {
                    if (isFdivS(scanPtr[k])) {
                        hasFdiv = true;
                        break;
                    }
                }
                if (hasFdiv) {
                    out.timerTicksPerSecondOff = dl->off;
                    break;
                }
            }
        }
    }

    // Level::setSimPaused and its adjacent getter access the same byte on this.
    {
        int tailSlot = -1;
        if (out.mcSetSimTimePauseVa != 0) {
            auto const [size, ins, count] = img.getFuncInsns(out.mcSetSimTimePauseVa, 80u);
            for (size_t end = count; end >= 2u; --end) {
                auto const br = decBrBlr(ins[end - 1u]);
                if (!br || br->isBlr) continue;
                auto const ld = decLdrXUimm(ins[end - 2u]);
                if (ld && ld->rt == br->rn && ld->off % 8 == 0) {
                    tailSlot = static_cast<int>(ld->off / 8);
                    break;
                }
            }
        }

        int  slot        = -1;
        int  matches     = 0;
        bool tailMatched = false;
        for (size_t i = 0; i + 1u < lvSlots.size(); ++i) {
            auto const [setter, ns] = img.getInsns(lvSlots[i], 2u);
            if (ns != 2u || setter[1] != kInsnRet) continue;
            auto const st = decStrbUimm(setter[0]);
            if (!st || st->rt != 1 || st->rn != 0) continue;
            auto const [getter, ng] = img.getInsns(lvSlots[i + 1u], 2u);
            if (ng != 2u || getter[1] != kInsnRet) continue;
            auto const ld = decLdrbUimm(getter[0]);
            if (!ld || ld->rt != 0 || ld->rn != 0 || ld->off != st->off) continue;
            ++matches;
            slot = static_cast<int>(i);
            if (slot == tailSlot) tailMatched = true;
        }
        if (matches == 1) {
            if (tailSlot >= 0 && !tailMatched) {
                out.notes.push_back(
                    "Level::setSimPaused: pair slot " + std::to_string(slot) + " differs from Minecraft tail slot "
                    + std::to_string(tailSlot)
                );
            }
        } else if (matches > 1) {
            slot = tailMatched ? tailSlot : -1;
        } else if (tailSlot >= 0 && static_cast<size_t>(tailSlot) < lvSlots.size()) {
            auto const target = lvSlots[static_cast<size_t>(tailSlot)];
            if (img.isText(target) && (target & 3u) == 0 && !img.isPltStub(target)) slot = tailSlot;
        }
        if (slot >= 0) {
            out.levelSetSimPausedSlot = slot;
            out.levelSetSimPausedVa   = lvSlots[static_cast<size_t>(slot)];
            if (matches > 0) {
                auto const st = decStrbUimm(*img.getInsns(out.levelSetSimPausedVa, 1u).first);
                out.notes.push_back("Level::mSimPaused offset=" + std::to_string(st->off));
            }
        }
    }

    // A2) ClientInstance::requestLeaveGame & requestLeaveGameAsync
    {
        auto const rlSlots = ctx.slotsFromXrefs(ctx.collectXrefs(hitsReqLeave), ciMap);
        if (rlSlots.size() == 1u) {
            out.ciRequestLeaveGameSlot = rlSlots[0];
            out.ciRequestLeaveGameVa   = ciSlots[static_cast<size_t>(rlSlots[0])];
        } else {
            ctx.addErr("CI::requestLeaveGame: expected 1 slot, got " + std::to_string(rlSlots.size()));
        }

        auto const rlaSlots = ctx.slotsFromXrefs(ctx.collectXrefs(hitsReqLeaveAsy), ciMap);
        if (rlaSlots.size() == 1u) {
            out.ciRequestLeaveGameAsyncSlot = rlaSlots[0];
            out.ciRequestLeaveGameAsyncVa   = ciSlots[static_cast<size_t>(rlaSlots[0])];
        } else {
            ctx.addErr("CI::requestLeaveGameAsync: expected 1 slot, got " + std::to_string(rlaSlots.size()));
        }
    }

    // A3) Level::isLeaveGameDone -> CI::isLeaveGameDone + CI::mMinecraft_off
    {
        auto const lvIlgdSlots = ctx.slotsFromXrefs(ctx.collectXrefs(lvIlgdLamVts), lvMap);
        if (lvIlgdSlots.size() == 1u) {
            out.levelIsLeaveGameDoneSlot = lvIlgdSlots[0];
            int32_t const lvIlgdVoff     = lvIlgdSlots[0] * 8;

            auto dispatchesLevelIlgd = [&](auto& self, uintptr_t fnVa, int depth) -> bool {
                auto const [sz, insns, cnt] = img.getFuncInsns(fnVa, 24u);
                if (!insns || sz > 0x50u) return false;
                bool                   hasVcall = false;
                bool                   hasRet1  = false;
                std::vector<uintptr_t> tailB;
                for (size_t j = 0; j < cnt; ++j) {
                    uint32_t const w = insns[j];
                    if (auto const dl = decLdrXUimm(w); dl && dl->off == lvIlgdVoff && j + 1u < cnt) {
                        auto const br = decBrBlr(insns[j + 1u]);
                        if (br && !br->isBlr && br->rn == dl->rt) hasVcall = true;
                    }
                    if (w == kInsnMovW0_1 && j + 1u < cnt && insns[j + 1u] == kInsnRet) {
                        hasRet1 = true;
                    }
                    if (auto const brDir = decBBl(w, fnVa + j * 4u);
                        brDir && !brDir->isBl && !(brDir->target >= fnVa && brDir->target < fnVa + sz)) {
                        tailB.push_back(brDir->target);
                    }
                }
                if (hasVcall && hasRet1) return true;
                if (depth > 0 && hasRet1) {
                    for (uintptr_t t : tailB) {
                        if (img.isText(t) && self(self, t, depth - 1)) return true;
                    }
                }
                return false;
            };

            struct IlgdCand {
                int       slot  = -1;
                uintptr_t fn    = 0;
                int32_t   mcOff = -1;
            };
            std::vector<IlgdCand> cands;
            for (size_t idx = 0; idx < ciSlots.size(); ++idx) {
                uintptr_t const fn = ciSlots[idx];
                if (!img.isText(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 24u);
                if (!insns || cnt < 2u) continue;
                auto const d0 = decLdrXUimm(insns[0]);
                if (!d0 || d0->rn != 0) continue;
                if (sz == 8u && d0->rt == 0) {
                    auto const br = decBBl(insns[1], fn + 4u);
                    if (br && !br->isBl && dispatchesLevelIlgd(dispatchesLevelIlgd, br->target, 1)) {
                        cands.push_back({static_cast<int>(idx), fn, d0->off});
                    }
                } else if (sz <= 0x50u && dispatchesLevelIlgd(dispatchesLevelIlgd, fn, 0)) {
                    cands.push_back({static_cast<int>(idx), fn, d0->off});
                }
            }
            if (cands.size() == 1u) {
                out.ciIsLeaveGameDoneSlot = cands[0].slot;
                out.ciIsLeaveGameDoneVa   = cands[0].fn;
                out.ciMinecraftOff        = cands[0].mcOff;
            } else {
                ctx.addErr("CI::isLeaveGameDone: expected 1 candidate, got " + std::to_string(cands.size()));
            }
        } else {
            ctx.addErr("Level::isLeaveGameDone: expected 1 slot, got " + std::to_string(lvIlgdSlots.size()));
        }
    }

    // A4) ClientInstance::update & Minecraft::update
    {
        auto const updSlots = ctx.slotsFromXrefs(ctx.collectXrefs(hitsPtr), ciMap);
        if (updSlots.size() == 1u) {
            out.ciUpdateSlot = updSlots[0];
            out.ciUpdateVa   = ciSlots[static_cast<size_t>(updSlots[0])];

            if (out.ciMinecraftOff >= 0 && !mcSlots.empty()) {
                uintptr_t mcMin = UINTPTR_MAX;
                uintptr_t mcMax = 0;
                for (uintptr_t fn : mcSlots) {
                    if (img.isText(fn)) {
                        if (fn < mcMin) mcMin = fn;
                        if (fn > mcMax) mcMax = fn;
                    }
                }
                if (mcMin <= mcMax) {
                    uintptr_t const mcLo         = (mcMin > 0x20000u) ? (mcMin - 0x20000u) : 0u;
                    uintptr_t const mcHi         = mcMax + 0x20000u;
                    auto const [uSz, uIns, uCnt] = img.getFuncInsns(out.ciUpdateVa, 2048u);
                    (void)uSz;
                    std::set<uintptr_t> mcUpdCands;
                    for (size_t j = 0; j < uCnt; ++j) {
                        auto const br = decBBl(uIns[j], out.ciUpdateVa + j * 4u);
                        if (!br || !br->isBl || br->target < mcLo || br->target > mcHi) continue;
                        size_t const kStart  = (j >= 4u) ? (j - 4u) : 0u;
                        bool         loadsMc = false;
                        for (size_t k = kStart; k < j; ++k) {
                            auto const dl = decLdrXUimm(uIns[k]);
                            if (dl && dl->rt == 0 && dl->off == out.ciMinecraftOff) {
                                loadsMc = true;
                                break;
                            }
                        }
                        if (loadsMc) {
                            auto const [tst, ten] = img.funcBounds(br->target);
                            if (ten > tst && (ten - tst) >= 0x400u) {
                                mcUpdCands.insert(br->target);
                            }
                        }
                    }
                    if (mcUpdCands.size() == 1u) {
                        out.mcUpdateVa = *mcUpdCands.begin();
                    } else {
                        ctx.addErr("Minecraft::update: expected 1 candidate, got " + std::to_string(mcUpdCands.size()));
                    }
                }
            }
        } else {
            ctx.addErr("CI::update: expected 1 slot, got " + std::to_string(updSlots.size()));
        }
    }

    // A4a) ClientInstance::onTick and ItemInHandRenderer::tick. Both optional: a miss is a note.
    // The GameCallbacks base moves between versions. Its thunk adjusts x0 by the secondary
    // vtable's offset-to-top before branching to the body that spills the tick arguments.
    {
        auto const allCi = img.resolveAllVtables("14ClientInstance", &exactCache);
        std::map<uintptr_t, uintptr_t> tickBodies; // Body -> nearest following thunk, if any.
        for (auto const& c : allCi) {
            if (c.offToTop >= 0) continue;
            for (size_t slot = 3u; slot <= 10u && slot < c.slots.size(); ++slot) {
                uintptr_t const thunk = c.slots[slot];
                if (!img.isText(thunk)) continue;
                auto const [tIns, tCnt] = img.getInsns(thunk, 2u);
                if (tCnt != 2u) continue;
                auto const adj = decSubXUimm(tIns[0]);
                if (!adj || adj->rd != 0 || adj->rn != 0 || -static_cast<int64_t>(adj->imm) != c.offToTop) continue;
                auto const hop = decBBl(tIns[1], thunk + 4u);
                if (!hop || hop->isBl || !img.isText(hop->target)) continue;
                // The body builds a frame before it spills the two tick arguments, so match the first
                // `stp w2, w1` rather than the first instruction.
                auto const [bIns, bCnt] = img.getInsns(hop->target, 32u);
                for (size_t j = 0; j < bCnt; ++j) {
                    auto const stp = decStpWSigned(bIns[j]);
                    if (stp && stp->rt1 == 2 && stp->rt2 == 1) {
                        auto& bound = tickBodies[hop->target];
                        if (thunk > hop->target && (bound == 0 || thunk < bound)) bound = thunk;
                        break;
                    }
                }
            }
        }
        if (tickBodies.size() == 1u) {
            out.clientInstanceOnTickVa = tickBodies.begin()->first;
        } else {
            out.notes.push_back(
                "ClientInstance::onTick: expected 1 distinct thunk target, got " + std::to_string(tickBodies.size())
            );
        }

        if (tickBodies.size() == 1u && !ciSlots.empty()) {
            // The body runs on the GameCallbacks subobject, so it reloads the ClientInstance and
            // calls through the main vtable. The same slot is fetched twice (26.6x +0x5C8, 26.5x
            // +0x5D8): the tick is the `bl` whose `x0` is the register the `blr` returned in.
            // The thunk sits immediately after the body, so it is the scan bound.
            auto const [body, thunk] = *tickBodies.begin();
            size_t const    bodyMax = (thunk > body) ? std::min<size_t>((thunk - body) / 4u, 4096u) : 4096u;
            auto const [bIns, bCnt] = img.getInsns(body, bodyMax);
            std::set<uintptr_t> ticks;
            for (size_t j = 3u; j + 1u < bCnt; ++j) {
                auto const     fetch    = decBrBlr(bIns[j]);
                uint32_t const slotWord = bIns[j - 1u];
                uint32_t const callWord = bIns[j + 1u];
                // The byte offset is the scaled immediate. Division is used because a shift-and-mask of
                // these bits compiles to the wrong value.
                uint32_t const slotOff = ((slotWord / 1024u) % 4096u) * 8u;
                uint32_t const slotRt  = slotWord % 32u;
                if (!fetch || !fetch->isBlr || (slotWord / 4194304u) != 997u || slotRt != fetch->rn) continue;
                if (slotOff < 0x500 || static_cast<size_t>(slotOff / 8u) >= ciSlots.size()) continue;
                // `ldr xN,[x19]; ldr xN,[xN,#slot]; blr xN; bl tick`. The reload is the load directly
                // before the slot load; the sibling call writes x1 in between instead of calling.
                uint32_t const callTop = callWord / 4194304u;
                if (callTop < 592u || callTop > 607u) continue;
                if (!isSmallLdrX(bIns[j - 3u], static_cast<uint8_t>(slotRt))) continue;
                int64_t const disp = signExt(callWord % 67108864u, 26) * 4;
                auto const    tick =
                    BranchTarget{true, static_cast<uintptr_t>(static_cast<int64_t>(body + (j + 1u) * 4u) + disp)};
                uintptr_t const tgt = img.resolveVeneer(tick.target);
                if (img.isText(tgt) && !img.isPltStub(tgt)) ticks.insert(tgt);
            }
            if (ticks.size() == 1u) {
                out.itemInHandRendererTickVa = *ticks.begin();
            } else {
                out.notes.push_back(
                    "ItemInHandRenderer::tick: expected 1 call after the renderer vtable fetch, got "
                    + std::to_string(ticks.size())
                );
            }
        }
    }

    // A4b) MinecraftGame::updateGraphics and MinecraftGame::_update. Both are optional: a miss is
    // a note, not an error, so an older build that lacks the string does not fail resolution.
    // updateGraphics is not virtual; its body is the sole xref of "Update Graphics"
    // (mgUpdateGraphicsBodyVa, signature (MinecraftGame*, NonOwnerPointer<IClientInstance> const*,
    // Timer*)). "Minecraft Game - Frame update" actually lands in MinecraftGame::_update and is
    // kept in mcFrameUpdateVa for the 26.5x Timer::advanceTime scan and G1 caller exclusion.
    // mcOuterUpdateVa is MinecraftGame vtable slot 3 and the sole xref of "Main app outer update".
    // None of these is mcUpdateVa, which stays Minecraft::update.
    auto& mcFrameUpdateVa = ctx.mcFrameUpdateVa;
    {
        auto noteMiss = [&](char const* what, std::string why) {
            out.notes.push_back(std::string(what) + ": " + std::move(why));
        };
        auto soleContainingFn = [&](std::vector<uintptr_t> const& strVas) -> uintptr_t {
            std::set<uintptr_t> fns;
            for (uintptr_t pc : ctx.collectXrefs(strVas)) {
                uintptr_t const fst = img.funcBounds(pc).first;
                if (img.isText(fst)) fns.insert(fst);
            }
            return fns.size() == 1u ? *fns.begin() : 0;
        };

        if (hitsMcFrameUpdate.size() == 1u) {
            if (uintptr_t const fn = soleContainingFn(hitsMcFrameUpdate)) {
                mcFrameUpdateVa = fn;
                resolveScopedItemRegistryAnchors(img, out, mcFrameUpdateVa);
            } else {
                noteMiss("MinecraftGame::_update (frame update)", "expected 1 containing function");
            }
        } else {
            noteMiss(
                "MinecraftGame::_update (frame update)",
                "expected 1 string hit, got " + std::to_string(hitsMcFrameUpdate.size())
            );
        }

        if (mgUpdateGraphicsBodyVa != 0) {
            out.mcUpdateGraphicsVa = mgUpdateGraphicsBodyVa;
        } else if (hitsUpdateGraphics.size() != 1u) {
            noteMiss(
                "MinecraftGame::updateGraphics",
                "expected 1 string hit, got " + std::to_string(hitsUpdateGraphics.size())
            );
        } else {
            noteMiss("MinecraftGame::updateGraphics", "expected 1 containing function");
        }

        if (hitsMcOuterUpdate.size() == 1u && mgSlots.size() > 3u && img.isText(mgSlots[3])) {
            uintptr_t const fn = soleContainingFn(hitsMcOuterUpdate);
            if (fn != 0 && fn == mgSlots[3]) {
                out.mcOuterUpdateVa = fn;
            } else {
                noteMiss("MinecraftGame::_update", "string xref does not land on vtable slot 3");
            }
        } else {
            noteMiss(
                "MinecraftGame::_update",
                "expected 1 string hit and a text slot 3, got " + std::to_string(hitsMcOuterUpdate.size())
            );
        }
    }

    // A4c) Timer::advanceTime. 26.6x gates it inside ClientInstance::update; 26.5x moved the same
    // path into MinecraftGame::_update (mcFrameUpdateVa, 8192-insn window covers _clientUpdate).
    // Either way it is `tbz Wt, #0`, an fdiv of 1/60, then two calls. Optional: a layout that does
    // not match is a note.
    if (out.ciUpdateVa != 0 || mcFrameUpdateVa != 0) {
        uintptr_t const scanVa  = out.ciUpdateVa != 0 ? out.ciUpdateVa : mcFrameUpdateVa;
        auto const [uIns, uCnt] = img.getInsns(scanVa, 8192u);
        bool found              = false;
        // The gate is `tbz Wt, #0` and the register is not stable (the documented site uses w21,
        // the slot-24 body on 1.26.66.1 uses another). Take the one followed by the 1/60 fdiv.
        int tbzAt = -1;
        for (size_t j = 0; j + 1u < uCnt; ++j) {
            // tbz (not tbnz) Wt, #0: opcode 0x36000000. The tested register is in b[4:0] and is not
            // stable across versions, so it is not part of the match.
            if ((uIns[j] & 0x7F000000u) != 0x36000000u) continue;
            size_t const win = std::min(uCnt, j + 16u);
            bool         div = false;
            for (size_t k = j + 1u; k < win; ++k) {
                if (isFdivS(uIns[k])) {
                    div = true;
                    break;
                }
            }
            if (div) {
                tbzAt = static_cast<int>(j);
                break;
            }
        }
        std::set<uintptr_t> advCands;
        if (tbzAt >= 0) {
            size_t const win    = std::min(uCnt, static_cast<size_t>(tbzAt) + 48u);
            bool         sawDiv = false;
            for (size_t j = static_cast<size_t>(tbzAt) + 1u; j < win; ++j) {
                if (isFdivS(uIns[j])) sawDiv = true;
                if (!sawDiv) continue;
                auto const br = decBBl(uIns[j], scanVa + j * 4u);
                if (!br || !br->isBl || j == 0u) continue;
                // The `this` setup is not adjacent to the `bl`: 26.6x uses `add x0, x19, #imm` with a
                // `mov w1` in between, 26.5x loads the timer with `ldr x0, [xN, #imm]`.
                bool setsX0 = false;
                for (size_t k = j; k-- > j - std::min<size_t>(j, 4u);) {
                    if (auto const add = decAddXUimm(uIns[k]); add && add->rd == 0 && add->rn != 31) {
                        setsX0 = true;
                        break;
                    }
                    if (auto const ld = decLdrXUimm(uIns[k]); ld && ld->rt == 0 && ld->rn != 31 && ld->off != 0) {
                        setsX0 = true;
                        break;
                    }
                    if (decBBl(uIns[k], scanVa + k * 4u)) break;
                }
                if (setsX0) {
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (img.isText(tgt) && !img.isPltStub(tgt)) advCands.insert(tgt);
                }
            }
        }
        // The clock is a virtual call through the object at timer+imm: load it, load its vtable,
        // load the slot, then blr. A null check and a few moves sit between them on 1.26.66.1, and
        // the field offset and registers move between versions, so match the shape within a window.
        auto const clockCall = [](uint32_t const* ins, size_t n) noexcept {
            for (size_t k = 0; k + 3u < n; ++k) {
                auto const obj = decLdrXUimm(ins[k]);
                if (!obj || obj->off == 0 || obj->rn != 19) continue;
                size_t const end = std::min(n, k + 8u);
                for (size_t m = k + 1u; m + 2u < end; ++m) {
                    auto const vt = decLdrXUimm(ins[m]);
                    if (!vt || vt->off != 0 || vt->rn != obj->rt) continue;
                    auto const slot = decLdrXUimm(ins[m + 1u]);
                    auto const br   = decBrBlr(ins[m + 2u]);
                    if (slot && slot->rn == vt->rt && br && br->isBlr && br->rn == slot->rt) return true;
                }
            }
            return false;
        };
        if (advCands.size() == 1u) {
            uintptr_t fn = *advCands.begin();
            // Some versions call a one-instruction `b` thunk in front of the body.
            if (auto const [tIns, tCnt] = img.getInsns(fn, 1u); tCnt == 1u) {
                if (auto const hop = decBBl(tIns[0], fn); hop && !hop->isBl && img.isText(hop->target)) {
                    fn = hop->target;
                }
            }
            // funcBounds can close early on an inner ret, so read a fixed window of the body.
            auto const [aIns, aCnt] = img.getInsns(fn, 256u);
            if (aIns && clockCall(aIns, aCnt)) {
                out.timerAdvanceTimeVa = fn;
                found                  = true;
            } else if (scanVa != mcFrameUpdateVa) {
                // 26.5x keeps this path in the frame update window instead of ClientInstance::update.
            } else {
                out.notes.push_back("Timer::advanceTime: candidate lacks the timer clock call");
            }
        } else if (scanVa == mcFrameUpdateVa) {
            out.notes.push_back(
                "Timer::advanceTime: expected 1 candidate after the 1/60 fdiv, got " + std::to_string(advCands.size())
            );
        }
        if (!found && scanVa == out.ciUpdateVa && mcFrameUpdateVa != 0) {
            auto const [gIns, gCnt] = img.getInsns(mcFrameUpdateVa, 8192u);
            int gTbz                = -1;
            int gDiv                = -1;
            for (size_t j = 0; j < gCnt; ++j) {
                if (!isFdivS(gIns[j])) continue;
                int          gate = -1;
                size_t const back = j > 24u ? j - 24u : 0u;
                for (size_t k = j; k-- > back;) {
                    if ((gIns[k] & 0x7F000000u) == 0x36000000u) {
                        gate = static_cast<int>(k);
                        break;
                    }
                }
                if (gate >= 0) {
                    gTbz = gate;
                    gDiv = static_cast<int>(j);
                }
            }
            std::set<uintptr_t> gCands;
            if (gTbz >= 0 && gDiv >= 0) {
                size_t const win    = std::min(gCnt, static_cast<size_t>(gDiv) + 48u);
                bool         sawDiv = false;
                for (size_t j = static_cast<size_t>(gTbz) + 1u; j < win; ++j) {
                    if (isFdivS(gIns[j])) sawDiv = true;
                    if (!sawDiv) continue;
                    auto const br = decBBl(gIns[j], mcFrameUpdateVa + j * 4u);
                    if (!br || !br->isBl || j == 0u) continue;
                    bool setsX0 = false;
                    for (size_t k = j; k-- > j - std::min<size_t>(j, 4u);) {
                        if (auto const add = decAddXUimm(gIns[k]); add && add->rd == 0 && add->rn != 31) {
                            setsX0 = true;
                            break;
                        }
                        if (auto const ld = decLdrXUimm(gIns[k]); ld && ld->rt == 0 && ld->rn != 31 && ld->off != 0) {
                            setsX0 = true;
                            break;
                        }
                        if (decBBl(gIns[k], mcFrameUpdateVa + k * 4u)) break;
                    }
                    if (setsX0) {
                        uintptr_t const tgt = img.resolveVeneer(br->target);
                        if (img.isText(tgt) && !img.isPltStub(tgt)) gCands.insert(tgt);
                    }
                }
            }
            // Two calls of the same function count as one candidate; a later unrelated add/bl does not.
            if (gCands.size() == 1u || gCands.size() == 2u) {
                uintptr_t fn = *gCands.begin();
                if (auto const [tIns, tCnt] = img.getInsns(fn, 1u); tCnt == 1u) {
                    if (auto const hop = decBBl(tIns[0], fn); hop && !hop->isBl && img.isText(hop->target)) {
                        fn = hop->target;
                    }
                }
                auto const [body, bodyCnt] = img.getInsns(fn, 256u);
                if (body && clockCall(body, bodyCnt)) out.timerAdvanceTimeVa = fn;
            }
            if (out.timerAdvanceTimeVa == 0) {
                out.notes.push_back("Timer::advanceTime: not found in CI::update or frame update");
            }
        }
    }
    if (out.timerAdvanceTimeVa == 0) out.timerAdvanceTimeVa = findClientUpdateTimer(ctx);
    if (out.timerAdvanceTimeVa != 0) extractTimerAdvanceTimeOffsets(img, out);

    // A5) ClientInstance::getLocalPlayer (via FP11LocalPlayerv lambda operator())
    {
        std::set<int> glpSlots;
        for (uintptr_t fn6 : lpLamSlot6Fns) {
            auto const [sz, insns, cnt] = img.getFuncInsns(fn6, 128u);
            if (!insns || sz > 0x200u) continue;
            for (size_t j = 0; j + 1u < cnt; ++j) {
                auto const dl = decLdrXUimm(insns[j]);
                if (!dl || dl->off < 0x80 || (dl->off % 8) != 0) continue;
                auto const br = decBrBlr(insns[j + 1u]);
                if (br && br->isBlr && br->rn == dl->rt) {
                    int const slot = dl->off / 8;
                    if (slot < static_cast<int>(ciSlots.size())) {
                        glpSlots.insert(slot);
                    }
                }
            }
        }
        if (glpSlots.size() == 1u) {
            out.ciGetLocalPlayerSlot = *glpSlots.begin();
            out.ciGetLocalPlayerVa   = ciSlots[static_cast<size_t>(out.ciGetLocalPlayerSlot)];
        } else {
            ctx.addErr("CI::getLocalPlayer: expected 1 slot, got " + std::to_string(glpSlots.size()));
        }
    }

    // A6) ClientInstance::mMinecraftGame_off & getMinecraftGame
    {
        std::unordered_map<int32_t, int> fwdCounts;
        for (uintptr_t fn : ciSlots) {
            if (!img.isText(fn)) continue;
            auto const [ins4, cnt4] = img.getInsns(fn, 4u);
            if (cnt4 != 4u) continue;
            auto const d0 = decLdrXUimm(ins4[0]);
            auto const d1 = decLdrXUimm(ins4[1]);
            auto const d2 = decLdrXUimm(ins4[2]);
            auto const b3 = decBrBlr(ins4[3]);
            if (d0 && d0->rt == 0 && d0->rn == 0 && d1 && d1->rn == 0 && d1->off == 0 && d2 && b3 && !b3->isBlr
                && b3->rn == d2->rt) {
                fwdCounts[d0->off] += 1;
            }
        }
        int32_t bestOff   = -1;
        int     bestCount = 0;
        for (auto const& [off, cnt] : fwdCounts) {
            if (cnt > bestCount) {
                bestCount = cnt;
                bestOff   = off;
            }
        }
        if (bestOff >= 0 && bestCount >= 10) {
            out.ciMinecraftGameOff = bestOff;
            for (size_t idx = 0; idx < ciSlots.size(); ++idx) {
                uintptr_t const fn = ciSlots[idx];
                if (!img.isText(fn)) continue;
                auto const [ins2, cnt2] = img.getInsns(fn, 2u);
                if (cnt2 == 2u && ins2[1] == kInsnRet) {
                    auto const d0 = decLdrXUimm(ins2[0]);
                    if (d0 && d0->rt == 0 && d0->rn == 0 && d0->off == bestOff) {
                        out.ciGetMinecraftGameSlot = static_cast<int>(idx);
                        out.ciGetMinecraftGameVa   = fn;
                        break;
                    }
                }
            }
            if (out.ciGetMinecraftGameSlot < 0) {
                ctx.addErr("CI::getMinecraftGame: no 2-insn getter for mMinecraftGame_off");
            }
        } else {
            ctx.addErr("CI::mMinecraftGame_off: insufficient forwarders");
        }
    }

    // A7) ClientInstance::getLevel (forwarder pair or inlined via hasLevel)
    auto decodeMcLevelOff = [&](uintptr_t tgt) -> int32_t {
        if (!img.isText(tgt)) return -1;
        auto const [ins, cnt] = img.getInsns(tgt, 8u);
        for (size_t j = 0; j < cnt; ++j) {
            auto const dl = decLdrXUimm(ins[j]);
            if (dl && dl->rn == 0) return dl->off;
        }
        return -1;
    };
    if (out.ciMinecraftOff >= 0) {
        struct FwdPair {
            int       s0  = -1;
            int       s1  = -1;
            uintptr_t fn0 = 0;
            uintptr_t fn1 = 0;
            uintptr_t tgt = 0;
        };
        std::vector<FwdPair> fwdPairs;
        for (size_t idx = 0; idx + 1u < ciSlots.size(); ++idx) {
            uintptr_t const fn0 = ciSlots[idx];
            uintptr_t const fn1 = ciSlots[idx + 1u];
            if (!img.isText(fn0) || !img.isText(fn1)) continue;
            auto const [sz0, ins0, cnt0] = img.getFuncInsns(fn0, 4u);
            auto const [sz1, ins1, cnt1] = img.getFuncInsns(fn1, 4u);
            if (sz0 == 8u && sz1 == 8u && cnt0 >= 2u && cnt1 >= 2u) {
                auto const d0 = decLdrXUimm(ins0[0]);
                auto const b0 = decBBl(ins0[1], fn0 + 4u);
                auto const d1 = decLdrXUimm(ins1[0]);
                auto const b1 = decBBl(ins1[1], fn1 + 4u);
                if (d0 && d0->rt == 0 && d0->rn == 0 && d0->off == out.ciMinecraftOff && d1 && d1->rt == 0
                    && d1->rn == 0 && d1->off == out.ciMinecraftOff && b0 && !b0->isBl && b1 && !b1->isBl
                    && b0->target == b1->target) {
                    fwdPairs.push_back({static_cast<int>(idx), static_cast<int>(idx + 1u), fn0, fn1, b0->target});
                }
            }
        }
        if (fwdPairs.size() == 1u) {
            out.ciGetLevelSlot      = fwdPairs[0].s0;
            out.ciGetLevelConstSlot = fwdPairs[0].s1;
            out.ciGetLevelVa        = fwdPairs[0].fn0;
            out.ciGetLevelConstVa   = fwdPairs[0].fn1;
            out.mcGetLevelVa        = fwdPairs[0].tgt;
            // The shared tail is Minecraft::getLevel (`ldr x,[x0,#imm]`). The inlined fallback
            // never runs once this pair matches, so the level field offset has to come from here.
            out.mcLevelOff = decodeMcLevelOff(fwdPairs[0].tgt);
        } else {
            // Older clients inline NonOwnerPointer<Level>::get() after the two field loads.
            auto decodeInlineLevel = [&](uintptr_t fn) -> int32_t {
                auto const [sz, tins, tcnt] = img.getFuncInsns(fn, 24u);
                if (!tins || sz > 0x60u || tcnt < 2u || tcnt > 24u) return -1;
                int     mcReg = -1;
                int32_t levelOff = -1;
                for (size_t k = 0; k < tcnt; ++k) {
                    auto const w = tins[k];
                    if (w == kInsnRet) return levelOff;
                    auto const pc = fn + 4u * k;
                    if (decBBl(w, pc) || decBrBlr(w)) return -1;
                    if (levelOff > 0) {
                        auto branch = decCbzX(w, pc);
                        if (!branch) branch = decTbzBit0W(w, pc, true);
                        if (branch && branch->target > pc && branch->target < fn + sz) return levelOff;
                        continue;
                    }
                    auto const load = decLdrXUimm(w);
                    if (!load) continue;
                    if (mcReg < 0) {
                        if (load->rn == 0 && load->off == out.ciMinecraftOff && load->rt != 31) mcReg = load->rt;
                    } else if (load->rn == mcReg) {
                        if (load->off <= 0 || load->off >= 0x400 || load->off % 8 != 0) return -1;
                        levelOff = load->off;
                        // A two-load raw getter must place the result directly in x0.
                        if (tcnt == 2u && load->rt == 0) return levelOff;
                    } else if (load->rt == mcReg) {
                        return -1;
                    }
                }
                return -1;
            };
            std::set<std::pair<int, int32_t>> inlinedCands;
            for (size_t idx = 0; idx < ciSlots.size(); ++idx) {
                uintptr_t const fn = ciSlots[idx];
                if (!img.isText(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 12u);
                if (!insns || sz > 0x30u) continue;
                bool hasCmp0  = false;
                bool hasCset1 = false;
                for (size_t j = 0; j < cnt; ++j) {
                    if (insns[j] == kInsnCmpX0_0) hasCmp0 = true;
                    if (insns[j] == kInsnCsetW0Ne) hasCset1 = true;
                }
                if (!hasCmp0 || !hasCset1) continue;
                for (size_t j = 0; j + 1u < cnt; ++j) {
                    auto const dl = decLdrXUimm(insns[j]);
                    if (!dl || dl->off < 0x400 || (dl->off % 8) != 0) continue;
                    auto const br = decBrBlr(insns[j + 1u]);
                    if (!br || !br->isBlr || br->rn != dl->rt) continue;
                    int const tgtSlot = dl->off / 8;
                    if (tgtSlot >= 0 && static_cast<size_t>(tgtSlot) < ciSlots.size() && img.isText(ciSlots[tgtSlot])) {
                        auto const off = decodeInlineLevel(ciSlots[tgtSlot]);
                        if (off > 0) inlinedCands.emplace(tgtSlot, off);
                    }
                }
            }
            if (inlinedCands.size() == 1u) {
                auto const [sGl, lvOff] = *inlinedCands.begin();
                // hasLevel calls the const overload. Its non-const twin can be on either side.
                out.ciGetLevelConstSlot = sGl;
                out.ciGetLevelConstVa   = ciSlots[static_cast<size_t>(sGl)];
                out.mcLevelOff          = lvOff;
                auto const [sz, body, count] = img.getFuncInsns(out.ciGetLevelConstVa, 24u);
                for (int const slot : {sGl - 1, sGl + 1}) {
                    if (slot < 0 || static_cast<size_t>(slot) >= ciSlots.size()) continue;
                    auto const fn = ciSlots[static_cast<size_t>(slot)];
                    if (!img.isText(fn)) continue;
                    auto const [otherSz, other, otherCount] = img.getFuncInsns(fn, 24u);
                    if (other && otherSz == sz && otherCount == count && std::equal(body, body + count, other)) {
                        out.ciGetLevelSlot = slot;
                        out.ciGetLevelVa   = fn;
                        break;
                    }
                }
            } else {
                ctx.addErr("CI::getLevel: expected 1 forwarder or inlined getter");
            }
        }
    }

    // A8) ClientInstance::getGuiData (best-effort when GuiData RTTI is present)
    if (!guiDataCtorFns.empty()) {
        std::set<int32_t> scaleOffsets;
        for (uintptr_t f : guiDataCtorFns) {
            auto const [size, ins, count] = img.getFuncInsns(f);
            if (ins) collectGuiScaleOffsets(img, f, ins, count, scaleOffsets);
        }
        if (scaleOffsets.size() == 1u) out.guiDataScaleOff = *scaleOffsets.begin();

        int32_t guiOff = -1;
        for (uintptr_t f : guiDataCtorFns) {
            auto it = branchCallerMap.find(f);
            if (it == branchCallerMap.end()) continue;
            for (auto const& hit : it->second) {
                if (!hit.isBl) continue;
                uintptr_t const fst = img.funcBounds(hit.pc).first;
                if (ciMap.find(fst) == ciMap.end()) continue;
                auto const [after, aCnt] = img.getInsns(hit.pc + 4u, 4u);
                for (size_t j = 0; j < aCnt; ++j) {
                    auto const ds = decStrXUimm(after[j]);
                    if (ds && ds->off >= 0x100) {
                        guiOff = ds->off;
                        break;
                    }
                }
                if (guiOff >= 0) break;
            }
            if (guiOff >= 0) break;
        }
        if (guiOff >= 0) {
            out.ciGuiDataOff = guiOff;
            for (size_t idx = 0; idx < ciSlots.size(); ++idx) {
                uintptr_t const fn = ciSlots[idx];
                if (!img.isText(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 28u);
                if (!insns || sz > 0x80u) continue;
                size_t const checkN = std::min<size_t>(8u, cnt);
                for (size_t j = 0; j < checkN; ++j) {
                    auto const dl = decLdrXUimm(insns[j]);
                    if (dl && dl->rn == 0 && dl->off == guiOff) {
                        out.ciGetGuiDataSlot = static_cast<int>(idx);
                        out.ciGetGuiDataVa   = fn;
                        break;
                    }
                }
                if (out.ciGetGuiDataSlot >= 0) break;
            }
        }
    }

    // A9) ClientInstance::setCameraEntity / getCameraEntity / setCameraTargetEntity / getCameraTargetEntity
    {
        struct CamEntCand {
            int     idx    = -1;
            int32_t offCam = -1;
            int32_t offTgt = -1;
        };
        std::vector<CamEntCand> cands;
        for (size_t idx = 0; idx + 3u < ciSlots.size(); ++idx) {
            uintptr_t const f0 = ciSlots[idx];
            uintptr_t const f1 = ciSlots[idx + 1u];
            uintptr_t const f2 = ciSlots[idx + 2u];
            uintptr_t const f3 = ciSlots[idx + 3u];
            if (!img.isText(f0) || !img.isText(f1) || !img.isText(f2) || !img.isText(f3)) continue;
            auto const [i0, c0] = img.getInsns(f0, 2u);
            auto const [i1, c1] = img.getInsns(f1, 2u);
            auto const [i2, c2] = img.getInsns(f2, 2u);
            auto const [i3, c3] = img.getInsns(f3, 2u);
            if (c0 != 2u || c1 != 2u || c2 != 2u || c3 != 2u) continue;
            if (i0[1] != kInsnRet || i1[1] != kInsnRet || i2[1] != kInsnRet || i3[1] != kInsnRet) continue;
            auto const s0 = decStrXUimm(i0[0]);
            auto const g0 = decLdrXUimm(i1[0]);
            auto const s1 = decStrXUimm(i2[0]);
            auto const g1 = decLdrXUimm(i3[0]);
            if (s0 && g0 && s1 && g1 && s0->rt == 1 && s0->rn == 0 && g0->rt == 0 && g0->rn == 0 && g0->off == s0->off
                && s1->rt == 1 && s1->rn == 0 && g1->rt == 0 && g1->rn == 0 && g1->off == s1->off && s1->off > s0->off
                && (s1->off - s0->off) <= 0x40) {
                cands.push_back({static_cast<int>(idx), s0->off, s1->off});
            }
        }
        if (cands.size() == 1u) {
            int const idx                   = cands[0].idx;
            out.ciSetCameraEntitySlot       = idx;
            out.ciSetCameraEntityVa         = ciSlots[static_cast<size_t>(idx)];
            out.ciGetCameraEntitySlot       = idx + 1;
            out.ciGetCameraEntityVa         = ciSlots[static_cast<size_t>(idx + 1)];
            out.ciCameraEntityOff           = cands[0].offCam;
            out.ciSetCameraTargetEntitySlot = idx + 2;
            out.ciSetCameraTargetEntityVa   = ciSlots[static_cast<size_t>(idx + 2)];
            out.ciGetCameraTargetEntitySlot = idx + 3;
            out.ciGetCameraTargetEntityVa   = ciSlots[static_cast<size_t>(idx + 3)];
            out.ciCameraTargetEntityOff     = cands[0].offTgt;
        } else {
            ctx.addErr(
                "CI::getCameraEntity: expected 1 adjacent setter/getter pair, got " + std::to_string(cands.size())
            );
        }
    }

    // A10) ClientInstance::getLevelRenderer & ClientInstance::getOptions & LevelRenderer::renderLevel
    auto& igpsRenderLevelVa = ctx.igpsRenderLevelVa;
    {
        std::set<uintptr_t> igpsFns;
        for (uintptr_t pc : ctx.xrefsViaStrOrScope(hitsIgpsRender, extraIgpsScope)) {
            igpsFns.insert(img.funcBounds(pc).first);
        }
        if (igpsFns.size() == 1u) {
            igpsRenderLevelVa = *igpsFns.begin();
        }
    }

    {
        struct GlrCand {
            int       slot          = -1;
            uintptr_t fn            = 0;
            int32_t   lrOff         = -1;
            uintptr_t lrGetLrpVa    = 0;
            int32_t   inlinedLrpOff = -1;
        };
        std::vector<GlrCand> glrCands;
        for (size_t idx = 0; idx + 1u < ciSlots.size(); ++idx) {
            uintptr_t const fn0 = ciSlots[idx];
            uintptr_t const fn1 = ciSlots[idx + 1u];
            if (!img.isText(fn0) || !img.isText(fn1)) continue;
            auto const [ins2, cnt2] = img.getInsns(fn0, 2u);
            if (cnt2 != 2u || ins2[1] != kInsnRet) continue;
            auto const d0 = decLdrXUimm(ins2[0]);
            if (!d0 || d0->rt != 0 || d0->rn != 0) continue;

            auto const [szNext, insNext, cntNext] = img.getFuncInsns(fn1, 10u);
            if (!insNext) continue;
            bool         usesOff = false;
            size_t const checkN  = std::min<size_t>(6u, cntNext);
            for (size_t j = 0; j < checkN; ++j) {
                if (auto const dl = decLdrXUimm(insNext[j]); dl && dl->rn == 0 && dl->off == d0->off) {
                    usesOff = true;
                    break;
                }
            }
            if (!usesOff) continue;

            bool      callsLr       = false;
            uintptr_t lrGetLrpVa    = 0;
            int32_t   inlinedLrpOff = -1;
            if (lrLo > 0 && lrHi > lrLo) {
                for (size_t j = 0; j < cntNext; ++j) {
                    auto const br = decBBl(insNext[j], fn1 + j * 4u);
                    if (br && br->target >= lrLo && br->target <= lrHi) {
                        callsLr = true;
                        if (br->isBl && lrGetLrpVa == 0) {
                            lrGetLrpVa = br->target;
                        }
                    }
                }
            }
            if (!callsLr && szNext == 0x10u && cntNext == 4u && insNext[3] == kInsnRet) {
                auto const n0 = decLdrXUimm(insNext[0]);
                auto const n1 = decLdrXUimm(insNext[1]);
                auto const n2 = decLdrXUimm(insNext[2]);
                if (n0 && n1 && n2 && n0->rn == 0 && n0->off == d0->off && n1->rn == n0->rt && n1->off >= 0x200
                    && n2->rt == 0 && n2->rn == n1->rt) {
                    callsLr       = true;
                    inlinedLrpOff = n1->off;
                }
            }
            if (callsLr) {
                glrCands.push_back({static_cast<int>(idx), fn0, d0->off, lrGetLrpVa, inlinedLrpOff});
            }
        }
        if (glrCands.size() == 1u) {
            auto const& c              = glrCands[0];
            out.ciGetLevelRendererSlot = c.slot;
            out.ciGetLevelRendererVa   = c.fn;
            out.ciLevelRendererOff     = c.lrOff;
            if (c.lrGetLrpVa != 0) {
                auto const [gIns, gCnt] = img.getInsns(c.lrGetLrpVa, 2u);
                if (gCnt == 2u && gIns[1] == kInsnRet) {
                    auto const dl = decLdrXUimm(gIns[0]);
                    if (dl && dl->rt == 0 && dl->rn == 0) {
                        out.lrGetLevelRendererPlayerVa = c.lrGetLrpVa;
                        out.lrLevelRendererPlayerOff   = dl->off;
                    }
                }
            } else if (c.inlinedLrpOff >= 0) {
                out.lrLevelRendererPlayerOff = c.inlinedLrpOff;
            }
        } else {
            ctx.addErr("CI::getLevelRenderer: expected 1 candidate, got " + std::to_string(glrCands.size()));
        }
    }

    // CI::getOptions
    {
        struct OptCand {
            int       s0  = -1;
            int       s1  = -1;
            uintptr_t fn0 = 0;
            uintptr_t fn1 = 0;
            int32_t   off = -1;
        };
        std::vector<OptCand> optCands;
        for (size_t idx = 0; idx + 4u < ciSlots.size(); ++idx) {
            uintptr_t const fn0 = ciSlots[idx];
            uintptr_t const fn1 = ciSlots[idx + 1u];
            if (!img.isText(fn0) || !img.isText(fn1)) continue;
            auto const [i0, c0] = img.getInsns(fn0, 2u);
            auto const [i1, c1] = img.getInsns(fn1, 2u);
            if (c0 != 2u || c1 != 2u || i0[1] != kInsnRet || i1[1] != kInsnRet) continue;
            auto const d0 = decLdrXUimm(i0[0]);
            auto const d1 = decLdrXUimm(i1[0]);
            if (!d0 || !d1 || d0->rt != 0 || d0->rn != 0 || d1->rt != 0 || d1->rn != 0 || d0->off != d1->off) {
                continue;
            }
            int32_t const off          = d0->off;
            bool          hasSharedPtr = false;
            for (size_t delta : {2u, 3u, 4u}) {
                uintptr_t const fnSp = ciSlots[idx + delta];
                if (!img.isText(fnSp)) continue;
                auto const [spSz, spIns, spCnt] = img.getFuncInsns(fnSp, 14u);
                (void)spSz;
                bool hasLo = false;
                bool hasHi = false;
                for (size_t j = 0; j < spCnt; ++j) {
                    auto const dl = decLdrXUimm(spIns[j]);
                    if (dl && dl->rn == 0) {
                        if (dl->off == off) hasLo = true;
                        if (dl->off == off + 8) hasHi = true;
                    }
                }
                if (hasLo && hasHi) {
                    hasSharedPtr = true;
                    break;
                }
            }
            if (hasSharedPtr) {
                optCands.push_back({static_cast<int>(idx), static_cast<int>(idx + 1u), fn0, fn1, off});
            }
        }
        if (optCands.size() == 1u) {
            out.ciGetOptionsSlot      = optCands[0].s0;
            out.ciGetOptionsConstSlot = optCands[0].s1;
            out.ciGetOptionsVa        = optCands[0].fn0;
            out.ciGetOptionsConstVa   = optCands[0].fn1;
            out.ciOptionsOff          = optCands[0].off;
        } else {
            ctx.addErr("CI::getOptions: expected 1 paired shared_ptr getter, got " + std::to_string(optCands.size()));
        }
    }

    resolveScenePop(img, out, ctx.getSlots("SceneStack"), ctx.collectXrefs(popEventVts));
    resolveFetchEntity(img, out, clvSlots.empty() ? lvSlots : clvSlots);
    resolveBlockEntity(img, out, ctx.getSlots("BlockSource"), ctx.collectLambdaSlot6FromHits(blockHits));
    resolveBlockUpdates(img, out, ctx.getSlots("BlockSource"), ctx.collectLambdaSlot6FromHits(updateHits));
    resolveBlockClip(
        img,
        out,
        ctx.getSlots("BlockSource"),
        ctx.getSlots("Dimension"),
        ctx.collectXrefs(hitsNoBlockSource),
        ctx.collectLambdaSlot6FromHits(pickHits),
        ctx.collectXrefs(pickVts)
    );

    // A11) ClientInstance::isInGame, isShowingMenu, SceneStack::getTopScreenName (via "pause_screen")
    {
        std::set<std::pair<int, uintptr_t>> psShort;
        std::set<std::pair<int, uintptr_t>> psLong;
        for (uintptr_t pc : ctx.collectXrefs(hitsPauseScreen)) {
            auto const [fst, fen] = img.funcBounds(pc);
            auto it               = ciMap.find(fst);
            if (it != ciMap.end()) {
                if (fen > fst && (fen - fst) <= 0x20u) {
                    psShort.emplace(it->second, fst);
                } else {
                    psLong.emplace(it->second, fst);
                }
            }
        }
        int32_t ciSsVoff    = -1;
        int32_t ssTopVoff   = -1;
        int32_t ssEmptyVoff = -1;
        if (psLong.size() == 1u) {
            auto const voffs = img.extractBlrVoffs(psLong.begin()->second, 64u);
            if (voffs.size() >= 2u) {
                ciSsVoff  = voffs[0];
                ssTopVoff = voffs[1];
            }
        }
        if (psShort.size() == 1u) {
            auto const [ins4, cnt4] = img.getInsns(psShort.begin()->second, 4u);
            if (cnt4 == 4u) {
                auto const br = decBBl(ins4[3], psShort.begin()->second + 12u);
                if (br && !br->isBl) {
                    auto const hvoffs = img.extractBlrVoffs(br->target, 64u);
                    if (hvoffs.size() >= 2u) {
                        ssEmptyVoff = hvoffs[1];
                    }
                }
            }
        }
        if (ssTopVoff > 0) {
            int const ssSlot                   = ssTopVoff / 8;
            out.sceneStackGetTopScreenNameSlot = ssSlot;
            auto const& ssSlots                = ctx.getSlots("SceneStack");
            if (ssSlot < static_cast<int>(ssSlots.size())) {
                out.sceneStackGetTopScreenNameVa = ssSlots[static_cast<size_t>(ssSlot)];
            }
        }
        if (ciSsVoff > 0) {
            std::set<int> current;
            for (size_t i = 0; i < ciSlots.size(); ++i) {
                auto const [sz, ins, n] = img.getFuncInsns(ciSlots[i]);
                bool sret               = false;
                for (size_t j = 0; j < n; ++j) {
                    sret          |= savesSret(ins[j]);
                    auto const br  = decBrBlr(ins[j]);
                    if (sret && br && !br->isBlr && virtualSlot(ins, j) == ciSsVoff / 8) {
                        current.insert(static_cast<int>(i));
                    }
                }
            }
            if (current.size() == 1) {
                out.ciGetCurrentSceneStackSlot = *current.begin();
                out.ciGetCurrentSceneStackVa   = ciSlots[*current.begin()];
            }
        }
        if (ciSsVoff > 0 && ssEmptyVoff > 0) {
            struct IgCand {
                int       slot     = -1;
                uintptr_t fn       = 0;
                int       menuSlot = -1;
            };
            std::vector<IgCand> igCands;
            for (size_t idx = 0; idx < ciSlots.size(); ++idx) {
                uintptr_t const fn = ciSlots[idx];
                if (!img.isText(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 140u);
                if (!insns || sz < 0x80u || sz > 0x280u) continue;
                auto const voffs = img.extractBlrVoffs(fn, 96u);
                if (voffs.size() < 3u || voffs[0] != ciSsVoff || voffs[1] != ssEmptyVoff) continue;
                size_t const scanN = std::min<size_t>(96u, cnt);
                for (size_t j = 0; j < scanN; ++j) {
                    auto const dl = decLdrXUimm(insns[j]);
                    if (!dl || dl->off <= 0 || (dl->off % 8) != 0) continue;
                    size_t const kEnd  = std::min(scanN - 1u, j + 4u);
                    bool         found = false;
                    for (size_t k = j + 1u; k < kEnd; ++k) {
                        auto const br = decBrBlr(insns[k]);
                        if (br && br->isBlr && br->rn == dl->rt) {
                            auto const eor = isEorWImm1(insns[k + 1u]);
                            if (eor && eor->src == 0) {
                                igCands.push_back({static_cast<int>(idx), fn, dl->off / 8});
                                found = true;
                                break;
                            }
                        }
                    }
                    if (found) break;
                }
            }
            if (igCands.size() == 1u) {
                out.ciIsInGameSlot      = igCands[0].slot;
                out.ciIsInGameVa        = igCands[0].fn;
                out.ciIsShowingMenuSlot = igCands[0].menuSlot;
                if (igCands[0].menuSlot >= 0 && static_cast<size_t>(igCands[0].menuSlot) < ciSlots.size()) {
                    out.ciIsShowingMenuVa = ciSlots[static_cast<size_t>(igCands[0].menuSlot)];
                }
            } else {
                ctx.addErr("CI::isInGame: expected 1 candidate, got " + std::to_string(igCands.size()));
            }
        } else {
            ctx.addErr("CI::isInGame: pause_screen anchors incomplete");
        }
    }

    // A11b) ClientInstance progress / world-loading progress screen thunks.
    // Each is a 16-byte slot (adrp+add of the screen name, mov of its length, tail branch to the
    // shared top-screen compare helper), the same shape as isShowingMenu's neighbours.
    {
        auto resolveScreenThunk =
            [&](std::vector<uintptr_t> const& hits, std::string_view name, int& outSlot, uintptr_t& outVa) {
                if (hits.empty()) {
                    ctx.addErr(std::string("CI::") + std::string(name) + ": screen string absent");
                    return;
                }
                std::set<int> slots;
                for (uintptr_t pc : ctx.collectXrefs(hits)) {
                    auto const [fst, fen] = img.funcBounds(pc);
                    auto it               = ciMap.find(fst);
                    if (it == ciMap.end() || fen <= fst || (fen - fst) != 0x10u) continue;
                    auto const [ins, cnt] = img.getInsns(fst, 4u);
                    if (cnt != 4u) continue;
                    auto const ad  = decAdrp(ins[0], fst);
                    auto const add = decAddXUimm(ins[1]);
                    auto const mv  = decMovzW(ins[2]);
                    auto const br  = decBBl(ins[3], fst + 12u);
                    if (!ad || !add || !mv || !br || br->isBl) continue;
                    if (add->rn != ad->rd || mv->rd != 2u) continue;
                    uintptr_t const target    = ad->page + static_cast<uintptr_t>(add->imm);
                    bool            namesThis = false;
                    for (uintptr_t va : hits) {
                        if (va == target) {
                            namesThis = true;
                            break;
                        }
                    }
                    if (!namesThis) continue;
                    if (mv->imm16 != name.size()) continue;
                    slots.insert(it->second);
                }
                if (slots.size() == 1u) {
                    outSlot = *slots.begin();
                    outVa   = ciSlots[static_cast<size_t>(outSlot)];
                } else {
                    ctx.addErr(
                        std::string("CI::") + std::string(name) + ": expected 1 thunk, got "
                        + std::to_string(slots.size())
                    );
                }
            };
        resolveScreenThunk(hitsProgressScreen, "progress_screen", out.ciIsProgressScreenSlot, out.ciIsProgressScreenVa);
        resolveScreenThunk(
            hitsWorldLoadingProgressScreen,
            "world_loading_progress_screen",
            out.ciIsWorldLoadingProgressScreenSlot,
            out.ciIsWorldLoadingProgressScreenVa
        );
    }

    // A12) ClientInstance::onGameEventNotification
    {
        int       gevSlot = -1;
        uintptr_t gevVa   = 0;
        for (uintptr_t fn6 : gevLamSlot6Fns) {
            auto const [sz, insns, cnt] = img.getFuncInsns(fn6, 16u);
            (void)sz;
            if (!insns) continue;
            for (size_t j = 0; j + 1u < cnt; ++j) {
                auto const dl = decLdrXUimm(insns[j]);
                if (!dl || dl->off <= 0 || (dl->off % 8) != 0) continue;
                auto const br = decBrBlr(insns[j + 1u]);
                if (br && br->rn == dl->rt) {
                    int const s = dl->off / 8;
                    if (s >= 0 && static_cast<size_t>(s) < ciSlots.size()) {
                        gevSlot = s;
                        gevVa   = ciSlots[static_cast<size_t>(s)];
                        break;
                    }
                }
            }
            if (gevSlot >= 0) break;
        }
        if (gevSlot >= 0) {
            out.ciOnGameEventNotificationSlot = gevSlot;
            out.ciOnGameEventNotificationVa   = gevVa;
        } else {
            ctx.addErr("CI::onGameEventNotification: could not resolve from lambda");
        }
    }

    // A13) Level::tick & ClientLevel/MultiPlayerLevel::tick
    {
        auto lvTickSlots = ctx.slotsFromXrefs(ctx.xrefsViaStrOrScope(hitsLvTick, extraLvTickScope), lvMap);
        if (lvTickSlots.empty() && !lvTickStructCands.empty()) {
            if (lvTickStructCands.size() == 1u) {
                lvTickSlots.push_back(lvTickStructCands[0].slot);
            } else {
                // Disambiguate when multiple Level slots match broad size/blr bounds:
                // true Level::tick has >= 8 virtual calls (BLR) and direct subclass callers in .text.
                for (auto const& c : lvTickStructCands) {
                    auto   it        = branchCallerMap.find(c.fn);
                    size_t callerCnt = (it != branchCallerMap.end()) ? it->second.size() : 0u;
                    if (c.blrCnt >= 8u && callerCnt >= 1u) {
                        lvTickSlots.push_back(c.slot);
                    }
                }
                if (lvTickSlots.empty()) {
                    for (auto const& c : lvTickStructCands) {
                        if (c.blrCnt >= 8u) lvTickSlots.push_back(c.slot);
                    }
                }
            }
        }
        if (lvTickSlots.size() == 1u) {
            int const sLt     = lvTickSlots[0];
            out.levelTickSlot = sLt;
            out.levelTickVa   = lvSlots[static_cast<size_t>(sLt)];
            if (static_cast<size_t>(sLt) < clvSlots.size()) {
                out.clientLevelTickVa = clvSlots[static_cast<size_t>(sLt)];
            }

            // ServerLevel::_subTick: decode Level::tick virtual BLR offset (typically slot == serverLevelSlotCount - 2)
            if (!slvSlots.empty()) {
                auto const blrVoffs    = img.extractBlrVoffs(out.levelTickVa, 256u);
                int        subTickSlot = -1;
                for (int32_t off : blrVoffs) {
                    int const slot = off / 8;
                    if (slot == out.serverLevelSlotCount - 2 && static_cast<size_t>(slot) < slvSlots.size()
                        && img.isText(slvSlots[static_cast<size_t>(slot)])) {
                        subTickSlot = slot;
                        break;
                    }
                }
                if (subTickSlot < 0) {
                    for (int32_t off : blrVoffs) {
                        int const slot = off / 8;
                        if (slot >= 0 && static_cast<size_t>(slot) < slvSlots.size()
                            && static_cast<size_t>(slot) < lvSlots.size()
                            && slvSlots[static_cast<size_t>(slot)] != lvSlots[static_cast<size_t>(slot)]
                            && img.isText(slvSlots[static_cast<size_t>(slot)])) {
                            subTickSlot = slot;
                        }
                    }
                }
                if (subTickSlot >= 0) {
                    out.serverLevelSubTickSlot = subTickSlot;
                    out.serverLevelSubTickVa   = slvSlots[static_cast<size_t>(subTickSlot)];
                } else {
                    ctx.addErr("ServerLevel::_subTick: could not resolve from Level::tick");
                }
            }
        } else {
            ctx.addErr("Level::tick: expected 1 Level slot, got " + std::to_string(lvTickSlots.size()));
        }
    }
}

} // namespace playback::platform::android::anchors_detail
