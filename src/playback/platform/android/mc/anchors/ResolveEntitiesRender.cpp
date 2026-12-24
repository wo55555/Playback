#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/anchors/ResolveInternal.h"

#include "playback/platform/android/mc/anchors/Arm64Decode.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace playback::platform::android::anchors_detail {

namespace {

bool hasImm32Insn(uint32_t const* code, size_t count, uint32_t imm) noexcept {
    if (!code || count == 0) return false;
    uint16_t const lo = static_cast<uint16_t>(imm & 0xFFFFu);
    uint32_t const hi = (imm >> 16) & 0xFFFFu;
    for (size_t i = 0; i < count; ++i) {
        uint32_t const w = code[i];
        // movz wD, #lo -> movk wD, #hi, lsl #16
        if (auto const mz = decMovzW(w); mz && mz->imm16 == lo) {
            uint32_t const movkHi = 0x72A00000u | (hi << 5) | mz->rd;
            for (size_t j = i + 1; j < std::min(count, i + 8u); ++j) {
                if (arm64decode::isBl(code[j]) || decBrBlr(code[j])) break;
                if (code[j] == movkHi) return true;
            }
        }
        // movz wD, #hi, lsl #16 -> movk wD, #lo
        if ((w & 0xFFE00000u) == 0x52A00000u && ((w >> 5) & 0xFFFFu) == hi) {
            uint8_t const  rd     = static_cast<uint8_t>(w & 0x1Fu);
            uint32_t const movkLo = 0x72800000u | (static_cast<uint32_t>(lo) << 5) | rd;
            for (size_t j = i + 1; j < std::min(count, i + 8u); ++j) {
                if (arm64decode::isBl(code[j]) || decBrBlr(code[j])) break;
                if (code[j] == movkLo) return true;
            }
        }
    }
    return false;
}

bool hasInterpolatorHash(uint32_t const* p, size_t call) {
    constexpr uint32_t kMovementInterpolatorComponentId = 0x02BC1330u;
    for (size_t i = call > 64 ? call - 64 : 0; i < call; ++i) {
        if (auto lo = decMovzW(p[i]); lo && lo->imm16 == (kMovementInterpolatorComponentId & 0xffffu)) {
            auto const hi = 0x72a00000u | ((kMovementInterpolatorComponentId >> 16) << 5) | lo->rd;
            for (size_t j = i + 1; j < std::min(call, i + 8); ++j) {
                if (arm64decode::isBl(p[j])) break;
                if (p[j] == hi) return true;
            }
        }
    }
    return false;
}

bool clearsInterpolator(RuntimeImage const& img, uintptr_t fn) {
    auto const [p, n] = img.getInsns(fn, 16);
    unsigned zeroQ = 32, cleared = 0;
    for (size_t i = 0; i < n; ++i) {
        auto const w = p[i];
        if (w == kInsnRet) return cleared == 15;
        if ((w & 0xffffffe0u) == 0x6f00e400u || (w & 0xffffffe0u) == 0x4f000400u) zeroQ = w & 31u;
        else if (zeroQ < 32 && w == (0xad000000u | (zeroQ << 10) | zeroQ)) cleared |= 3; // stp qN,qN,[x0]
        else if (auto st = decStpXSigned(w);
                 st && !st->rn && st->rt1 == 31 && st->rt2 == 31 && (st->off == 0 || st->off == 16))
            cleared |= 1u << (st->off / 16);
        else if (w == 0xf801d01fu || w == 0xf900101fu) cleared |= 12; // stur xzr,+29 or str xzr,+32
        else if (w == 0xb900201fu) cleared |= 4;                      // str wzr,+32
        else if (w == 0x3900901fu) cleared |= 8;                      // strb wzr,+36
        else return false;
    }
    return false;
}

void resolveActorEnumeration(ResolveContext& ctx, std::vector<uintptr_t> const& slots) {
    auto const&         img = ctx.img;
    auto&               out = ctx.out;
    std::set<uintptr_t> constructors, stops;
    if (auto it = ctx.vtables.find("AddActorPacket"); it != ctx.vtables.end()) {
        for (auto const& [vt, pcs] : img.findAdrpAddXrefsBatch({it->second.vtable})) {
            for (auto pc : pcs) constructors.insert(img.funcBounds(pc).first);
        }
        constructors.erase(0);
    }
    std::vector<std::pair<int, int>> alive;
    std::set<int>                    spawn;
    for (size_t s = 0; s < slots.size(); ++s) {
        auto const fn = slots[s];
        if (!img.isText(fn)) continue;
        auto const [p, n] = img.getInsns(fn, 4);
        if (n == 4 && p[3] == kInsnRet && p[2] == 0x1a9f17e0u) { // cset w0,eq
            auto const ld = decLdrbUimm(p[0]);
            if (ld && !ld->rn && ld->rt != 31 && p[1] == (0x7100001fu | (unsigned(ld->rt) << 5)))
                alive.emplace_back(static_cast<int>(s), ld->off);
        }
        if (constructors.empty() && fn != out.actorTeleportToVa) continue;
        auto const [size, code, count] = img.getFuncInsns(fn);
        bool sret = false, entry = true;
        for (size_t i = 0; i < count; ++i) {
            if (entry && savesSret(code[i])) sret = true;
            auto const b = decBBl(code[i], fn + 4 * i);
            if (!b || !b->isBl) continue;
            entry             = false;
            auto const target = img.resolveVeneer(b->target);
            if (sret && constructors.count(target)) spawn.insert(static_cast<int>(s));
            if (fn == out.actorTeleportToVa && hasInterpolatorHash(code, i) && clearsInterpolator(img, target))
                stops.insert(target);
        }
    }
    if (alive.size() == 1) {
        std::tie(out.actorIsAliveSlot, out.actorRemovedOff) = alive[0];
        out.actorIsAliveVa                                  = slots[out.actorIsAliveSlot];
    }
    if (spawn.size() == 1) {
        out.actorTryCreateAddActorPacketSlot = *spawn.begin();
        out.actorTryCreateAddActorPacketVa   = slots[*spawn.begin()];
    }
    if (stops.size() == 1) out.movementInterpolatorStopVa = *stops.begin();
}

// Track argument copies across calls. Positive values are byte offsets loaded from self.
struct CoordinatorRegs {
    enum : int32_t { Self = -1, Source = -2, Vtable = -3, Method = -4, Result = -5, Sret = -6 };
    std::array<int32_t, 32> reg{Self, Source};

    void call() { std::fill_n(reg.begin(), 19, 0); }

    enum Scan { Area, Camera, Map };

    void step(uint32_t w, Scan scan) {
        if (auto mv = decMovXReg(w)) {
            reg[mv->dst] = reg[mv->src];
            if (scan == Camera && mv->dst == 8 && mv->src != 31) reg[8] = Sret;
        } else if (auto ld = decLdrXUimm(w)) {
            auto const base = reg[ld->rn];
            reg[ld->rt]     = 0;
            if (base == Source && !ld->off) reg[ld->rt] = Vtable;
            if (base == Vtable) reg[ld->rt] = Method;
            if (scan == Camera && base == Self && ld->off >= 0x600 && ld->off <= 0x1000) reg[ld->rt] = ld->off;
        } else if (auto add = decAddXUimm(w)) {
            reg[add->rd] = add->rn == 31 ? Sret : 0;
        } else if (auto word = decLdrWUimm(w)) {
            auto const base = reg[word->rn];
            reg[word->rt]   = base == Result && !word->off ? Result : 0;
            if (scan == Area && base == Self && word->off >= 0x40 && word->off <= 0xc0
                && (!word->rn || (word->rn >= 19 && word->rn <= 28)))
                reg[word->rt] = word->off;
        } else if (auto copy = decMovWReg(w)) {
            auto const value = reg[copy->src];
            reg[copy->dst]   = scan == Area && (value == Result || value > 0) ? value : 0;
        } else if (auto mz = decMovzW(w)) {
            reg[mz->rd] = 0;
        } else if (auto pair = decLdpXSigned(w)) {
            reg[pair->rt1] = reg[pair->rt2] = 0;
        }
        reg[31] = 0;
    }
};

void resolveCoordinatorCallbacks(ResolveContext& ctx, ResolveContext::Addresses const& slots) {
    if (slots.size() <= 5) return;
    auto const& img                             = ctx.img;
    auto&       out                             = ctx.out;
    out.renderChunkCoordinatorOnAreaChangedSlot = 4;
    out.renderChunkCoordinatorOnAreaChangedVa   = slots[4];

    CoordinatorRegs   regs;
    std::set<int32_t> offsets;
    auto const [size, p, n] = img.getFuncInsns(slots[4]);
    for (size_t i = 0; i < n; ++i) {
        auto const w  = p[i];
        auto const br = decBrBlr(w);
        if (arm64decode::isBl(w) || (br && br->isBlr)) {
            bool const sourceCall =
                br && regs.reg[0] == CoordinatorRegs::Source && regs.reg[br->rn] == CoordinatorRegs::Method;
            regs.call();
            if (sourceCall) regs.reg[0] = CoordinatorRegs::Result;
        } else if ((w & 0xffe0fc1fu) == 0x6b00001fu) { // cmp Wn,Wm
            auto const a = regs.reg[(w >> 5) & 31u], b = regs.reg[(w >> 16) & 31u];
            if (a == CoordinatorRegs::Result && b > 0) offsets.insert(b);
            if (b == CoordinatorRegs::Result && a > 0) offsets.insert(a);
        } else {
            regs.step(w, CoordinatorRegs::Area);
        }
    }
    if (offsets.size() == 1) out.renderChunkCoordinatorDimTypeOff = *offsets.begin();

    std::set<uintptr_t> dirty;
    auto const [blockSize, code, count] = img.getFuncInsns(slots[5]);
    for (size_t i = 0; i < count; ++i) {
        auto const bl = decBBl(code[i], slots[5] + 4 * i);
        if (!bl || !bl->isBl) continue;
        bool w3 = false, w5 = false;
        for (size_t j = i; j > 0 && i - j < 12;) {
            auto const w = code[--j];
            if (arm64decode::isBl(w) || decBrBlr(w)) break;
            auto const one = decMovWImm1(w);
            if (one == 3) w3 = true;
            if (one == 5) w5 = true;
        }
        if (!w3 || !w5) continue;
        auto const target = img.resolveVeneer(bl->target);
        if (!img.isText(target) || img.isPltStub(target)) continue;
        auto const [sz, ins, cnt] = img.getFuncInsns(target);
        for (size_t j = 0; j < cnt; ++j) {
            if ((ins[j] & 0xfffffc00u) == 0x13047c00u) { // asr Wd,Wn,#4
                dirty.insert(target);
                break;
            }
        }
    }
    if (dirty.size() == 1) out.renderChunkCoordinatorSetDirtyVa = *dirty.begin();
}

int32_t coordinatorMapOffset(RuntimeImage const& img, uintptr_t fn, std::set<uintptr_t> const& constructors) {
    auto const [size, p, n] = img.getFuncInsns(fn);
    CoordinatorRegs   regs;
    std::set<int32_t> addresses, loads;
    bool              creates = false;
    for (size_t i = 0; i < n; ++i) {
        auto const w  = p[i];
        auto const bl = decBBl(w, fn + 4 * i);
        auto const br = decBrBlr(w);
        if (bl && bl->isBl && constructors.count(img.resolveVeneer(bl->target))) creates = true;
        if ((bl && bl->isBl) || (br && br->isBlr)) {
            regs.call();
            continue;
        }
        if (auto add = decAddXUimm(w); add && regs.reg[add->rn] == CoordinatorRegs::Self) addresses.insert(add->imm);
        if (auto ld = decLdrXUimm(w); ld && regs.reg[ld->rn] == CoordinatorRegs::Self) loads.insert(ld->off);
        if (auto ld = decLdpXSigned(w); ld && regs.reg[ld->rn] == CoordinatorRegs::Self) loads.insert(ld->off);
        regs.step(w, CoordinatorRegs::Map);
    }
    if (!creates) return -1;
    // Prefer the address passed to a map helper over individual bucket and size loads.
    for (auto const* candidates : {&addresses, &loads}) {
        int32_t off = -1;
        for (auto value : *candidates) {
            if (value < 0x10 || value > 0x80 || value % 8) continue;
            if (off >= 0) return -1;
            off = value;
        }
        if (off >= 0) return off;
    }
    return -1;
}

void resolveRenderChunkCoordinator(ResolveContext& ctx) {
    auto const& img   = ctx.img;
    auto const& slots = ctx.getSlots("RenderChunkCoordinator");
    auto const  it    = ctx.vtables.find("RenderChunkCoordinator");
    uintptr_t   vt    = 0;
    if (it != ctx.vtables.end()) {
        resolveCoordinatorCallbacks(ctx, slots);
        vt = it->second.vtable;
    } else {
        auto const tables = img.resolvePrimaryVtable("22RenderChunkCoordinator");
        if (tables.size() != 1) return;
        resolveCoordinatorCallbacks(ctx, tables[0].slots);
        vt = tables[0].vtable;
    }
    if (!vt) return;
    std::set<uintptr_t> constructors;
    auto                refs = ctx.collectXrefs({vt});
    if (refs.empty()) refs = img.findAdrpAddXrefsBatch({vt})[vt];
    for (auto pc : refs) constructors.insert(img.funcBounds(pc).first);
    constructors.erase(0);
    if (constructors.empty()) return;

    std::set<uintptr_t>                               seen;
    std::set<std::tuple<int32_t, uintptr_t, int32_t>> matches;
    for (bool primary : {true, false}) {
        for (auto name : {"LevelRendererPlayer", "LevelRendererCamera"}) {
            auto const& camera = ctx.getSlots(name);
            for (size_t s = 0; s < camera.size() && s <= 10; ++s) {
                auto const fn = camera[s];
                if ((s == 3) != primary || !img.isText(fn) || !seen.insert(fn).second) continue;
                auto const [size, p, n] = img.getFuncInsns(fn);
                CoordinatorRegs regs;
                for (size_t i = 0; i < n; ++i) {
                    auto const bl = decBBl(p[i], fn + 4 * i);
                    auto const br = decBrBlr(p[i]);
                    if (bl && bl->isBl && regs.reg[0] > 0 && regs.reg[8] == CoordinatorRegs::Sret) {
                        auto const target = img.resolveVeneer(bl->target);
                        if (img.isText(target) && !img.isPltStub(target)) {
                            auto const off = coordinatorMapOffset(img, target, constructors);
                            if (off >= 0) matches.emplace(regs.reg[0], target, off);
                        }
                    }
                    if ((bl && bl->isBl) || (br && br->isBlr)) regs.call();
                    else regs.step(p[i], CoordinatorRegs::Camera);
                }
            }
        }
        if (!matches.empty()) break;
    }
    if (matches.size() == 1) {
        auto& out = ctx.out;
        std::tie(
            out.levelRendererCameraRendererOff,
            out.levelRendererGetRenderChunkCoordinatorVa,
            out.levelRendererCoordinatorMapOff
        ) = *matches.begin();
    }
}

} // namespace

void resolveActorAndCameraAnchors(ResolveContext& ctx) {
    auto&       img                 = ctx.img;
    auto&       out                 = ctx.out;
    auto const& acSlots             = ctx.getSlots("Actor");
    auto const& plSlots             = ctx.getSlots("Player");
    auto const& lpSlots             = ctx.getSlots("LocalPlayer");
    auto const& optSlots            = ctx.getSlots("Options");
    auto const& lrpSlots            = ctx.getSlots("LevelRendererPlayer");
    auto const& lrcSlots            = ctx.getSlots("LevelRendererCamera");
    auto const& lrpMap              = ctx.lrpMap;
    auto const& lrcMap              = ctx.lrcMap;
    auto const& hitsHideHud         = ctx.hitsHideHud;
    auto const& hitsPreRenderUpdate = ctx.hitsPreRenderUpdate;
    auto const& hitsLrcRender       = ctx.hitsLrcRender;
    auto const& extraPreScope       = ctx.extraPreScope;
    auto const& extraRenScope       = ctx.extraRenScope;
    auto const& branchCallerMap     = ctx.branchCallerMap;
    auto const& lrLo                = ctx.lrLo;
    auto const& lrHi                = ctx.lrHi;
    auto const& lrpFovVa            = ctx.lrpFovVa;
    auto const& igpsRenderLevelVa   = ctx.igpsRenderLevelVa;
    auto const& fusedTextHits       = ctx.fusedTextHits;

    // -------------------------------------------------------------------------
    // 5. Camera & Actor Anchors
    // -------------------------------------------------------------------------

    // B1) Actor::getPosition & mStateVectorComponent_off
    {
        std::vector<std::tuple<int, uintptr_t, int32_t>> svcCands;
        for (size_t idx = 0; idx < acSlots.size(); ++idx) {
            uintptr_t const fn = acSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [ins4, cnt4] = img.getInsns(fn, 4u);
            if (cnt4 == 4u && ins4[3] == kInsnRet) {
                auto const d0 = decLdrXUimm(ins4[0]);
                auto const d1 = decLdpS(ins4[1]);
                auto const d2 = decLdrSUimm(ins4[2]);
                if (d0 && d0->rn == 0 && d1 && d1->rt1 == 0 && d1->rt2 == 1 && d1->rn == d0->rt && d1->off == 0 && d2
                    && d2->rt == 2 && d2->rn == d0->rt && d2->off == 8) {
                    svcCands.emplace_back(static_cast<int>(idx), fn, d0->off);
                }
            }
        }
        if (svcCands.size() == 1u) {
            out.actorGetPositionSlot = std::get<0>(svcCands[0]);
            out.actorGetPositionVa   = std::get<1>(svcCands[0]);
            out.actorStateVectorOff  = std::get<2>(svcCands[0]);
        } else {
            ctx.addErr("Actor::getPosition: expected 1 candidate, got " + std::to_string(svcCands.size()));
        }
    }

    // B2) Actor::getYawLeaf, Actor::getInterpolatedRotation, mActorRotationComponent_off
    {
        std::vector<std::tuple<int, uintptr_t, int32_t>> rotCands;
        for (size_t idx = 0; idx < acSlots.size(); ++idx) {
            uintptr_t const fn = acSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [ins3, cnt3] = img.getInsns(fn, 3u);
            if (cnt3 == 3u && ins3[2] == kInsnRet) {
                auto const d0 = decLdrXUimm(ins3[0]);
                auto const d1 = decLdrSUimm(ins3[1]);
                if (d0 && d0->rn == 0 && d1 && d1->rt == 0 && d1->rn == d0->rt && d1->off == 4) {
                    rotCands.emplace_back(static_cast<int>(idx), fn, d0->off);
                }
            }
        }
        if (rotCands.size() == 1u) {
            int32_t const rotOff    = std::get<2>(rotCands[0]);
            out.actorGetYawLeafSlot = std::get<0>(rotCands[0]);
            out.actorGetYawLeafVa   = std::get<1>(rotCands[0]);
            out.actorRotationOff    = rotOff;

            std::vector<std::pair<int, uintptr_t>> girCands;
            for (size_t idx = 0; idx < acSlots.size(); ++idx) {
                uintptr_t const fn = acSlots[idx];
                if (!img.isText(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 36u);
                if (!insns || sz < 0x20u || sz > 0x90u) continue;
                int  rotReg  = -1;
                bool savesS0 = false;
                bool has4    = false;
                bool hasC    = false;
                for (size_t j = 0; j < cnt; ++j) {
                    uint32_t const w = insns[j];
                    if (w == kInsnFmovS8S0) savesS0 = true;
                    if (auto const dl = decLdrXUimm(w); dl && dl->rn == 0 && dl->off == rotOff) {
                        rotReg = dl->rt;
                    } else if (rotReg >= 0) {
                        if (auto const ds = decLdrSUimm(w); ds && ds->rn == rotReg) {
                            if (ds->off == 4) has4 = true;
                            if (ds->off == 0xC) hasC = true;
                        }
                    }
                }
                if (rotReg >= 0 && savesS0 && has4 && hasC) {
                    girCands.emplace_back(static_cast<int>(idx), fn);
                }
            }
            if (girCands.size() == 1u) {
                out.actorGetInterpolatedRotationSlot = girCands[0].first;
                out.actorGetInterpolatedRotationVa   = girCands[0].second;
            } else {
                ctx.addErr(
                    "Actor::getInterpolatedRotation: expected 1 candidate, got " + std::to_string(girCands.size())
                );
            }
        } else {
            ctx.addErr("Actor::mActorRotationComponent: expected 1 candidate, got " + std::to_string(rotCands.size()));
        }
    }

    // B3) Actor::lerpMotion & Actor::teleportTo
    if (out.actorStateVectorOff >= 0) {
        std::vector<std::pair<int, uintptr_t>> lmCands;
        for (size_t idx = 0; idx < acSlots.size(); ++idx) {
            uintptr_t const fn = acSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 8u);
            if (!insns || sz > 0x20u || cnt < 5u || insns[cnt - 1u] != kInsnRet) continue;
            auto const d0 = decLdrXUimm(insns[0]);
            if (d0 && d0->rn == 0 && d0->off == out.actorStateVectorOff) {
                for (size_t j = 1u; j < cnt; ++j) {
                    auto const ds = decStrXUimm(insns[j]);
                    if (ds && ds->rn == d0->rt && ds->off == 0x18) {
                        lmCands.emplace_back(static_cast<int>(idx), fn);
                        break;
                    }
                }
            }
        }
        if (lmCands.size() == 1u) {
            int const lmSlot        = lmCands[0].first;
            out.actorLerpMotionSlot = lmSlot;
            out.actorLerpMotionVa   = lmCands[0].second;
            int const tpSlot        = lmSlot - 1;
            if (tpSlot >= 0 && static_cast<size_t>(tpSlot) < plSlots.size()
                && static_cast<size_t>(tpSlot) < lpSlots.size()) {
                if (acSlots[tpSlot] != plSlots[tpSlot] && plSlots[tpSlot] != lpSlots[tpSlot]) {
                    out.actorTeleportToSlot     = tpSlot;
                    out.actorTeleportToVa       = acSlots[static_cast<size_t>(tpSlot)];
                    out.playerTeleportToVa      = plSlots[static_cast<size_t>(tpSlot)];
                    out.localPlayerTeleportToVa = lpSlots[static_cast<size_t>(tpSlot)];
                }
            }
        } else {
            ctx.addErr("Actor::lerpMotion: expected 1 candidate, got " + std::to_string(lmCands.size()));
        }
    }

    resolveActorEnumeration(ctx, acSlots);
    resolveRenderChunkCoordinator(ctx);

    // B4) LevelRendererPlayer::setupCamera (caller of getFov in renderer cluster)
    if (lrpFovVa != 0 && lrLo > 0 && lrHi > lrLo) {
        auto it = branchCallerMap.find(lrpFovVa);
        if (it != branchCallerMap.end()) {
            std::set<uintptr_t> scCands;
            for (auto const& hit : it->second) {
                if (!hit.isBl) continue;
                uintptr_t const fst = img.funcBounds(hit.pc).first;
                if (fst >= lrLo && fst <= lrHi) {
                    scCands.insert(fst);
                }
            }
            if (scCands.size() == 1u) {
                out.lrpSetupCameraVa = *scCands.begin();
            } else if (scCands.size() > 1u) {
                std::set<uintptr_t> filtered;
                for (uintptr_t cand : scCands) {
                    auto const [fSize, fCode, fCount] = img.getFuncInsns(cand, 0x700);
                    if (hasImm32Insn(fCode, fCount, 0x4f6047c7u)
                        && hasImm32Insn(fCode, fCount, 0x94f91476u)) {
                        filtered.insert(cand);
                    }
                }
                out.lrpSetupCameraVa = filtered.size() == 1u ? *filtered.begin() : 0;
            }
        }
    }

    // B5) LevelRendererPlayer::preRenderUpdate & LevelRendererCamera::render
    {
        auto const preHits = ctx.slotsFromXrefs(ctx.xrefsViaStrOrScope(hitsPreRenderUpdate, extraPreScope), lrpMap);
        if (preHits.size() == 1u) {
            out.lrpPreRenderUpdateSlot = preHits[0];
            out.lrpPreRenderUpdateVa   = lrpSlots[static_cast<size_t>(preHits[0])];
        }
        auto const renHits = ctx.slotsFromXrefs(ctx.xrefsViaStrOrScope(hitsLrcRender, extraRenScope), lrcMap);
        if (renHits.size() == 1u) {
            out.lrcRenderSlot = renHits[0];
            out.lrcRenderVa   = lrcSlots[static_cast<size_t>(renHits[0])];
        }

        // Structural fallback when profiler scope strings are absent or LRC RTTI is missing
        if (out.lrcRenderSlot < 0 && !lrpSlots.empty()) {
            std::vector<std::pair<int, uintptr_t>> bigCands;
            if (!lrcSlots.empty()) {
                for (size_t i = 0; i < lrcSlots.size() && i < lrpSlots.size(); ++i) {
                    uintptr_t const f = lrcSlots[i];
                    if (f == lrpSlots[i] && img.isText(f)) {
                        auto const [st, en] = img.funcBounds(f);
                        if (en > st && (en - st) >= 0x3000u) {
                            bigCands.emplace_back(static_cast<int>(i), f);
                        }
                    }
                }
            } else {
                for (size_t i = 2u; i < lrpSlots.size(); ++i) {
                    uintptr_t const f = lrpSlots[i];
                    if (img.isText(f)) {
                        auto const [st, en] = img.funcBounds(f);
                        if (en > st && (en - st) >= 0x3000u) {
                            bigCands.emplace_back(static_cast<int>(i), f);
                        }
                    }
                }
            }
            if (bigCands.size() == 1u) {
                out.lrcRenderSlot = bigCands[0].first;
                out.lrcRenderVa   = bigCands[0].second;
            } else if (out.lrpPreRenderUpdateSlot >= 0
                       && static_cast<size_t>(out.lrpPreRenderUpdateSlot + 1) < lrpSlots.size()) {
                int const sRen = out.lrpPreRenderUpdateSlot + 1;
                if (img.isText(lrpSlots[static_cast<size_t>(sRen)])) {
                    out.lrcRenderSlot = sRen;
                    out.lrcRenderVa   = lrpSlots[static_cast<size_t>(sRen)];
                }
            }
        }
        if (out.lrpPreRenderUpdateSlot < 0 && out.lrcRenderSlot >= 1) {
            int const sPre = out.lrcRenderSlot - 1;
            if (static_cast<size_t>(sPre) < lrpSlots.size() && img.isText(lrpSlots[static_cast<size_t>(sPre)])) {
                if (lrcSlots.empty() || static_cast<size_t>(sPre) >= lrcSlots.size()
                    || lrpSlots[sPre] != lrcSlots[sPre]) {
                    out.lrpPreRenderUpdateSlot = sPre;
                    out.lrpPreRenderUpdateVa   = lrpSlots[static_cast<size_t>(sPre)];
                }
            }
        }
        if (out.lrpPreRenderUpdateSlot < 0) ctx.addErr("LevelRendererPlayer::preRenderUpdate not resolved");
        if (out.lrcRenderSlot < 0) ctx.addErr("LevelRendererCamera::render not resolved");
    }

    // B6) LevelRendererCamera::mCameraPos & mCameraTargetPos (bit-level ARM64 decoding)
    {
        struct CamPosCand {
            int       slot = -1;
            uintptr_t fn   = 0;
            int32_t   off  = -1;
        };
        std::vector<CamPosCand> cands;
        for (size_t idx = 0; idx < lrpSlots.size(); ++idx) {
            uintptr_t const fn = lrpSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 24u);
            if (!insns || sz < 0x34u || sz > 0x68u) continue;
            bool    hasLdrD0  = false;
            bool    hasLdrS1  = false;
            int32_t camPosOff = -1;
            bool    hasStrD0  = false;
            bool    hasStrS1  = false;
            for (size_t j = 0; j < cnt; ++j) {
                uint32_t const w = insns[j];
                if (auto const dd = decLdrDUimm(w); dd && dd->rt == 0 && dd->rn == 19 && dd->off == 8) {
                    hasLdrD0 = true;
                } else if (auto const ds = decLdrSUimm(w); ds && ds->rt == 1 && ds->rn == 19 && ds->off == 0x10) {
                    hasLdrS1 = true;
                } else if (auto const ad = decAddXUimm(w); ad && ad->rd == 8 && ad->rn == 20 && ad->imm > 0) {
                    camPosOff = ad->imm;
                } else if (auto const sd = decStrDUimm(w); sd && sd->rt == 0 && sd->rn == 8 && sd->off == 0) {
                    hasStrD0 = true;
                } else if (camPosOff >= 0) {
                    if (auto const ss = decStrSUimm(w); ss && ss->rt == 1 && ss->rn == 20 && ss->off == camPosOff + 8) {
                        hasStrS1 = true;
                    }
                }
            }
            if (hasLdrD0 && hasLdrS1 && camPosOff >= 0 && hasStrD0 && hasStrS1) {
                cands.push_back({static_cast<int>(idx), fn, camPosOff});
            }
        }
        if (cands.size() == 1u) {
            out.lrcCameraPosUpdaterSlot = cands[0].slot;
            out.lrcCameraPosUpdaterVa   = cands[0].fn;
            out.lrcCameraPosOff         = cands[0].off;
            out.lrcCameraTargetPosOff   = cands[0].off + 0xC;
        } else {
            ctx.addErr("LevelRendererCamera::mCameraPos: expected 1 candidate, got " + std::to_string(cands.size()));
        }
    }

    // B6b) ParticleSystemEngine::tick. Optional: the byte run sits immediately after a `bl` to a
    // one-instruction `B` stub (steady_clock::now). A miss, or more than one containing function,
    // is a note and leaves the anchor unresolved.
    {
        std::vector<uintptr_t> const& hits = fusedTextHits.particleTickHits;
        std::set<uintptr_t>           fns;
        for (uintptr_t hit : hits) {
            if (hit < img.textRange.start + 4u) continue;
            auto const [prev, pCnt] = img.getInsns(hit - 4u, 1u);
            if (pCnt != 1u) continue;
            auto const bl = decBBl(prev[0], hit - 4u);
            if (!bl || !bl->isBl) continue;
            uintptr_t stub = img.resolveVeneer(bl->target);
            // The now() veneer is adrp/ldr/add/br, sometimes behind one more `b` than resolveVeneer
            // follows. isPltStub only recognises veneers past the last eh_frame start.
            auto [sIns, sCnt] = img.getInsns(stub, 4u);
            if (sCnt >= 1u) {
                if (auto const hop = decBBl(sIns[0], stub); hop && !hop->isBl && img.isText(hop->target)) {
                    stub        = hop->target;
                    auto hopped = img.getInsns(stub, 4u);
                    sIns        = hopped.first;
                    sCnt        = hopped.second;
                }
            }
            auto const tail     = (sCnt >= 4u) ? decBrBlr(sIns[3]) : std::nullopt;
            bool const adrpTail = sCnt >= 4u && (sIns[0] & 0x9F000000u) == 0x90000000u && tail && !tail->isBlr;
            if (img.isPltStub(stub) || adrpTail) {
                uintptr_t const fn = img.funcBounds(hit).first;
                if (img.isText(fn)) fns.insert(fn);
            }
        }
        if (fns.size() == 1u) {
            out.particleEngineTickVa = *fns.begin();
        } else {
            out.notes.push_back(
                "ParticleSystemEngine::tick: expected 1 containing function, got " + std::to_string(fns.size())
            );
        }
    }

    // B6c) SubChunk state getter/setter at +0x18. Optional. The run is the getter, the setter, then
    // the completion check's opening load: `ldr w0,[x0,#0x18]; ret; str w1,[x0,#0x18]; ret;
    // ldr w8,[x0,#0x18]`. A second copy, or none, is a note.
    {
        std::vector<uintptr_t> const& hits = fusedTextHits.subChunkStateHits;
        if (hits.size() == 1u) {
            out.subChunkStateGetVa = hits[0];
            out.subChunkStateSetVa = hits[0] + 8u;
        } else {
            out.notes.push_back(
                "SubChunk state getter/setter: expected 1 byte run, got " + std::to_string(hits.size())
            );
        }
    }

    // B7) LevelRenderer::renderLevel
    if (igpsRenderLevelVa != 0 && lrLo > 0 && lrHi > lrLo) {
        auto const [igSz, igIns, igCnt] = img.getFuncInsns(igpsRenderLevelVa, 1024u);
        (void)igSz;
        size_t    bestSz = 0;
        uintptr_t bestVa = 0;
        for (size_t j = 0; j < igCnt; ++j) {
            auto const br = decBBl(igIns[j], igpsRenderLevelVa + j * 4u);
            if (br && br->isBl && br->target >= lrLo && br->target <= lrHi) {
                auto const [tst, ten] = img.funcBounds(br->target);
                size_t const fsz      = (ten > tst) ? static_cast<size_t>(ten - tst) : 0u;
                if (fsz > bestSz) {
                    bestSz = fsz;
                    bestVa = br->target;
                }
            }
        }
        out.lrRenderLevelVa = bestVa;
    }

    // B8) Options / OptionRegistry::getPlayerViewPerspective & setPlayerViewPerspective
    {
        std::vector<std::pair<int, uintptr_t>> perspCands;
        for (size_t idx = 0; idx < optSlots.size(); ++idx) {
            uintptr_t const fn = optSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 16u);
            if (!insns || sz > 0x60u) continue;
            for (size_t j = 0; j < cnt; ++j) {
                auto const mv = decMovzW(insns[j]);
                if (mv && mv->rd == 1 && mv->imm16 == 3u) {
                    perspCands.emplace_back(static_cast<int>(idx), fn);
                    break;
                }
            }
        }
        if (perspCands.size() == 1u && perspCands[0].first > 0) {
            int const sGet                          = perspCands[0].first;
            out.optionsGetPlayerViewPerspectiveSlot = sGet;
            out.optionsGetPlayerViewPerspectiveVa   = perspCands[0].second;
            out.optionsSetPlayerViewPerspectiveSlot = sGet - 1;
            out.optionsSetPlayerViewPerspectiveVa   = optSlots[static_cast<size_t>(sGet - 1)];
        } else {
            ctx.addErr(
                "Options::PlayerViewPerspective: expected 1 candidate, got " + std::to_string(perspCands.size())
            );
        }
    }

    // B9) Options / OptionRegistry::getHideHud & setHideHud (optional)
    {
        std::set<int32_t> foundHideHudIds;
        for (uintptr_t xpc : ctx.collectXrefs(hitsHideHud)) {
            auto const [sub, scnt] = img.getInsns(xpc, 48u);
            if (!sub || scnt == 0) continue;
            int32_t lastW1 = -1;
            for (size_t j = 0; j < scnt; ++j) {
                uint32_t const w = sub[j];
                if (auto const mz = decMovzW(w); mz && mz->rd == 1 && mz->imm16 >= 0x10u) {
                    lastW1 = static_cast<int32_t>(mz->imm16);
                } else if (decMovWWzr(w) == 1) {
                    lastW1 = -1;
                }
                if (auto const br = decBBl(w, xpc + j * 4u); br && br->isBl && lastW1 >= 0) {
                    auto const [tst, ten] = img.funcBounds(br->target);
                    if (ten > tst && (ten - tst) >= 0x40u) {
                        foundHideHudIds.insert(lastW1);
                        break;
                    }
                }
            }
        }
        if (foundHideHudIds.size() == 1u) {
            out.optIdHideHud = *foundHideHudIds.begin();
            std::vector<std::pair<int, uintptr_t>> hideHudCands;
            for (size_t idx = 0; idx < optSlots.size(); ++idx) {
                uintptr_t const fn = optSlots[idx];
                if (!img.isText(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 16u);
                if (!insns || sz > 0x90u) continue;
                bool         hasId  = false;
                bool         hasGet = false;
                size_t const scanN  = std::min<size_t>(16u, cnt);
                for (size_t j = 0; j < scanN; ++j) {
                    if (auto const mz = decMovzW(insns[j]);
                        mz && mz->rd == 1 && mz->imm16 == static_cast<uint16_t>(out.optIdHideHud)) {
                        hasId = true;
                    }
                    if (auto const dl = decLdrXUimm(insns[j]); dl && dl->off == 0x10) {
                        hasGet = true;
                    }
                }
                if (hasId && hasGet) {
                    hideHudCands.emplace_back(static_cast<int>(idx), fn);
                }
            }
            if (hideHudCands.size() == 1u) {
                int const sGet            = hideHudCands[0].first;
                out.optionsGetHideHudSlot = sGet;
                out.optionsGetHideHudVa   = hideHudCands[0].second;
                if (sGet > 0 && img.isText(optSlots[static_cast<size_t>(sGet - 1)])) {
                    out.optionsSetHideHudSlot = sGet - 1;
                    out.optionsSetHideHudVa   = optSlots[static_cast<size_t>(sGet - 1)];
                }
            } else {
                out.notes.push_back(
                    "Options::getHideHud: expected 1 candidate, got " + std::to_string(hideHudCands.size())
                );
            }
        } else {
            out.notes.push_back(
                "Options::hidehud OptionID: expected 1 id, got " + std::to_string(foundHideHudIds.size())
            );
        }
    }

    // B10) LocalPlayer::localPlayerTurn & applyTurnDelta (optional)
    {
        uintptr_t lpLo = UINTPTR_MAX;
        uintptr_t lpHi = 0;
        for (size_t idx = 0; idx < lpSlots.size(); ++idx) {
            uintptr_t const fn = lpSlots[idx];
            if ((idx >= plSlots.size() || fn != plSlots[idx]) && img.isText(fn)) {
                lpLo = std::min(lpLo, fn);
                lpHi = std::max(lpHi, fn);
            }
        }

        std::vector<std::pair<uintptr_t, uintptr_t>> turnCands;
        if (lpLo <= lpHi && !img.ehStarts.empty()) {
            uintptr_t const scanLo = (lpLo > 0x4000u) ? (lpLo - 0x4000u) : 0u;
            uintptr_t const scanHi = lpHi + 0x4000u;
            auto const      it0    = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), scanLo);
            auto const      it1    = std::upper_bound(img.ehStarts.begin(), img.ehStarts.end(), scanHi);

            for (auto it = it0; it != it1; ++it) {
                uintptr_t const fst = *it;
                uintptr_t const fen = (std::next(it) != img.ehStarts.end()) ? *std::next(it) : (fst + 0x200u);
                if (fen <= fst) continue;
                size_t const sz = static_cast<size_t>(fen - fst);
                if (sz < 0x80u || sz > 0x340u) continue;
                auto const [insns, cnt] = img.getInsns(fst, sz / 4u);
                if (!insns || cnt == 0) continue;

                bool      loadsX1    = false;
                bool      hasFmov1   = false;
                bool      hasFcmp0   = false;
                bool      hasFdiv    = false;
                int       fmulCnt    = 0;
                uintptr_t lastBlInLp = 0;
                for (size_t j = 0; j < cnt; ++j) {
                    uint32_t const w = insns[j];
                    if (j < 18u) {
                        if (auto const dl = decLdrXUimm(w); dl && dl->rn == 1 && dl->off == 0) loadsX1 = true;
                        if (auto const dp = decLdpS(w); dp && dp->rn == 1 && dp->off == 0) loadsX1 = true;
                    }
                    if (isFmovS1_0(w).has_value()) hasFmov1 = true;
                    if (isFcmpSZero(w)) hasFcmp0 = true;
                    if (isFdivS(w)) hasFdiv = true;
                    if (isFmulS(w)) ++fmulCnt;
                    if (auto const br = decBBl(w, fst + j * 4u);
                        br && br->isBl && br->target >= scanLo && br->target <= scanHi) {
                        lastBlInLp = br->target;
                    }
                }
                if (loadsX1 && hasFmov1 && hasFcmp0 && hasFdiv && fmulCnt >= 2 && lastBlInLp != 0) {
                    turnCands.emplace_back(fst, lastBlInLp);
                }
            }
        }
        if (turnCands.size() == 1u) {
            out.lpLocalPlayerTurnVa = turnCands[0].first;
            out.lpApplyTurnDeltaVa  = turnCands[0].second;
        } else {
            out.notes.push_back(
                "LocalPlayer::localPlayerTurn: expected 1 candidate, got " + std::to_string(turnCands.size())
            );
        }
    }
}

void resolveActorWriteCompletionAnchors(ResolveContext& ctx) {
    auto&       img     = ctx.img;
    auto&       out     = ctx.out;
    auto const& acSlots = ctx.getSlots("Actor");

    // B3b) Extract Actor::setPos / Actor::setRot / getPosPrev / getPosDelta from CNH::handle(MovePlayerPacket)
    if (out.cnhHandleMovePlayerVa != 0 && out.actorStateVectorOff >= 0 && out.actorRotationOff >= 0
        && !acSlots.empty()) {
        uintptr_t acMin = UINTPTR_MAX;
        uintptr_t acMax = 0;
        for (uintptr_t fn : acSlots) {
            if (img.isText(fn)) {
                if (fn < acMin) acMin = fn;
                if (fn > acMax) acMax = fn;
            }
        }
        if (acMin <= acMax) {
            uintptr_t const acLo         = (acMin > 0x60000u) ? (acMin - 0x60000u) : 0u;
            uintptr_t const acHi         = acMax + 0x60000u;
            auto const [mSz, mIns, mCnt] = img.getFuncInsns(out.cnhHandleMovePlayerVa, 400u);
            (void)mSz;
            std::vector<uintptr_t> seenBls;
            for (size_t j = 0; j < mCnt; ++j) {
                auto const br = decBBl(mIns[j], out.cnhHandleMovePlayerVa + j * 4u);
                if (br && br->isBl && br->target >= acLo && br->target <= acHi) {
                    if (std::find(seenBls.begin(), seenBls.end(), br->target) == seenBls.end()) {
                        seenBls.push_back(br->target);
                    }
                }
            }
            for (uintptr_t tgt : seenBls) {
                auto const [tsz, tins, tcnt] = img.getFuncInsns(tgt, 8u);
                if (!tins || tsz > 0x18u || tcnt < 2u) continue;
                auto const d0 = decLdrXUimm(tins[0]);
                if (d0 && d0->rn == 0 && d0->off == out.actorRotationOff && out.actorSetRotVa == 0) {
                    out.actorSetRotVa = tgt;
                } else if (d0 && d0->rn == 0 && d0->off == out.actorStateVectorOff && tcnt == 3u
                           && tins[2] == kInsnRet) {
                    auto const da = decAddXUimm(tins[1]);
                    if (da && da->imm == 0xC && out.actorGetPosPrevVa == 0) {
                        out.actorGetPosPrevVa = tgt;
                    } else if (da && da->imm == 0x18 && out.actorGetPosDeltaVa == 0) {
                        out.actorGetPosDeltaVa = tgt;
                    }
                } else if (tsz == 8u && tcnt >= 2u && out.actorSetPosVa == 0) {
                    auto const da = decAddXUimm(tins[0]);
                    auto const b2 = decBBl(tins[1], tgt + 4u);
                    if (da && da->rd == 0 && da->rn == 0 && da->imm == 8 && b2 && !b2->isBl) {
                        out.actorSetPosVa     = tgt;
                        out.actorSetPosImplVa = b2->target;
                    }
                }
            }
        }
    }
}

namespace {

using Addresses = ResolveContext::Addresses;

uintptr_t renderCall(RuntimeImage const& img, uintptr_t fn, uint32_t const* p, size_t i) {
    auto const b = decBBl(p[i], fn + 4 * i);
    if (!b || !b->isBl) return 0;
    auto const target = img.resolveVeneer(b->target);
    return img.isText(target) && !img.isPltStub(target) ? target : 0;
}

int32_t pointerGetter(RuntimeImage const& img, uintptr_t fn) {
    auto const [p, n] = img.getInsns(fn, 2);
    if (n != 2 || p[1] != kInsnRet) return -1;
    auto const ld = decLdrXUimm(p[0]);
    return ld && !ld->rn && !ld->rt ? ld->off : -1;
}

std::set<uintptr_t> renderCallees(RuntimeImage const& img, uintptr_t fn) {
    std::set<uintptr_t> result;
    auto const [size, p, n] = img.getFuncInsns(fn, 4096);
    for (size_t i = 0; i < n; ++i) {
        if (auto target = renderCall(img, fn, p, i)) result.insert(target);
    }
    return result;
}

void collectHandRenderers(ResolveContext const& ctx, uintptr_t fn, std::set<uintptr_t>& methods,
                          std::set<uintptr_t>& preferred) {
    auto const& img = ctx.img;
    if (!ctx.concreteEntry(fn) || img.funcSize(fn) < 0x100) return;
    auto const [size, p, n] = img.getFuncInsns(fn);
    CoordinatorRegs regs;
    for (size_t i = 0; i < n; ++i) {
        auto const ld = decLdrXUimm(p[i]);
        // The renderer can be loaded through a saved context rather than the incoming screen.
        if (ld && !ld->rt && ld->rn >= 19 && ld->rn <= 28 && ld->off == 0xb0) {
            regs.reg[0] = ld->off;
        } else if (ld && regs.reg[ld->rn] == CoordinatorRegs::Self && ld->off >= 0x60 && ld->off <= 0x180) {
            regs.reg[ld->rt] = ld->off;
        } else if (arm64decode::isBl(p[i]) || decBrBlr(p[i])) {
            if (regs.reg[0] > 0) {
                auto const target = renderCall(img, fn, p, i);
                if (ctx.concreteEntry(target)) {
                    if (regs.reg[0] == 0xb0) preferred.insert(target);
                    else if (img.funcSize(target) >= 0x300) methods.insert(target);
                }
            }
            regs.call();
        } else regs.step(p[i], CoordinatorRegs::Map);
    }
}

void resolveHands(ResolveContext& ctx, Addresses const& slots, Addresses const& render, Addresses const& workaround) {
    auto& out = ctx.out;
    auto const& img = ctx.img;
    std::set<uintptr_t> screens, levels;
    for (auto pc : render) {
        auto const fn = img.funcBounds(pc).first;
        if (ctx.concreteEntry(fn) && std::find(slots.begin(), slots.end(), fn) != slots.end()) screens.insert(fn);
    }
    if (screens.size() == 1) out.inGamePlayScreenRenderVa = *screens.begin();
    auto calls = renderCallees(img, out.inGamePlayScreenRenderVa);
    // _renderLevel is virtual on builds that retain the screen interface dispatch.
    auto const [renderSize, code, count] = img.getFuncInsns(out.inGamePlayScreenRenderVa, 4096);
    for (size_t i = 0; i < count; ++i) {
        auto const slot = virtualSlot(code, i);
        if (slot >= 0 && size_t(slot) < slots.size()) calls.insert(slots[slot]);
    }
    for (auto pc : workaround) {
        auto const fn = img.funcBounds(pc).first;
        if (ctx.concreteEntry(fn) && (!out.inGamePlayScreenRenderVa || calls.count(fn))) levels.insert(fn);
    }
    if (levels.empty() && ctx.concreteEntry(ctx.igpsRenderLevelVa)
        && (!out.inGamePlayScreenRenderVa || calls.count(ctx.igpsRenderLevelVa))) levels.insert(ctx.igpsRenderLevelVa);
    auto const scanHandGuard = [&](uintptr_t candFn, size_t i, uint32_t const* p, size_t n, size_t size,
                                   auto&& onMatch) {
        auto const w = p[i];
        auto const tb = decTbzBit0W(w, candFn + i * 4, false);
        if (!tb || tb->reg || !i || !arm64decode::isBl(p[i - 1])) return;
        auto const skip = tb->target;
        if (skip <= candFn + i * 4 || skip > candFn + size || skip - (candFn + i * 4) > 0x80) return;
        auto const guard = renderCall(img, candFn, p, i - 1);
        if (!guard) return;
        auto const end = std::min(n, size_t((skip - candFn) / 4));
        for (size_t j = i + 1; j < end; ++j) {
            auto const wrapper = renderCall(img, candFn, p, j);
            if (!wrapper) continue;
            std::set<uintptr_t> methods, preferred;
            collectHandRenderers(ctx, wrapper, methods, preferred);
            if (!methods.empty() || !preferred.empty()) onMatch(guard, wrapper, methods, preferred);
        }
    };
    if (levels.empty() && !slots.empty()) {
        for (auto slotFn : slots) {
            if (!ctx.concreteEntry(slotFn) || img.funcSize(slotFn) < 0x400) continue;
            if (out.inGamePlayScreenRenderVa && !calls.count(slotFn)) continue;
            auto const [size, p, n] = img.getFuncInsns(slotFn, 4096);
            bool found = false;
            for (size_t i = 1; i < n && !found; ++i) {
                scanHandGuard(slotFn, i, p, n, size, [&](uintptr_t, uintptr_t, auto const&, auto const& preferred) {
                    if (!preferred.empty()) found = true;
                });
            }
            if (found) levels.insert(slotFn);
        }
    }
    if (levels.size() != 1) return;
    auto const fn = *levels.begin();
    out.inGamePlayScreenRenderLevelVa = fn;
    auto const [size, p, n] = img.getFuncInsns(fn, 4096);
    std::set<std::tuple<uintptr_t, uintptr_t, uintptr_t>> hands, preferredHands, guardedHands;
    for (auto pc : workaround) {
        if (pc < fn || (pc - fn) / 4 >= n) continue;
        size_t const ref = (pc - fn) / 4;
        for (size_t i = ref; i && ref - i < 200;) {
            auto const w = p[--i];
            auto const tb = decTbzBit0W(w, fn + i * 4, false);
            if ((!tb || tb->reg) && (w & 0xff00001fu) != 0x34000000u) continue; // cbz w0
            auto const skip = tb ? tb->target : fn + i * 4 + signExt((w >> 5) & 0x7ffffu, 19) * 4;
            if (skip <= fn + i * 4 || skip > fn + size) continue;
            uintptr_t guard = 0;
            for (size_t j = i; j && i - j < 4;) {
                guard = renderCall(img, fn, p, --j);
                if (guard || decBrBlr(p[j])) break;
            }
            if (!guard) continue;
            auto const end = std::min({n, ref + 41, size_t((skip - fn) / 4)});
            for (size_t j = i + 1; j < end; ++j) {
                auto const wrapper = renderCall(img, fn, p, j);
                if (!wrapper) continue;
                std::set<uintptr_t> methods, preferred;
                collectHandRenderers(ctx, wrapper, methods, preferred);
                for (auto method : methods) hands.emplace(guard, wrapper, method);
                for (auto method : preferred) {
                    preferredHands.emplace(guard, wrapper, method);
                    // Prefer the immediate predicate and short block over an enclosing guard.
                    if (tb && i && arm64decode::isBl(p[i - 1]) && skip <= pc && skip - (fn + i * 4) <= 0x80)
                        guardedHands.emplace(guard, wrapper, method);
                }
            }
        }
    }
    if (hands.empty() && preferredHands.empty() && guardedHands.empty()) {
        for (size_t i = 1; i < n; ++i) {
            scanHandGuard(fn, i, p, n, size,
                          [&](uintptr_t guard, uintptr_t wrapper, auto const& methods, auto const& preferred) {
                              for (auto method : methods) hands.emplace(guard, wrapper, method);
                              for (auto method : preferred) {
                                  preferredHands.emplace(guard, wrapper, method);
                                  guardedHands.emplace(guard, wrapper, method);
                              }
                          });
        }
    }
    if (!guardedHands.empty()) hands = std::move(guardedHands);
    else if (!preferredHands.empty()) hands = std::move(preferredHands);
    // Several methods can share the same +0xb0 receiver and screen predicate.
    std::set<std::pair<uintptr_t, uintptr_t>> pairs;
    std::pair<size_t, uintptr_t> largest{};
    for (auto const& [guard, wrapper, method] : hands) {
        pairs.emplace(guard, wrapper);
        largest = std::max(largest, std::pair{img.funcSize(method), method});
    }
    if (pairs.size() > 1) {
        // Exclude small accessors only when disambiguating competing screen paths.
        pairs.clear();
        for (auto const& [guard, wrapper, method] : hands)
            if (img.funcSize(method) >= 0x300) pairs.emplace(guard, wrapper);
    }
    if (pairs.size() != 1) return;
    std::tie(out.inGamePlayScreenShouldRenderItemInHandVa, out.inGamePlayScreenRenderItemInHandVa) = *pairs.begin();
    out.itemInHandRendererRenderVa = largest.second;
}

struct LrpStoreInfo {
    uint8_t rn      = 0;
    int32_t off     = 0;
    int32_t size    = 0;
    bool    isFloat = false;
    uint8_t rt      = 0;
    bool    isPair{false};
};

std::optional<LrpStoreInfo> decLrpStore(uint32_t w) noexcept {
    uint8_t const rt = static_cast<uint8_t>(w & 0x1Fu);
    if (auto st = decStrSUimm(w)) return LrpStoreInfo{st->rn, st->off, 4, true, rt};
    if (auto st = decStrDUimm(w)) return LrpStoreInfo{st->rn, st->off, 8, true, rt};
    if (auto st = decStrQUimm(w)) return LrpStoreInfo{st->rn, st->off, 16, true, rt};
    if (auto st = decSturQ(w)) return LrpStoreInfo{st->rn, st->off, 16, true, rt};
    if ((w & 0xFFC00000u) == 0x2D000000u) { // stp s1, s2, [xn, #imm]
        return LrpStoreInfo{static_cast<uint8_t>((w >> 5) & 0x1Fu),
                            static_cast<int32_t>(signExt((w >> 15) & 0x7Fu, 7) * 4), 8, true, rt, true};
    }
    if ((w & 0xFFC00000u) == 0x6D000000u) { // stp d1, d2, [xn, #imm]
        return LrpStoreInfo{static_cast<uint8_t>((w >> 5) & 0x1Fu),
                            static_cast<int32_t>(signExt((w >> 15) & 0x7Fu, 7) * 8), 16, true, rt, true};
    }
    if ((w & 0xFFC00000u) == 0xAD000000u) { // stp q1, q2, [xn, #imm]
        return LrpStoreInfo{static_cast<uint8_t>((w >> 5) & 0x1Fu),
                            static_cast<int32_t>(signExt((w >> 15) & 0x7Fu, 7) * 16), 32, true, rt, true};
    }
    if ((w & 0xFFE00C00u) == 0xBC000000u) { // stur s, [xn, #simm9]
        return LrpStoreInfo{static_cast<uint8_t>((w >> 5) & 0x1Fu),
                            static_cast<int32_t>(signExt((w >> 12) & 0x1FFu, 9)), 4, true, rt};
    }
    if ((w & 0xFFE00C00u) == 0xFC000000u) { // stur d, [xn, #simm9]
        return LrpStoreInfo{static_cast<uint8_t>((w >> 5) & 0x1Fu),
                            static_cast<int32_t>(signExt((w >> 12) & 0x1FFu, 9)), 8, true, rt};
    }
    if (auto st = decStrWUimm(w)) return LrpStoreInfo{st->rn, st->off, 4, false, rt};
    if (auto st = decStrXUimm(w)) return LrpStoreInfo{st->rn, st->off, 8, false, rt};
    if (auto st = decStpWSigned(w)) return LrpStoreInfo{st->rn, st->off, 8, false, rt, true};
    if (auto st = decStpXSigned(w)) return LrpStoreInfo{st->rn, st->off, 16, false, rt, true};
    return std::nullopt;
}

std::optional<LrpStoreInfo> decLrpStoreWithImm(uint32_t w, std::array<int32_t, 32> const& immRegs) noexcept {
    if (auto st = decLrpStore(w)) return st;
    uint8_t const rt = static_cast<uint8_t>(w & 0x1Fu);
    uint8_t const rn = static_cast<uint8_t>((w >> 5) & 0x1Fu);
    uint8_t const rm = static_cast<uint8_t>((w >> 16) & 0x1Fu);
    if (rm >= 31u || immRegs[rm] < 0) return std::nullopt;
    if ((w & 0xFFE0FC00u) == 0xFC206800u) return LrpStoreInfo{rn, immRegs[rm], 8, true, rt}; // str dRt, [xRn, xRm]
    if ((w & 0xFFE0FC00u) == 0xBC206800u) return LrpStoreInfo{rn, immRegs[rm], 4, true, rt}; // str sRt, [xRn, xRm]
    return std::nullopt;
}

bool isFaddInsn(uint32_t w) noexcept {
    // scalar fadd s, s, s | vector fadd v.2s/v.4s
    return (w & 0xFFE0FC00u) == 0x1E202800u || (w & 0xBFE0FC00u) == 0x0E20D400u;
}

void resolveLrpCameraStateOffsets(RuntimeImage const& img, AndroidGameAnchors& out) {
    if (!out.lrpSetupCameraVa) return;
    auto const [size, code, count] = img.getFuncInsns(out.lrpSetupCameraVa, 0x700);
    if (!code || count == 0) return;

    // Identify saved `this` (LevelRendererPlayer*) register in prologue.
    uint8_t      lrpReg      = 32u;
    size_t const prologueEnd = std::min(count, size_t{24u});
    for (size_t i = 0; i < prologueEnd; ++i) {
        if (arm64decode::isBl(code[i]) || decBrBlr(code[i]) || code[i] == kInsnRet) break;
        if (auto mv = decMovXReg(code[i]); mv && mv->src == 0u && mv->dst >= 19u && mv->dst <= 28u) {
            lrpReg = mv->dst;
            break;
        }
    }
    if (lrpReg >= 31u) return;

    // Build per-instruction base offset and immediate constant snapshots relative to lrpReg.
    std::vector<std::array<int32_t, 32>> baseAt(count);
    std::vector<std::array<int32_t, 32>> immAt(count);
    std::array<int32_t, 32>              curBase;
    std::array<int32_t, 32>              curImm;
    curBase.fill(-1);
    curImm.fill(-1);
    curBase[lrpReg] = 0;

    auto invalidateReg = [&](uint8_t r) {
        if (r < 31u && r != lrpReg) {
            curBase[r] = -1;
            curImm[r]  = -1;
        }
    };

    std::set<int32_t> writtenAllSlots;   // includes integer/zero stores covering float slots
    std::set<int32_t> writtenSingleF32;  // exact 4-byte float stores (str s / stur s)

    for (size_t i = 0; i < count; ++i) {
        uint32_t const w = code[i];
        baseAt[i]        = curBase;
        immAt[i]         = curImm;

        if (auto st = decLrpStoreWithImm(w, curImm)) {
            int32_t const base = (st->rn < 32u) ? curBase[st->rn] : -1;
            if (base >= 0) {
                int32_t const effOff = base + st->off;
                if (effOff >= 0 && effOff <= 0x2000 && (effOff % 4) == 0) {
                    for (int32_t d = 0; d < st->size; d += 4) {
                        writtenAllSlots.insert(effOff + d);
                    }
                    if (st->isFloat && st->size == 4) writtenSingleF32.insert(effOff);
                }
            }
            continue;
        }

        if (arm64decode::isBl(w) || decBrBlr(w)) {
            for (uint8_t r = 0; r < 19u; ++r) invalidateReg(r);
            continue;
        }
        if (auto add = decAddXUimm(w)) {
            if (add->rd < 31u && add->rd != lrpReg) {
                curBase[add->rd] = (add->rn < 31u && curBase[add->rn] >= 0) ? (curBase[add->rn] + add->imm) : -1;
                curImm[add->rd]  = -1;
            }
            continue;
        }
        if (auto mv = decMovXReg(w)) {
            if (mv->dst < 31u && mv->dst != lrpReg) {
                curBase[mv->dst] = (mv->src < 31u) ? curBase[mv->src] : -1;
                curImm[mv->dst]  = (mv->src < 31u) ? curImm[mv->src] : -1;
            }
            continue;
        }
        if ((w & 0xFFE00000u) == 0x52800000u || (w & 0xFFE00000u) == 0xD2800000u) {
            uint8_t const rd = static_cast<uint8_t>(w & 0x1Fu);
            invalidateReg(rd);
            if (rd < 31u && rd != lrpReg) curImm[rd] = static_cast<int32_t>((w >> 5) & 0xFFFFu);
            continue;
        }
        if ((w & 0x7FE00000u) == 0x72A00000u || (w & 0x7FE00000u) == 0x52A00000u) {
            invalidateReg(static_cast<uint8_t>(w & 0x1Fu));
            continue;
        }
        if (auto ld = decLdrXUimm(w)) {
            invalidateReg(ld->rt);
        } else if (auto ldw = decLdrWUimm(w)) {
            invalidateReg(ldw->rt);
        } else if (auto ldb = decLdrbUimm(w)) {
            invalidateReg(ldb->rt);
        } else if (auto ldp = decLdpXSigned(w)) {
            invalidateReg(ldp->rt1);
            invalidateReg(ldp->rt2);
        } else if (auto adrp = decAdrp(w, out.lrpSetupCameraVa + i * 4u)) {
            invalidateReg(adrp->rd);
        } else if (auto mz = decMovzW(w)) {
            invalidateReg(mz->rd);
        }
    }

    auto findImm32Idx = [&](uint32_t imm, size_t start = 0) -> std::optional<size_t> {
        uint16_t const lo = static_cast<uint16_t>(imm & 0xFFFFu);
        uint32_t const hi = (imm >> 16) & 0xFFFFu;
        for (size_t i = start; i < count; ++i) {
            uint32_t const w = code[i];
            if (auto const mz = decMovzW(w); mz && mz->imm16 == lo) {
                uint32_t const movkHi = 0x72A00000u | (hi << 5) | mz->rd;
                for (size_t j = i + 1; j < std::min(count, i + 8u); ++j) {
                    if (arm64decode::isBl(code[j]) || decBrBlr(code[j])) break;
                    if (code[j] == movkHi) return i;
                }
            }
            if ((w & 0xFFE00000u) == 0x52A00000u && ((w >> 5) & 0xFFFFu) == hi) {
                uint8_t const  rd     = static_cast<uint8_t>(w & 0x1Fu);
                uint32_t const movkLo = 0x72800000u | (static_cast<uint32_t>(lo) << 5) | rd;
                for (size_t j = i + 1; j < std::min(count, i + 8u); ++j) {
                    if (arm64decode::isBl(code[j]) || decBrBlr(code[j])) break;
                    if (code[j] == movkLo) return i;
                }
            }
        }
        return std::nullopt;
    };

    // 1. lrpCameraPosOff & lrpCameraTargetPosOff around CameraLiquidOffsetComponent (0x94f91476).
    if (auto liquidIdx = findImm32Idx(0x94f91476u)) {
        std::set<int32_t> camPosCandidates;
        for (size_t i = 0; i < *liquidIdx; ++i) {
            if (auto add = decAddXUimm(code[i]); add && add->rn == lrpReg && add->imm >= 0x500 && add->imm <= 0x800) {
                camPosCandidates.insert(add->imm);
            }
        }
        size_t const backStart = (*liquidIdx > 32u) ? (*liquidIdx - 32u) : 0u;
        for (size_t i = *liquidIdx; i-- > backStart;) {
            if (auto st = decLrpStoreWithImm(code[i], immAt[i]); st && st->isFloat && st->rn < 32u && baseAt[i][st->rn] >= 0) {
                int32_t const eff = baseAt[i][st->rn] + st->off;
                if (eff >= 0x500 && eff <= 0x800 && (st->size == 8) && writtenSingleF32.count(eff + 8)) {
                    camPosCandidates.insert(eff);
                }
            }
        }

        std::set<int32_t> verifiedCamPos;
        size_t const      fwdEnd = std::min(count, *liquidIdx + 128u);
        for (int32_t cand : camPosCandidates) {
            if (out.lrcCameraPosOff >= 0 && cand != out.lrcCameraPosOff) continue;
            int32_t const targetYOff = cand + 0x0c + 4;
            bool          sawLoad    = false;
            bool          sawAdd     = false;
            bool          sawStore   = false;
            for (size_t i = *liquidIdx; i < fwdEnd; ++i) {
                if (auto ld = decLdrSUimm(code[i]); ld && ld->rn < 32u && baseAt[i][ld->rn] >= 0
                    && baseAt[i][ld->rn] + ld->off == targetYOff) {
                    sawLoad = true;
                } else if (sawLoad && isFaddInsn(code[i])) {
                    sawAdd = true;
                } else if (sawAdd) {
                    if (auto st = decStrSUimm(code[i]); st && st->rn < 32u && baseAt[i][st->rn] >= 0
                        && baseAt[i][st->rn] + st->off == targetYOff) {
                        sawStore = true;
                        break;
                    }
                }
            }
            if (sawLoad && sawAdd && sawStore) verifiedCamPos.insert(cand);
        }

        if (verifiedCamPos.size() == 1) {
            out.lrpCameraPosOff       = *verifiedCamPos.begin();
            out.lrpCameraTargetPosOff = out.lrpCameraPosOff + 0x0c;
        }
    }

    // 2. lrpNegCameraTargetPosOff: vector fneg can precede the matching store by two matrix copies.
    //    Verify the companion .z store at negOff + 8 and aspectRatio store at negOff - 4.
    {
        std::set<int32_t> negCandidates;
        for (size_t i = 0; i < count; ++i) {
            bool const isVecFneg = (code[i] & 0xFFFFFC00u) == 0x2EA0F800u || (code[i] & 0xFFFFFC00u) == 0x6EA0F800u;
            bool const isScalarFneg = (code[i] & 0xFFFFFC00u) == 0x1E214000u;
            if (!isVecFneg && !isScalarFneg) continue;
            uint8_t const vd           = static_cast<uint8_t>(code[i] & 0x1Fu);
            size_t const  winEnd       = std::min(count, i + (isVecFneg ? 128u : 32u));
            int32_t const expectedSize = isVecFneg ? 8 : 4;
            for (size_t j = i + 1; j < winEnd; ++j) {
                if (arm64decode::isBl(code[j]) || decBrBlr(code[j])) break;
                auto const st = decLrpStoreWithImm(code[j], immAt[j]);
                if (!st || !st->isFloat || st->isPair || st->rt != vd || st->size != expectedSize
                    || st->rn >= 32u || baseAt[j][st->rn] < 0) {
                    continue;
                }
                int32_t const negOff = baseAt[j][st->rn] + st->off;
                if (negOff < 0xC00 || negOff > 0x1600 || (negOff % 4) != 0) continue;
                if (writtenAllSlots.count(negOff + 8) && writtenAllSlots.count(negOff - 4)) {
                    negCandidates.insert(negOff);
                }
            }
        }
        if (negCandidates.size() == 1) {
            out.lrpNegCameraTargetPosOff = *negCandidates.begin();
        }
    }

    auto hasContiguousRun = [&](std::set<int32_t> const& slots, int32_t startOff, int32_t byteLen) {
        for (int32_t d = 0; d < byteLen; d += 4) {
            if (!slots.count(startOff + d)) return false;
        }
        return true;
    };

    // 3. lrpViewMatrixOff: unique pair of back-to-back 0x40-byte matrix stores in [0xc00, 0x1200].
    {
        std::set<int32_t> vmCandidates;
        for (int32_t off = 0xC00; off <= 0x1200; off += 4) {
            if (hasContiguousRun(writtenAllSlots, off, 0x40)
                && hasContiguousRun(writtenAllSlots, off + 0x40, 0x40)) {
                vmCandidates.insert(off);
            }
        }
        if (vmCandidates.size() == 1) {
            out.lrpViewMatrixOff = *vmCandidates.begin();
        }
    }

    // 4. lrpCameraForwardOff & lrpCameraUpOff: isolated 6-float (0x18-byte) store run after matrices.
    if (out.lrpViewMatrixOff >= 0) {
        std::set<int32_t> fwdCandidates;
        for (int32_t off = out.lrpViewMatrixOff + 0x80; off <= 0x1400; off += 4) {
            if (hasContiguousRun(writtenAllSlots, off, 0x18) && !writtenAllSlots.count(off - 4)
                && !writtenAllSlots.count(off + 0x18)) {
                fwdCandidates.insert(off);
            }
        }
        if (fwdCandidates.size() == 1) {
            out.lrpCameraForwardOff = *fwdCandidates.begin();
            out.lrpCameraUpOff      = out.lrpCameraForwardOff + 0x0c;
        }
    }
}

void resolveCameraRoll(ResolveContext& ctx) {
    auto& out = ctx.out;
    auto const& img = ctx.img;
    // A unique screen call site takes precedence over the highest-address getFov caller.
    if (out.inGamePlayScreenRenderVa) {
        auto const fn = out.inGamePlayScreenRenderVa;
        auto const [size, p, n] = img.getFuncInsns(fn, 4096);
        std::set<uintptr_t> setups;
        for (size_t i = 0; i < n; ++i) {
            auto const getter = renderCall(img, fn, p, i);
            if (!getter) continue;
            auto const off = pointerGetter(img, getter);
            if (out.lrLevelRendererPlayerOff >= 0 ? off != out.lrLevelRendererPlayerOff : off < 0x300 || off > 0x600)
                continue;
            bool camera = false;
            for (size_t j = i + 1; j < std::min(n, i + 15); ++j) {
                if (auto ld = decLdrXUimm(p[j]); ld && ld->rt == 1) camera = ld->off == 0x18;
                if (decBrBlr(p[j])) break;
                if (!camera || !arm64decode::isBl(p[j])) continue;
                auto const target = renderCall(img, fn, p, j);
                if (target) setups.insert(target);
                break;
            }
        }
        if (setups.size() == 1) out.lrpSetupCameraVa = *setups.begin();
    }
    constexpr uint32_t kCamAnchorImmA = 0x4f6047c7u;
    constexpr uint32_t kCamAnchorImmB = 0x94f91476u;
    auto isValidSetupCamera = [&](uintptr_t fnVa) -> bool {
        if (!fnVa) return false;
        auto const [sz, body, cnt] = img.getFuncInsns(fnVa, 0x700);
        return body && cnt > 0 && hasImm32Insn(body, cnt, kCamAnchorImmA)
            && hasImm32Insn(body, cnt, kCamAnchorImmB);
    };
    if (!isValidSetupCamera(out.lrpSetupCameraVa)) {
        auto const range = img.textRange;
        if (range.start && range.start < range.end) {
            auto const [code, n] = img.getInsns(range.start, (range.end - range.start) / 4u);
            if (code && n > 0) {
                constexpr uint32_t  kLo   = kCamAnchorImmB & 0xFFFFu;
                constexpr uint32_t  kHi   = (kCamAnchorImmB >> 16) & 0xFFFFu;
                constexpr uint32_t  kMovzLo = 0x52800000u | (kLo << 5);
                constexpr uint32_t  kMovzHi = 0x52A00000u | (kHi << 5);
                std::set<uintptr_t> matches;
                std::set<uintptr_t> seenFns;
                for (size_t i = 0; i < n; ++i) {
                    uint32_t const w = code[i];
                    bool const lowFirst = (w & 0xFFFFFFE0u) == kMovzLo;
                    if (!lowFirst && (w & 0xFFFFFFE0u) != kMovzHi) continue;
                    uint8_t const  rd   = static_cast<uint8_t>(w & 0x1Fu);
                    uint32_t const movk = (lowFirst ? (0x72A00000u | (kHi << 5)) : (0x72800000u | (kLo << 5))) | rd;
                    bool           hit  = false;
                    for (size_t j = i + 1; j < std::min(n, i + 8u); ++j) {
                        if (arm64decode::isBl(code[j]) || decBrBlr(code[j])) break;
                        if (code[j] == movk) {
                            hit = true;
                            break;
                        }
                    }
                    if (!hit) continue;
                    uintptr_t const hitVa          = range.start + i * 4u;
                    auto const [fnVa, fnEnd]       = img.funcBounds(hitVa);
                    if (!fnVa || fnEnd <= fnVa || !seenFns.insert(fnVa).second) continue;
                    size_t const fnSz = fnEnd - fnVa;
                    if (fnSz < 0x300u || fnSz > 0x1200u) continue;
                    auto const [sz, body, cnt] = img.getFuncInsns(fnVa, 0x700u);
                    if (body && cnt > 0 && hasImm32Insn(body, cnt, kCamAnchorImmA)
                        && hasImm32Insn(body, cnt, kCamAnchorImmB)) {
                        matches.insert(fnVa);
                    }
                }
                if (matches.size() == 1) {
                    out.lrpSetupCameraVa = *matches.begin();
                } else if (matches.size() > 1) {
                    std::set<uintptr_t> fullMatches;
                    std::set<uintptr_t> partialMatches;
                    for (uintptr_t cand : matches) {
                        AndroidGameAnchors probe{};
                        probe.lrpSetupCameraVa = cand;
                        probe.lrcCameraPosOff  = out.lrcCameraPosOff;
                        resolveLrpCameraStateOffsets(img, probe);
                        if (probe.hasLrpCameraStateOffsets()) {
                            fullMatches.insert(cand);
                        } else if (probe.lrpViewMatrixOff >= 0 && probe.lrpCameraForwardOff >= 0) {
                            partialMatches.insert(cand);
                        }
                    }
                    if (fullMatches.size() == 1) {
                        out.lrpSetupCameraVa = *fullMatches.begin();
                    } else if (fullMatches.empty() && partialMatches.size() == 1) {
                        out.lrpSetupCameraVa = *partialMatches.begin();
                    }
                }
            }
        }
        if (!isValidSetupCamera(out.lrpSetupCameraVa)) out.lrpSetupCameraVa = 0;
    }
    if (out.lrpSetupCameraVa != 0) {
        resolveLrpCameraStateOffsets(img, out);
        auto const [size, p, n] = img.getFuncInsns(out.lrpSetupCameraVa, 48);
        for (size_t i = 0; i < n; ++i) {
            if (!arm64decode::isBl(p[i])) continue;
            out.matrixStackGetTopVa = renderCall(img, out.lrpSetupCameraVa, p, i);
            break;
        }
    }
    auto const [sz, code, count] = img.getFuncInsns(out.lrcRenderVa, 50);
    for (size_t i = 0; i < count; ++i) {
        auto const ld = decLdrXUimm(code[i]);
        if (!ld || ld->rt || ld->off != 0x18 || ld->rn == 31) continue;
        for (size_t j = i + 1; j < std::min(count, i + 10); ++j) {
            if (decBrBlr(code[j]) || (decMovXReg(code[j]) && !(code[j] & 31u))
                || (decLdrXUimm(code[j]) && !(code[j] & 31u))) break;
            if (!arm64decode::isBl(code[j])) continue;
            out.cameraUpdateVa = renderCall(img, out.lrcRenderVa, code, j);
            if (out.cameraUpdateVa) return;
            break;
        }
    }
}

using AlphaFields = std::pair<int32_t, int32_t>;

bool frameAlphaSetter(RuntimeImage const& img, uintptr_t fn, int32_t alpha) {
    auto const [p, n] = img.getInsns(fn, 3);
    if (n != 3 || p[2] != kInsnRet) return false;
    // add Xd,X0,X1,lsl #2 or add Xd,X0,W1,{uxtb,uxtw} #2
    auto const add = p[0] & 0xffffffe0u;
    if (add != 0x8b010800u && add != 0x8b210800u && add != 0x8b214800u) return false;
    auto const store = decStrSUimm(p[1]);
    return store && !store->rt && store->rn != 31 && store->rn == (p[0] & 31u) && store->off == alpha;
}

std::optional<AlphaFields> frameAlphaFields(RuntimeImage const& img, uintptr_t fn) {
    auto const [size, p, n] = img.getFuncInsns(fn, 12);
    if (!n || size > 0x30) return {};
    auto const idx = decLdrbUimm(p[0]);
    if (!idx || idx->rn || idx->off < 0x40 || idx->off > 0x100) return {};
    bool checked = false;
    int32_t alpha = -1;
    for (size_t i = 1; i < n; ++i) {
        if (p[i] == (0x7100101fu | (uint32_t(idx->rt) << 5))) checked = true; // cmp Widx,#4
        auto const mask = p[i] & 0xfffffc00u;
        if (((p[i] >> 5) & 31u) == idx->rt && (mask == 0x12000400u || mask == 0x12001c00u
            || mask == 0x53001c00u)) checked = true; // and #3/#255 or uxtb
        if ((p[i] & 0xffe0ffe0u) == 0x8b200800u && ((p[i] >> 16) & 31u) == idx->rt) checked = true;
        auto const op = decLdrSUimm(p[i]);
        if (op && !op->rt && op->rn != 31 && op->off >= 0xc0 && op->off <= 0x200) alpha = op->off;
        if (p[i] == kInsnRet) {
            if (checked && alpha >= 0) return AlphaFields{idx->off, alpha};
            break;
        }
    }
    return {};
}

bool overwritesReg(uint32_t w, uint32_t reg);

// A vtable candidate has no known signature. Require independent evidence for both
// the screen receiver and the saved context before interpreting its scalar load.
int32_t scalarFrameAlphaOffset(
    ResolveContext const& ctx,
    uintptr_t             render,
    Addresses const*      slots          = nullptr,
    uintptr_t             requiredCallee = 0
) {
    if (!render) return -1;
    auto const& img = ctx.img;
    if (slots && (!ctx.concreteEntry(render) || (!requiredCallee && img.funcSize(render) < 0x200))) return -1;
    auto const [size, p, n] = img.getFuncInsns(render, slots ? img.funcSize(render) / 4 : 256);
    enum Origin { Unknown, Self, Context };
    std::array<Origin, 32> regs{};
    regs[0] = Self;
    regs[1] = Context;
    auto hasContext = [&](size_t first, size_t end) {
        return std::find(regs.begin() + first, regs.begin() + end, Context) != regs.begin() + end;
    };
    bool prologue = true, largeHelper = false;
    size_t loadIndex = 0;
    int32_t pending = -1;
    int32_t offset = -1;
    for (size_t i = 0; i < n; ++i) {
        auto const w = p[i];
        // tick(float) and similar slots save the incoming s0 before their first call.
        if (slots && prologue && (w & 0xffffffe0u) == 0x1e204000u) return -1; // fmov Sd, s0
        bool const direct = arm64decode::isBl(w);
        if (w == kInsnRet || direct || decBrBlr(w)) {
            prologue = false;
            auto target = slots && direct ? renderCall(img, render, p, i) : 0;
            // x0-x7 carry arguments; x19-x28 preserve the same incoming x1 across calls.
            if (direct && pending >= 0 && i - loadIndex <= 4
                && (!slots
                    || (target && target != render && (requiredCallee || hasContext(0, 8)) && hasContext(19, 29)))) {
                if (offset >= 0 && offset != pending) return -1;
                offset = pending;
            }
            if (slots && !largeHelper && regs[0] == Self && w != kInsnRet) {
                // _renderLevel can be a direct member call or a virtual call on this.
                if (!direct) {
                    auto const slot = virtualSlot(p, i);
                    if (slot >= 0 && size_t(slot) < slots->size()) target = (*slots)[slot];
                }
                largeHelper = requiredCallee
                    ? (target == requiredCallee)
                    : (target && target != render && ctx.concreteEntry(target) && img.funcSize(target) >= 0x400);
            }
            pending = -1;
            std::fill_n(regs.begin(), 19, Unknown);
        } else if (auto mv = decMovXReg(w)) {
            if (mv->dst == 31) continue;
            regs[mv->dst] = regs[mv->src];
        } else if (auto ld = decLdrSUimm(w)) {
            if (ld->rt) continue;
            prologue = false;
            bool const context = regs[ld->rn] == Context;
            pending = context && ld->off > 0 && ld->off < 0x40 && !(ld->off % 4) ? int32_t(ld->off) : -1;
            loadIndex = i;
        } else {
            // Do not carry a scalar argument across a branch or another FP write to v0.
            if ((w & 0x7c000000u) == 0x14000000u || (w & 0x1e00001fu) == 0x1e000000u) pending = -1;
            bool const spRestore = ((w >> 5) & 31u) == 31u
                && ((w & 0x3e400000u) == 0x28400000u || (w & 0x3e400000u) == 0x38400000u);
            for (uint32_t reg = 0; reg < 31; ++reg) {
                if (reg >= 19 && spRestore) continue;
                if (regs[reg] != Unknown && overwritesReg(w, reg)) regs[reg] = Unknown;
            }
        }
    }
    return slots && !largeHelper ? -1 : offset;
}

void resolveFrameAlpha(ResolveContext& ctx, Addresses const& igpsSlots) {
    auto const& img = ctx.img;
    auto& out = ctx.out;
    auto direct = renderCallees(img, out.inGamePlayScreenRenderLevelVa);
    direct.merge(renderCallees(img, out.inGamePlayScreenRenderVa));
    auto candidates = direct;
    for (auto fn : direct) {
        auto const nested = renderCallees(img, fn);
        candidates.insert(nested.begin(), nested.end());
    }
    std::set<std::tuple<uintptr_t, int32_t, int32_t>> getters;
    for (auto fn : candidates) {
        if (auto fields = frameAlphaFields(img, fn)) getters.emplace(fn, fields->first, fields->second);
    }
    if (getters.empty()) {
        int32_t offset = scalarFrameAlphaOffset(ctx, out.inGamePlayScreenRenderVa);
        if (offset < 0) offset = scalarFrameAlphaOffset(ctx, out.inGamePlayScreenRenderLevelVa);
        if (offset < 0 && !out.inGamePlayScreenRenderVa) {
            for (auto fn : igpsSlots) {
                int32_t const off = scalarFrameAlphaOffset(ctx, fn, &igpsSlots, out.inGamePlayScreenRenderLevelVa);
                if (off < 0) continue;
                if (offset >= 0) return; // Two matching slots are ambiguous even if their offsets agree.
                offset = off;
            }
        }
        if (offset >= 0) {
            out.screenContextFrameAlphaOff    = offset;
            out.screenContextFrameAlphaIdxOff = -1;
            out.screenContextGetFrameAlphaVa  = 0;
            out.screenContextSetFrameAlphaVa  = 0;
        }
        return;
    }
    if (getters.size() != 1) return;
    auto const [fn, idx, alpha] = *getters.begin();
    out.screenContextGetFrameAlphaVa = fn;
    out.screenContextFrameAlphaIdxOff = idx;
    out.screenContextFrameAlphaOff = alpha;
    auto it = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), fn);
    while (it != img.ehStarts.begin() && fn - *--it <= 0x40) {
        if (frameAlphaSetter(img, *it, out.screenContextFrameAlphaOff)) {
            out.screenContextSetFrameAlphaVa = *it;
            break;
        }
    }
}

uintptr_t observerHandler(ResolveContext const& ctx, char const* dispKey) {
    auto const& dsl = ctx.getSlots(dispKey);
    auto const idx = static_cast<size_t>(ctx.out.dispatcherHandleSlot);
    if (idx >= dsl.size()) return 0;
    auto const fn = dsl[idx];
    auto const& img = ctx.img;
    auto const& handlers = ctx.getSlots("ClientNetworkHandler");
    // Match ResolveNetwork C4: small BLR slots can be unrelated helper calls.
    if (!img.isText(fn) || img.isPltStub(fn)) return 0;
    auto const [size, p, n] = img.getFuncInsns(fn, 32);
    if (!p) return 0;
    for (size_t i = 0; i < n && p[i] != kInsnRet; ++i) {
        auto const ld = decLdrXUimm(p[i]);
        if (!ld || ld->off <= 0 || ld->off % 8) continue;
        int const slot = ld->off / 8;
        if (size_t(slot) >= handlers.size() || slot >= ctx.out.necSlotCount || !img.isText(handlers[slot])) continue;
        for (size_t j = i + 1; j < std::min(n, i + 5) && p[j] != kInsnRet; ++j) {
            auto const br = decBrBlr(p[j]);
            if (!br) continue;
            if (br->rn == ld->rt && (!br->isBlr || slot >= 20)) return handlers[slot];
            break;
        }
    }
    return 0;
}

// Packet handlers can forward to a helper by BL or a tail branch.
std::set<uintptr_t> observerHelpers(ResolveContext const& ctx, uintptr_t handler) {
    std::set<uintptr_t> helpers;
    auto const [size, p, n] = ctx.img.getFuncInsns(handler);
    for (size_t i = 0; i < n; ++i) {
        auto const b = decBBl(p[i], handler + i * 4);
        if (!b || (b->target >= handler && b->target < handler + size)) continue;
        auto const target = ctx.img.resolveVeneer(b->target);
        if (ctx.concreteEntry(target)) helpers.insert(target);
    }
    return helpers;
}

void resolveObserverSkin(ResolveContext& ctx, Addresses const& refs, uintptr_t handler) {
    auto const& img = ctx.img;
    auto& out = ctx.out;
    auto calls = observerHelpers(ctx, handler);
    auto const direct = calls;
    for (auto helper : direct) calls.merge(observerHelpers(ctx, helper));
    std::set<std::tuple<uintptr_t, uintptr_t, int32_t>> candidates;
    decltype(candidates) nearby;
    for (auto pc : refs) {
        auto const fn = img.funcBounds(pc).first;
        if (!ctx.concreteEntry(fn)) continue;
        auto const [size, p, n] = img.getFuncInsns(fn);
        CoordinatorRegs regs;
        std::set<int32_t> fields;
        for (size_t i = 0; i < n; ++i) {
            if (auto ld = decLdrXUimm(p[i]); ld && regs.reg[ld->rn] == CoordinatorRegs::Self) fields.insert(ld->off);
            if (auto add = decAddXUimm(p[i]); add && regs.reg[add->rn] == CoordinatorRegs::Self) fields.insert(add->imm);
            if (arm64decode::isBl(p[i]) || decBrBlr(p[i])) regs.call();
            else regs.step(p[i], CoordinatorRegs::Map);
        }
        auto const lo = fn > 0x400 ? fn - 0x400 : 0;
        for (auto it = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), lo);
             it != img.ehStarts.end() && *it <= fn + size + 0x400; ++it) {
            auto const off = pointerGetter(img, *it);
            if (off < 0x400 || off > 0x1200 || !fields.count(off)) continue;
            if (*it > fn && *it - fn <= 0x400 && off >= 0x500) candidates.emplace(fn, *it, off);
            else nearby.emplace(fn, *it, off);
        }
    }
    if (candidates.empty()) candidates = std::move(nearby);
    if (candidates.size() > 1)
        std::erase_if(candidates, [&](auto const& candidate) { return !calls.count(std::get<0>(candidate)); });
    if (candidates.empty()) {
        std::set<std::pair<uintptr_t, int32_t>> inlined;
        for (auto pc : refs) {
            auto const fn = img.funcBounds(pc).first;
            if (!ctx.concreteEntry(fn)) continue;
            auto const [size, p, n] = img.getFuncInsns(fn, 48);
            bool sawArgLdp = false;
            int32_t skinOff = -1;
            uint32_t skinReg = 31;
            bool sawSwap = false;
            for (size_t i = 0; i < n; ++i) {
                if (p[i] == kInsnRet) break;
                if (auto ldp = decLdpXSigned(p[i]); ldp && ldp->rn == 1 && ldp->off == 0) sawArgLdp = true;
                if (auto ld = decLdrXUimm(p[i]); ld && ld->rn == 0 && ld->rt < 31 && ld->off >= 0x500 && ld->off <= 0x1200) {
                    skinOff = ld->off;
                    skinReg = ld->rt;
                }
                if (skinReg < 31 && (p[i] & 0xffe00000u) == 0xa9000000u) {
                    uint32_t const rn = (p[i] >> 5) & 31u;
                    uint32_t const imm7 = (p[i] >> 15) & 0x7fu;
                    if (rn == skinReg && imm7 == 0) {
                        sawSwap = true;
                        break;
                    }
                }
            }
            if (sawArgLdp && sawSwap && skinOff >= 0x500) inlined.emplace(fn, skinOff);
        }
        if (inlined.size() == 1) {
            out.playerUpdateSkinVa = inlined.begin()->first;
            out.playerSkinOff = inlined.begin()->second;
            return;
        }
    }
    if (candidates.size() != 1) return;
    auto const [update, getter, off] = *candidates.begin();
    if (!calls.count(update)) {
        std::set<uintptr_t> callers;
        auto const branches = img.findBranchCallersBatch({update});
        if (auto it = branches.find(update); it != branches.end()) {
            for (auto const& hit : it->second) callers.insert(img.funcBounds(hit.pc).first);
        }
        if (callers.empty()) return;
    }
    out.playerUpdateSkinVa = update;
    out.playerGetSkinVa = getter;
    out.playerSkinOff = off;
}

bool readsReg3(uint32_t w) {
    bool const rt = (w & 31u) == 3, rn = ((w >> 5) & 31u) == 3;
    bool const rm = ((w >> 16) & 31u) == 3, second = ((w >> 10) & 31u) == 3;
    if (auto br = decBrBlr(w); br && br->rn == 3) return true;
    if ((w & 0x7c000000u) == 0x34000000u) return rt; // CBZ/CBNZ, TBZ/TBNZ
    if ((w & 0x1c000000u) == 0x10000000u) {
        switch ((w >> 23) & 7u) {
        case 0: case 1: return false; // ADR/ADRP
        case 5: return rt && ((w >> 29) & 3u) == 3; // MOVK preserves other bits
        case 6: return rn || (rt && ((w >> 29) & 3u) == 1); // BFM merges into Rd
        case 7: return rn || rm; // EXTR
        default: return rn;
        }
    }
    if ((w & 0x0e000000u) == 0x0a000000u) {
        if ((w & 0x1fe00800u) == 0x1a400800u || (w & 0x5fe00000u) == 0x5ac00000u)
            return rn; // conditional compare immediate or one-source operation
        return rn || rm || ((w & 0x1f000000u) == 0x1b000000u && second);
    }
    bool const integer = !(w & 0x04000000u), store = !(w & 0x00400000u);
    if ((w & 0x3f200000u) == 0x08000000u) return rn || (store && rt); // single exclusive or ordered
    if ((w & 0xbfa00000u) == 0x88200000u) return rn || (store && (rt || second)); // pair exclusive
    if ((w & 0x3a000000u) == 0x28000000u) return rn || (integer && store && (rt || second));
    if ((w & 0x3a000000u) == 0x38000000u)
        return rn || (integer && !(w & 0x00c00000u) && rt) || ((w & 0x01200c00u) == 0x00200800u && rm);
    return false;
}

bool overwritesReg(uint32_t w, uint32_t reg) {
    bool const rd = (w & 31u) == reg;
    if ((w & 0x3e400000u) == 0x28400000u) return rd || ((w >> 10) & 31u) == reg; // LDP
    if (!rd) return false;
    if ((w & 0x1c000000u) == 0x10000000u) return true;
    if ((w & 0x0e000000u) == 0x0a000000u) return (w & 0x1fe00000u) != 0x1a400000u; // exclude CCMP/CCMN
    if ((w & 0x3f000000u) == 0x18000000u) return (w >> 30) != 3; // literal load, exclude PRFM
    if ((w & 0x3e000000u) != 0x38000000u) return false;
    auto const opc = (w >> 22) & 3u;
    return opc == 1 || (opc >= 2 && (w >> 30) != 3); // integer loads, including sign extension
}

// Require both the integer slot and the ItemStack reference to be consumed as arguments.
bool inventorySetter(RuntimeImage const& img, uintptr_t fn, bool suppliesW3 = false) {
    auto const [size, p, n] = img.getFuncInsns(fn, 48);
    bool slot = false, item = false, incomingW3 = !suppliesW3;
    for (size_t i = 0; i < n; ++i) {
        auto const w = p[i];
        auto const mvW = decMovWReg(w);
        if (incomingW3) {
            if (readsReg3(w)) return false;
            if (overwritesReg(w, 3)) incomingW3 = false;
        }
        if (mvW && mvW->src == 1 && mvW->dst >= 19 && mvW->dst <= 28) slot = true;
        if (auto mv = decMovXReg(p[i]); mv && mv->src == 2 && mv->dst >= 19 && mv->dst <= 28) item = true;
        if (auto ld = decLdrXUimm(p[i]); ld && ld->rn == 2) item = true;
        if ((p[i] & 0xffc003ffu) == 0x7100003fu || (p[i] & 0xffffffe0u) == 0x93407c20u) slot = true;
        if (arm64decode::isBl(p[i]) || decBrBlr(p[i])) return slot && item;
        if (p[i] == kInsnRet) break;
    }
    return false;
}

using Selection = std::tuple<uintptr_t, int32_t, uintptr_t, int32_t, int32_t, int>;

void collectInventory(ResolveContext const& ctx, uintptr_t handler, Addresses const& slots,
                      std::set<Selection>& selections, std::set<Selection>& dispatched, bool requireDirect) {
    auto const& img = ctx.img;
    auto const [size, p, n] = img.getFuncInsns(handler);
    for (size_t i = 0; i < n; ++i) {
        auto const getter = renderCall(img, handler, p, i);
        int32_t supplies = -1;
        if (getter) {
            supplies = pointerGetter(img, getter);
        } else if (auto const ld = decLdrXUimm(p[i]); ld && !ld->rt && ld->off >= 0x300 && ld->off <= 0x900) {
            supplies = ld->off;
        }
        if (supplies < 0x300 || supplies > 0x900) continue;
        for (size_t j = i + 1; j < std::min(n, i + 16); ++j) {
            if (decBrBlr(p[j])) break;
            auto const b = decBBl(p[j], handler + 4 * j);
            if (!b) continue;
            if (!b->isBl && b->target >= handler && b->target < handler + size) continue;
            auto const select = img.resolveVeneer(b->target);
            if (!ctx.concreteEntry(select)) break;
            auto const [sz, code, count] = img.getFuncInsns(select);
            CoordinatorRegs regs;
            std::set<int32_t> stores, loads, written, containers, directContainers;
            std::set<std::pair<int32_t, int>> receivers;
            for (size_t k = 0; k < count; ++k) {
                auto const w = code[k];
                // An early return sets w0/x0 and jumps to the epilogue. The main path still has self in x0.
                if (k + 1 < count && !(w & 31u)
                    && (decMovWReg(w) || decMovXReg(w) || (w & 0x7f800000u) == 0x52800000u
                        || decLdrWUimm(w) || decLdrXUimm(w) || decAddXUimm(w))) {
                    auto const pc = select + 4 * (k + 1);
                    if (auto eb = decBBl(code[k + 1], pc); eb && !eb->isBl && eb->target > pc && eb->target < select + sz) {
                        ++k;
                        continue;
                    }
                }
                if (auto ld = decLdrXUimm(w); ld && regs.reg[ld->rn] == CoordinatorRegs::Self
                    && ld->rt != 31 && ld->off >= 8 && ld->off <= 0x200) {
                    regs.reg[ld->rt] = ld->off;
                    if (ld->off >= 0x60 && ld->off <= 0x180) {
                        containers.insert(ld->off);
                        if (!ld->rn) directContainers.insert(ld->off);
                    }
                    continue;
                }
                if (auto ld = decLdrWUimm(w); ld && regs.reg[ld->rn] == CoordinatorRegs::Self && ld->off <= 0x80)
                    loads.insert(ld->off);
                if (auto st = decStrWUimm(w); st && regs.reg[st->rn] == CoordinatorRegs::Self && st->off <= 0x80) {
                    written.insert(st->off);
                    if (regs.reg[st->rt] == CoordinatorRegs::Source) stores.insert(st->off);
                }
                if (regs.reg[0] > 0 && decBrBlr(w)) {
                    auto const slot = virtualSlot(code, k);
                    if (slot >= 6 && slot <= 12 && size_t(slot) < slots.size() && ctx.concreteEntry(slots[slot]))
                        receivers.emplace(regs.reg[0], slot);
                }
                if (auto mv = decMovWReg(w); mv && regs.reg[mv->src] == CoordinatorRegs::Source)
                    regs.reg[mv->dst] = CoordinatorRegs::Source;
                else if (arm64decode::isBl(w) || decBrBlr(w)) regs.call();
                else regs.step(w, CoordinatorRegs::Map);
            }
            // The incoming x0 supplies the inventory before later loads through saved self
            // access bookkeeping fields. Pair it with the slot copied from w1 and read back.
            auto copied = stores;
            std::erase_if(copied, [&](int32_t off) { return !loads.count(off); });
            if (copied.size() == 1 && directContainers.size() == 1) {
                auto const receiver = *directContainers.begin();
                if (requireDirect || receivers.size() > 1)
                    std::erase_if(receivers, [&](auto const& entry) { return entry.first != receiver; });
                containers = directContainers;
                stores = copied;
            } else if (requireDirect) break;
            // A normalized slot may no longer be a direct copy of w1. Prefer a field both read and written.
            auto selected = stores.empty() ? loads : stores;
            if (selected.size() > 1) {
                std::erase_if(selected, [&](int32_t off) { return !written.count(off) || !loads.count(off); });
            }
            if (selected.size() == 1 && receivers.size() == 1) {
                auto const [receiver, slot] = *receivers.begin();
                dispatched.emplace(getter, supplies, select, *selected.begin(), receiver, slot);
            } else if (selected.size() == 1) {
                // Devirtualized selectSlot also reads bookkeeping pointers after the inventory.
                if (containers.size() > 1)
                    std::erase_if(containers, [](int32_t off) { return off < 0x80 || off > 0xd0; });
                if (containers.size() == 1)
                    selections.emplace(getter, supplies, select, *selected.begin(), *containers.begin(), -1);
            }
            break;
        }
    }
}

void resolveInventory(ResolveContext& ctx, uintptr_t handler, Addresses const& slots) {
    auto const& img = ctx.img;
    auto& out = ctx.out;
    std::set<Selection> selections, dispatched;
    if (handler) {
        collectInventory(ctx, handler, slots, selections, dispatched, false);
        if (selections.empty() && dispatched.empty()) {
            for (auto helper : observerHelpers(ctx, handler))
                collectInventory(ctx, helper, slots, selections, dispatched, true);
        }
    } else {
        // Without a unique dispatcher, require the full getter, slot and receiver signature.
        for (auto fn : ctx.getSlots("ClientNetworkHandler")) {
            if (ctx.concreteEntry(fn)) collectInventory(ctx, fn, slots, selections, dispatched, true);
        }
        selections.merge(dispatched);
    }
    if (handler && !dispatched.empty()) selections = std::move(dispatched);
    if (selections.size() != 1) return;
    std::tie(out.playerGetSuppliesVa, out.playerSuppliesOff, out.playerInventorySelectSlotVa,
             out.playerInventorySelectedOff, out.playerInventoryContainerOff, out.inventoryGetItemSlot) = *selections.begin();
    auto const [sz, code, count] = img.getFuncInsns(out.playerInventorySelectSlotVa);
    std::set<int> getters, setters;
    if (out.inventoryGetItemSlot >= 0) getters.insert(out.inventoryGetItemSlot);
    for (size_t i = 0; out.inventoryGetItemSlot < 0 && i < count; ++i) {
        int const slot = virtualSlot(code, i);
        if (slot < 6 || slot > 12 || size_t(slot) >= slots.size() || !ctx.concreteEntry(slots[slot])) continue;
        // Walk back through the method and vptr loads to the inventory member.
        auto reg = decBrBlr(code[i])->rn;
        int stage = 0;
        for (size_t j = i; j && i - j < 48;) {
            auto const w = code[--j];
            if ((arm64decode::isBl(w) || decBrBlr(w)) && (reg < 19 || reg > 28)) break;
            if (auto mv = decMovXReg(w); mv && mv->dst == reg) reg = mv->src;
            auto const ld = decLdrXUimm(w);
            if (!ld || ld->rt != reg) continue;
            if (stage == 2) {
                if (ld->off == out.playerInventoryContainerOff) getters.insert(slot);
                break;
            }
            if (ld->off != (stage ? 0 : slot * 8)) break;
            ++stage;
            reg = ld->rn;
        }
    }
    // Only a verified forwarding overload may supply forceBalance to a setter that reads w3.
    auto const forwardsWithW3 = [&](int setSlot) {
        if (!ctx.concreteEntry(slots[setSlot - 1])) return false;
        auto const [thunkSize, thunkCode, thunkCount] = img.getFuncInsns(slots[setSlot - 1], 8);
        if (thunkSize > 0x20) return false;
        int vtableReg = -1, targetReg = -1;
        bool defaultArg = false;
        for (size_t i = 0; i < thunkCount; ++i) {
            auto const w = thunkCode[i];
            if (auto br = decBrBlr(w)) return !br->isBlr && br->rn == targetReg && defaultArg;
            if (w == 0x2a1f03e3u || (w & 0xff80001fu) == 0x52800003u || decMovWImm1(w) == 3) {
                defaultArg = true;
                continue;
            }
            auto const ld = decLdrXUimm(w);
            if (!ld || ld->rt < 4 || ld->rt == 31 || targetReg >= 0) return false;
            if (vtableReg < 0 && ld->rn == 0 && ld->off == 0) vtableReg = ld->rt;
            else if (ld->rn == vtableReg && ld->off == setSlot * 8) targetReg = ld->rt;
            else return false;
        }
        return false;
    };
    // With direct calls there is no BLR slot to recover. Check the Inventory ABI pair together.
    if (getters.empty() && slots.size() > 13 && ctx.concreteEntry(slots[8])) {
        auto const [getterSize, body, length] = img.getFuncInsns(slots[8], 128);
        bool reference = false;
        for (size_t i = 0; i < length; ++i) {
            auto const w = body[i];
            if (arm64decode::isBl(w) || decBrBlr(w) || (decLdrWUimm(w) && !(w & 31u))) reference = false;
            if (!(w & 31u) && (decLdrXUimm(w) || decMovXReg(w) || decAddXUimm(w)
                || (w & 0xff200000u) == 0x8b000000u)) reference = true;
            if (w == kInsnRet && reference) {
                for (int setSlot : {13, 14}) {
                    if (size_t(setSlot) >= slots.size() || slots[8] == slots[setSlot]
                        || !ctx.concreteEntry(slots[setSlot])) continue;
                    bool const forwarded = forwardsWithW3(setSlot);
                    if (inventorySetter(img, slots[setSlot], forwarded)) {
                        out.inventoryGetItemSlot = 8;
                        out.inventorySetItemSlot = forwarded ? setSlot - 1 : setSlot;
                        return;
                    }
                }
                break;
            }
        }
    }
    if (getters.size() != 1) return;
    out.inventoryGetItemSlot = *getters.begin();
    for (int slot = std::max(10, out.inventoryGetItemSlot + 1); slot <= 18 && size_t(slot) < slots.size(); ++slot) {
        if (!ctx.concreteEntry(slots[slot])) continue;
        bool const forwarded = forwardsWithW3(slot);
        if (inventorySetter(img, slots[slot], forwarded)) setters.insert(forwarded ? slot - 1 : slot);
    }
    if (setters.size() == 1) out.inventorySetItemSlot = *setters.begin();
}

bool loadsHash(uint32_t const* p, size_t n, size_t i, uint32_t hash) {
    if ((p[i] & 0xffffffe0u) != (0x52800000u | ((hash & 0xffffu) << 5))) return false;
    auto const high = 0x72a00000u | ((hash >> 16) << 5) | (p[i] & 31u);
    for (size_t j = i + 1; j < std::min(n, i + 9); ++j) {
        if (p[j] == high) return true;
        if (arm64decode::isBl(p[j]) || p[j] == kInsnRet) break;
    }
    return false;
}

bool gameTypeGetter(ResolveContext const& ctx, uintptr_t fn) {
    auto const& img = ctx.img;
    auto const [sz, code, count] = img.getFuncInsns(fn, 128);
    if (sz > 0x200) return false;
    bool hash = false;
    for (size_t j = 0; j < count; ++j) {
        if (loadsHash(code, count, j, 0x88d3eddfu)) hash = true;
        if ((code[j] & 0xfffffc1fu) != 0x7100141fu) continue; // cmp wN,#5
        if (hash) return true;
        // An outlined component lookup returns the game type directly in w0.
        if (!j || !arm64decode::isBl(code[j - 1])) continue;
        auto const lookup = renderCall(img, fn, code, j - 1);
        if (!ctx.concreteEntry(lookup)) continue;
        auto const [lookupSize, body, length] = img.getFuncInsns(lookup);
        for (size_t k = 0; k < length; ++k)
            if (loadsHash(body, length, k, 0x88d3eddfu)) return true;
    }
    return false;
}

void collectGameTypes(ResolveContext const& ctx, uintptr_t handler, std::set<std::pair<int, uintptr_t>>& matches,
                      std::set<uintptr_t>& outDirectGetters) {
    auto const& img = ctx.img;
    auto const& player = ctx.getSlots("Player");
    auto const [size, p, n] = img.getFuncInsns(handler);
    std::set<int> setters, directSetters;
    std::set<uintptr_t> directGetters;
    for (size_t i = 0; i < n; ++i) {
        if (arm64decode::isBl(p[i])) {
            auto const target = renderCall(img, handler, p, i);
            if (!ctx.concreteEntry(target)) continue;
            if (gameTypeGetter(ctx, target)) {
                directGetters.insert(target);
                continue;
            }
            // Devirtualized calls identify the slot by its unique implementation.
            if (player.size() <= 2) continue;
            auto const it = std::find(player.begin() + 2, player.end(), target);
            if (it != player.end() && std::find(it + 1, player.end(), target) == player.end())
                directSetters.insert(static_cast<int>(it - player.begin()));
            continue;
        }
        auto const slot = virtualSlot(p, i);
        if (slot < 0 || size_t(slot) >= player.size() || !ctx.concreteEntry(player[slot])) continue;
        // A short forwarding thunk may pass the incoming w1 through unchanged.
        bool gameType = i < 16 && size <= 0x40;
        for (size_t j = i; j && i - j < 16;) {
            auto const w = p[--j];
            if (arm64decode::isBl(w) || decBrBlr(w)) {
                gameType = false;
                break;
            }
            if ((w & 31u) != 1) continue;
            if (decLdrWUimm(w) || decLdrbUimm(w) || decMovWReg(w)) {
                gameType = true;
                break;
            }
            if (decLdrXUimm(w) || decMovXReg(w)) {
                gameType = false;
                break;
            }
        }
        // The packet helper can forward w1 without materializing it near the call.
        // Only allow that fallback for the known Player slot, still requiring the getter signature.
        if (!gameType && slot != 211) continue;
        setters.insert(slot);
    }
    for (int slot : directSetters) {
        setters.insert(slot);
        for (auto getter : directGetters) matches.emplace(slot, getter);
    }
    outDirectGetters.insert(directGetters.begin(), directGetters.end());
    for (int slot : setters) {
        auto const setter = player[slot];
        uintptr_t const radius = slot == 211 ? 0x40000 : 0x2000;
        auto const lo = setter > radius ? setter - radius : 0;
        for (auto it = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), lo);
             it != img.ehStarts.end() && *it <= setter + radius; ++it) {
            if (*it != setter && gameTypeGetter(ctx, *it)) matches.emplace(slot, *it);
        }
    }
}

void resolveGameType(ResolveContext& ctx, uintptr_t handler) {
    std::set<std::pair<int, uintptr_t>> matches;
    std::set<uintptr_t> directGetters;
    collectGameTypes(ctx, handler, matches, directGetters);
    if (matches.empty()) {
        for (auto helper : observerHelpers(ctx, handler)) collectGameTypes(ctx, helper, matches, directGetters);
    }
    if (matches.size() == 1) std::tie(ctx.out.playerSetGameTypeSlot, ctx.out.playerGetGameTypeVa) = *matches.begin();
    else if (matches.empty() && directGetters.size() == 1) ctx.out.playerGetGameTypeVa = *directGetters.begin();

    auto const setterSlot = ctx.out.playerSetGameTypeSlot;
    auto const& player = ctx.getSlots("Player");
    if (setterSlot < 0 || static_cast<size_t>(setterSlot) >= player.size()) return;
    auto const setter = player[setterSlot];
    if ((setter & 3u) || !ctx.concreteEntry(setter)) return;
    auto const [size, p, n] = ctx.img.getFuncInsns(setter);
    if (!p || n < 4 || n > size / sizeof(*p)) return;

    auto const& level = ctx.getSlots("Level");
    size_t const slotLimit = level.empty() ? 512 : level.size();
    // The setter selects the level default when the requested game type is 5.
    for (size_t i = 2; i + 1 < n; ++i) {
        if ((p[i] & 0xfffffc1fu) != 0x7100141fu) continue;
        bool hasSelect = false;
        for (size_t j = i + 1; j < n && j - i <= 3; ++j) {
            if ((p[j] & 0x7fe00c00u) == 0x1a800000u) {
                hasSelect = true;
                break;
            }
        }
        if (!hasSelect) continue;
        for (size_t j = i - 1; j > 0 && i - j <= 8; --j) {
            auto const call = decBrBlr(p[j]);
            if (!call || !call->isBlr || call->rn == 31) continue;
            auto const load = decLdrXUimm(p[j - 1]);
            if (!load || load->rt != call->rn || load->rn != call->rn || load->off % 8 != 0) continue;
            if (static_cast<size_t>(load->off / 8) >= slotLimit) continue;
            ctx.out.levelGetDefaultGameTypeSlot = static_cast<int>(load->off / 8);
            return;
        }
    }
}

constexpr uint32_t componentHash(std::string_view name) {
    uint32_t hash = 2166136261u;
    for (auto c : name) hash = (hash ^ static_cast<uint8_t>(c)) * 16777619u;
    return hash;
}

using ItemLayout = std::tuple<int32_t, int32_t, int32_t, int32_t>;

// Follow storage->payload[page] + index * stride. A vectorized swap alone cannot
// identify the two fields, so also inspect scalar accesses in hash lookup callers.
void collectItemLayout(uint32_t const* p, size_t n, size_t start, std::set<ItemLayout>& layouts) {
    for (size_t i = start; i < n; ++i) {
        auto const payload = decLdrXUimm(p[i]);
        if (!payload || payload->rn == 31 || payload->rt == 31 || payload->off < 0x20 || payload->off > 0x100) continue;
        std::array<int, 32> shifts{};
        std::array<bool, 32> pages{};
        for (size_t j = i + 1; j < std::min(n, i + 24); ++j) {
            auto const w = p[j];
            if (w == kInsnRet || arm64decode::isBl(w) || decBrBlr(w)) break;
            auto const rd = w & 31u, rn = (w >> 5) & 31u, rm = (w >> 16) & 31u;
            if (rd == 31) continue;
            // Register offsets may already be byte offsets (S=0) or scaled indices (S=1).
            if (((w & 0xffe00c00u) == 0xf8600800u) && rn == payload->rt) pages[rd] = true;
            if (auto ld = decLdrXUimm(w); ld && ld->rn == payload->rt) pages[rd] = true;
            if ((w & 0xffc00000u) == 0xd3400000u && ((w >> 10) & 63u) + 1 == ((w >> 16) & 63u))
                shifts[rd] = 64 - int((w >> 16) & 63u); // lsl Xd,Xn,#k
            if ((w & 0xffe00000u) != 0x8b000000u) continue;
            int shift = int((w >> 10) & 63u);
            if (pages[rn] && !shift) shift = shifts[rm];
            else if (pages[rm] && !shift) shift = shifts[rn];
            else if (!pages[rn]) continue;
            if (shift < 4 || shift > 7) continue;
            int const stride = 1 << shift;
            bool item = false;
            int32_t duration = -1;
            for (size_t k = j + 1; k < std::min(n, j + 25); ++k) {
                auto const op = p[k];
                if (op == kInsnRet || decBrBlr(op)) break;
                if (arm64decode::isBl(op) && (rd < 19 || rd > 28)) break;
                auto ptr = decLdrXUimm(op);
                if (!ptr) ptr = decStrXUimm(op);
                if (ptr && ptr->rn == rd && !ptr->off) item = true;
                auto word = decLdrWUimm(op);
                if (!word) word = decStrWUimm(op);
                if (word && word->rn == rd && word->off >= 8 && word->off < stride) duration = word->off;
                if (item && duration >= 0) layouts.emplace(payload->off, stride, 0, duration);
            }
        }
    }
}

void resolveHudTouchControls(ResolveContext& ctx, Addresses const& elementArgs) {
    auto const& img = ctx.img;
    std::set<uintptr_t> callers;
    for (auto arg : elementArgs) {
        // Follow mov w1, #3 to its first call and match isHudElementVisible at the BL target.
        auto const [p, n] = img.getInsns(arg, 9);
        for (size_t i = 1; i < n; ++i) {
            auto const pc = arg + i * 4;
            if (auto br = decBBl(p[i], pc)) {
                if (!br->isBl) break;
                auto const [body, count] = img.getInsns(br->target, 5);
                if (count != 5 || body[0] != 0x8b21c808u || (body[1] & 0xffc003ffu) != 0xb9400108u
                    || body[2] != 0x7100011fu || body[3] != 0x1a9f07e0u || body[4] != kInsnRet)
                    break;
                auto const [fn, end] = img.funcBounds(pc);
                if (fn > arg || end <= pc || callers.count(fn)) break;
                auto const [code, length] = img.getInsns(fn, (end - fn) / 4);
                if (hasImm32Insn(code, length, 0xdeadc0deu)) {
                    callers.insert(fn);
                    break;
                }
                for (size_t j = 0; j < length; ++j) {
                    if (auto call = decBrBlr(code[j]); call && call->isBlr && virtualSlot(code, j) >= 0) {
                        callers.insert(fn);
                        break;
                    }
                }
                break;
            }
            if (p[i] == kInsnRet || decBrBlr(p[i]) || overwritesReg(p[i], 1)) break;
        }
    }
    if (callers.size() == 1) ctx.out.hudTouchControlsVisibleVa = *callers.begin();
    else ctx.out.notes.push_back("HUD touch controls: expected 1 caller, got " + std::to_string(callers.size()));
}

void resolveEntityStatusFlags(ResolveContext& ctx, std::set<uintptr_t> const& targets) {
    constexpr uint32_t kActorDataFlagComponent = 0xc67426f3u;
    constexpr uint32_t kActorDataDirtyFlagsComponent = 0xc131f6a8u;
    auto const& img = ctx.img;
    Addresses getters, setters;
    for (auto fn : targets) {
        // Require a known entry and the entire body: truncation could hide the setter's dirty flag hash.
        if (!std::binary_search(img.ehStarts.begin(), img.ehStarts.end(), fn)) continue;
        auto const [bytes, code, count] = img.getFuncInsns(fn, 512);
        if (count < 4 || bytes != count * 4 || !hasImm32Insn(code, count, kActorDataFlagComponent)) continue;
        auto& matches = hasImm32Insn(code, count, kActorDataDirtyFlagsComponent) ? setters : getters;
        matches.push_back(fn);
    }
    auto& out = ctx.out;
    if (getters.size() == 1) out.entityGetStatusFlagVa = getters.front();
    else out.notes.push_back("Entity getStatusFlag: expected 1 candidate, got " + std::to_string(getters.size()));
    if (setters.size() == 1) out.entitySetStatusFlagVa = setters.front();
    else out.notes.push_back("Entity setStatusFlag: expected 1 candidate, got " + std::to_string(setters.size()));
}

bool matchesAttackAnimBody(uint32_t const* p) {
    // Wraparound correction and interpolation through the leaf's return:
    // ldr s2, [x0, #attackAnim]; ldr s1, [x0, #oAttackAnim]; scvtf s3, wzr;
    // fsub s2, s2, s1; fcmpe s2, s3; b.pl; mov wN, #1; scvtf s3, wN;
    // fadd s2, s2, s3; fmul s0, s2, s0; fadd s0, s1, s0; ret
    return (p[0] & 0xffc003ffu) == 0xbd400002u && (p[1] & 0xffc003ffu) == 0xbd400001u
        && p[2] == 0x1e2203e3u && p[3] == 0x1e213842u && p[4] == 0x1e232050u
        && (p[5] & 0xff00001fu) == 0x54000005u && (p[6] & 0xffffffe0u) == 0x52800020u
        && p[7] == (0x1e220003u | ((p[6] & 31u) << 5)) && p[8] == 0x1e232842u
        && p[9] == 0x1e200840u && p[10] == 0x1e202820u && p[11] == kInsnRet;
}

bool matchesAttackAnimFcselBody(uint32_t const* p) {
    // ldr s1, [x1, #attackAnim]; ldr s2, [x1, #oAttackAnim]; fmov s3, #1.0;
    // fsub s1, s1, s2; fadd s3, s1, s3; fcmp s1, #0.0;
    // fcsel s1, s3, s1, lt; fmadd s0, s1, s0, s2; ret
    return (p[0] & 0xffc003ffu) == 0xbd400021u && (p[1] & 0xffc003ffu) == 0xbd400022u
        && p[2] == 0x1e2e1003u && p[3] == 0x1e223821u && p[4] == 0x1e232823u
        && p[5] == 0x1e202028u && p[6] == 0x1e21bc61u && p[7] == 0x1f000820u
        && p[8] == kInsnRet;
}

bool matchesAttackAnim(uint32_t const* p) {
    // The caller already matched ldrb wN, [x0, #swinging]. Check the two byte tests,
    // then the wraparound correction and interpolation through the leaf's return.
    return (p[1] & 0xff00001fu) == (0x34000000u | (p[0] & 31u)) && (p[2] & 0xffc003e0u) == 0x39400000u
        && p[3] == (0x6b21001fu | ((p[2] & 31u) << 5)) && (p[4] & 0xff00001fu) == 0x54000001u
        && matchesAttackAnimBody(p + 5);
}

void resolveMobSwing(ResolveContext& ctx, Addresses const& getters, Addresses const& bareGetters,
                     Addresses const& ticks, Addresses const& hoistedTicks = {}) {
    auto& out = ctx.out;
    if (getters.empty()) {
        if (bareGetters.size() != 1) {
            out.notes.push_back("Mob getAttackAnim: expected 1 candidate, got 0 (bare fallback: "
                                + std::to_string(bareGetters.size()) + ")");
            return;
        }
        auto const [g, count] = ctx.img.getInsns(bareGetters.front(), 12);
        if (count < 9 || !(matchesAttackAnimFcselBody(g) || (count == 12 && matchesAttackAnimBody(g)))) {
            out.notes.push_back("Mob getAttackAnim: truncated bare body");
            return;
        }
        out.mobAttackAnimOff  = decLdrSUimm(g[0])->off;
        out.mobOAttackAnimOff = decLdrSUimm(g[1])->off;

        std::set<std::pair<int32_t, int32_t>> pairs;
        for (auto pc : ticks) {
            auto const [fn, end] = ctx.img.funcBounds(pc);
            if (fn > pc || end <= pc) continue;
            auto const [p, n] = ctx.img.getInsns(pc, (end - pc) / 4);
            if (n < 8) continue;
            auto const sw = decLdrbUimm(p[0]);
            if (!sw || sw->rn != 0 || p[1] != 0xaa0003f3u || (p[2] & 0xfff8001fu) != (0x36000000u | sw->rt)) continue;

            // Allow 0..3 extra or reordered instructions across the ldr/add/str/mov/bl sequence.
            size_t const windowEnd = std::min(n, size_t(11));
            size_t blIdx = 0;
            size_t movIdx = 0;
            for (size_t k = 3; k < windowEnd; ++k) {
                if (p[k] == kInsnRet || decBrBlr(p[k])) break;
                if (auto const br = decBBl(p[k], pc + k * 4); br && !br->isBl) break;
                if (arm64decode::isBl(p[k])) {
                    blIdx = k;
                    break;
                }
                if (p[k] == 0xaa1303e0u) movIdx = k;
                else if (movIdx && overwritesReg(p[k], 0)) movIdx = 0;
            }
            if (!blIdx || !movIdx) continue;

            std::set<int32_t> tickTimes;
            for (size_t i = 3; i < blIdx; ++i) {
                auto const time = decLdrWUimm(p[i]);
                if (!time || time->rn != 19 || time->rt >= 31) continue;
                for (size_t a = i + 1; a < blIdx; ++a) {
                    if (p[a] == (0x11000400u | (time->rt << 5) | (p[a] & 31u))) {
                        uint32_t const saveReg = p[a] & 31u;
                        if (saveReg >= 31) break;
                        for (size_t s = a + 1; s < blIdx; ++s) {
                            auto const save = decStrWUimm(p[s]);
                            if (save && save->rn == 19 && save->rt == saveReg && save->off == time->off) {
                                tickTimes.insert(time->off);
                                break;
                            }
                            if (overwritesReg(p[s], saveReg)) break;
                        }
                        break;
                    }
                    if (overwritesReg(p[a], time->rt)) break;
                }
            }
            if (tickTimes.size() != 1) continue;
            int32_t const timeOff = *tickTimes.begin();

            bool hasAttackAnim = false, hasClearSwinging = false, hasClearTime = false;
            for (size_t j = blIdx + 1; j < n; ++j) {
                if (auto const st = decStrSUimm(p[j]);
                    st && st->rn == 19 && st->rt == 0 && st->off == out.mobAttackAnimOff)
                    hasAttackAnim = true;
                if (auto const st = decStrbUimm(p[j]); st && st->rn == 19 && st->rt == 31 && st->off == sw->off)
                    hasClearSwinging = true;
                if (auto const st = decStrWUimm(p[j]); st && st->rn == 19 && st->rt == 31 && st->off == timeOff)
                    hasClearTime = true;
                if (hasAttackAnim && hasClearSwinging && hasClearTime) {
                    pairs.emplace(sw->off, timeOff);
                    break;
                }
            }
        }
        if (pairs.empty()) {
            for (auto pc : hoistedTicks) {
                auto const [fn, end] = ctx.img.funcBounds(pc);
                if (fn > pc || end <= pc) continue;
                auto const [p, n] = ctx.img.getInsns(pc, (end - pc) / 4);
                if (n < 8) continue;
                auto const sw = decLdrbUimm(p[0]);
                if (!sw || sw->rn != 19 || (p[1] & 0xff00001fu) != (0x34000000u | sw->rt)) continue;
                auto const time = decLdrWUimm(p[2]);
                if (!time || time->rn != 19 || time->rt >= 31) continue;
                uint32_t const saveReg = p[3] & 31u;
                if (saveReg >= 31 || p[3] != (0x11000400u | (time->rt << 5) | saveReg)) continue;
                uint32_t const cmpInsn = 0x6b00001fu | (saveReg << 5);
                auto const isStrTime = [&](uint32_t insn) {
                    auto const st = decStrWUimm(insn);
                    return st && st->rn == 19 && st->rt == saveReg && st->off == time->off;
                };
                if (!((isStrTime(p[4]) && p[5] == cmpInsn) || (p[4] == cmpInsn && isStrTime(p[5])))) continue;

                int32_t const timeOff = time->off;
                bool hasAttackAnim = false, hasClearSwinging = false, hasClearTime = false;
                size_t const scanEnd = std::min(n, size_t(26));
                for (size_t j = 6; j < scanEnd; ++j) {
                    if (auto const st = decStrSUimm(p[j]);
                        st && st->rn == 19 && st->rt == 0 && st->off == out.mobAttackAnimOff)
                        hasAttackAnim = true;
                    if (auto const st = decStrbUimm(p[j]); st && st->rn == 19 && st->rt == 31 && st->off == sw->off)
                        hasClearSwinging = true;
                    if (auto const st = decStrWUimm(p[j]); st && st->rn == 19 && st->rt == 31 && st->off == timeOff)
                        hasClearTime = true;
                    if (hasAttackAnim && hasClearSwinging && hasClearTime) {
                        pairs.emplace(sw->off, timeOff);
                        break;
                    }
                }
            }
        }
        if (pairs.size() == 1) {
            out.mobSwingingOff  = pairs.begin()->first;
            out.mobSwingTimeOff = pairs.begin()->second;
        } else {
            out.notes.push_back("Mob swingTick (bare): expected 1 (swinging, time) pair, got "
                                + std::to_string(pairs.size()));
        }
        return;
    }
    if (getters.size() != 1) {
        out.notes.push_back("Mob getAttackAnim: expected 1 candidate, got " + std::to_string(getters.size()));
        return;
    }
    auto const [g, count] = ctx.img.getInsns(getters.front(), 17);
    if (count != 17) {
        out.notes.push_back("Mob getAttackAnim: truncated body");
        return;
    }
    out.mobSwingingOff     = decLdrbUimm(g[0])->off;
    out.mobSwingingHandOff = decLdrbUimm(g[2])->off;
    out.mobAttackAnimOff   = decLdrSUimm(g[5])->off;
    out.mobOAttackAnimOff  = decLdrSUimm(g[6])->off;

    std::set<int32_t> times;
    for (auto pc : ticks) {
        auto const [fn, end] = ctx.img.funcBounds(pc);
        if (fn > pc || end <= pc) continue;
        auto const [p, n] = ctx.img.getInsns(pc, (end - pc) / 4);
        if (n < 9 || decLdrbUimm(p[0])->off != out.mobSwingingOff || !arm64decode::isBl(p[8])) continue;
        auto const time = decLdrWUimm(p[3]);
        auto const hand = decLdrbUimm(p[4]);
        auto const save = decStrWUimm(p[7]);
        if (!time || time->rn != 19 || !hand || hand->rn != 19 || hand->rt != 1 || hand->off != out.mobSwingingHandOff
            || p[5] != 0xaa1303e0u || !save || save->rn != 19 || save->off != time->off
            || p[6] != (0x11000400u | (time->rt << 5) | save->rt)) continue;
        for (size_t j = 9; j < n; ++j) {
            auto const st = decStrSUimm(p[j]);
            if (st && st->rn == 19 && st->rt == 0 && st->off == out.mobAttackAnimOff) times.insert(time->off);
        }
    }
    if (times.size() == 1) out.mobSwingTimeOff = *times.begin();
    else out.notes.push_back("Mob swingTick: expected 1 time offset, got " + std::to_string(times.size()));
}

constexpr uint32_t kOnGroundFlagHash = 0xc29078a0u;

void resolveOnGroundSetFlag(ResolveContext& ctx, std::set<uintptr_t> const& candidates) {
    Addresses matches;
    for (auto fn : candidates) {
        auto const [bytes, p, n] = ctx.img.getFuncInsns(fn, 160);
        if (bytes != n * 4 || !hasImm32Insn(p, n, kOnGroundFlagHash)) continue;
        bool registry = false, entity = false, call = false, test = false;
        bool saved = false;
        for (size_t i = 0; i < n; ++i) {
            if (auto mv = decMovWReg(p[i]); !call && mv && mv->src == 1 && mv->dst >= 19 && mv->dst <= 28)
                saved = true;
            if ((p[i] & 0xffffffe0u) == 0xf9400400u) registry = true; // ldr xN, [x0, #8]
            if ((p[i] & 0xffffffe0u) == 0xb9401000u) entity = true;   // ldr wN, [x0, #16]
            if (arm64decode::isBl(p[i])) call = true;
            if ((p[i] & 0xfff80000u) == 0x36000000u) test = true;
        }
        if (saved && registry && entity && call && test) matches.push_back(fn);
    }
    if (matches.size() == 1) ctx.out.onGroundSetFlagVa = matches.front();
    else ctx.out.notes.push_back("OnGround setFlag: expected 1 candidate, got " + std::to_string(matches.size()));
}

// Clock and float constants may be assembled in either a W or X register.
bool hasAnimationConstant(uint32_t const* p, size_t n, uint32_t value) {
    auto const low = (value & 0xffffu) << 5;
    auto const high = (value >> 16) << 5;
    for (size_t i = 0; i < n; ++i) {
        auto const op = p[i] & 0x7fffffe0u;
        bool const lowFirst = op == (0x52800000u | low);
        if (!lowFirst && op != (0x52a00000u | high)) continue;
        auto const next = (lowFirst ? (0x72a00000u | high) : (0x72800000u | low)) | (p[i] & 31u);
        for (size_t j = i + 1; j < std::min(n, i + 17); ++j) {
            if ((p[j] & 0x7fffffffu) == next) return true;
            if (arm64decode::isBl(p[j]) || decBrBlr(p[j]) || p[j] == kInsnRet) break;
        }
    }
    return false;
}

using AnimationPair = std::pair<int32_t, int32_t>;

std::set<AnimationPair>
handClockOffsets(RuntimeImage const& img, uintptr_t fnBase, uint32_t const* p, size_t n) {
    auto const isOneNano = [&](uintptr_t addr, bool allowText) noexcept {
        if (!addr || !(img.isRodata(addr) || (allowText && img.isText(addr)))
            || !img.isReadableAddr(addr, sizeof(double)))
            return false;
        uint64_t const bits = img.readRelroU64(addr);
        double         val  = 0.0;
        std::memcpy(&val, &bits, sizeof(val));
        return std::abs(val - 1e-9) < 1e-15;
    };

    std::set<AnimationPair> clocks;
    for (size_t i = 0; i < n; ++i) {
        auto const last = decLdrXUimm(p[i]);
        if (!last || last->rn != 19) continue;
        auto const begin = i - std::min<size_t>(i, 16);
        auto const end   = std::min(n, i + 40);
        bool const hasIntConst = hasAnimationConstant(p + begin, end - begin, 0x3b9aca00u);
        uint32_t   nanoRegMask = 0;
        for (size_t m = begin; m < end; ++m) {
            uint32_t const w  = p[m];
            uintptr_t const pc = fnBase + m * 4u;
            if ((w & 0xff000000u) == 0x5c000000u) { // ldr Dt, [pc + lit]
                auto const addr = static_cast<uintptr_t>(
                    static_cast<int64_t>(pc) + (signExt((w >> 5) & 0x7ffffu, 19) << 2)
                );
                if (isOneNano(addr, true)) nanoRegMask |= 1u << (w & 31u);
            } else if (auto const adrp = decAdrp(w, pc)) {
                for (size_t q = m + 1; q < end; ++q) {
                    if (auto const ld = decLdrDUimm(p[q]); ld && ld->rn == adrp->rd) {
                        if (isOneNano(adrp->page + static_cast<uintptr_t>(ld->off), false))
                            nanoRegMask |= 1u << ld->rt;
                    }
                    if (overwritesReg(p[q], adrp->rd) || arm64decode::isBl(p[q]) || decBrBlr(p[q])
                        || p[q] == kInsnRet)
                        break;
                }
            }
        }
        if (!hasIntConst && nanoRegMask == 0u) continue;
        bool    stamped     = false;
        int32_t accumulated = -1;
        for (size_t j = i + 1; j < end; ++j) {
            if (auto st = decStrXUimm(p[j]); st && st->rn == 19 && st->rt == 0 && st->off == last->off) stamped = true;
            auto const elapsed = decLdrDUimm(p[j]);
            if (!elapsed || elapsed->rn != 19 || elapsed->off + 8 != last->off) continue;
            uint32_t sum = 32;
            for (size_t k = j + 1; k < end; ++k) {
                uint32_t const w = p[k];
                if ((w & 0xffe0fc00u) == 0x1e602800u // fadd Dd, Dn, Dm
                    && (((w >> 5) & 31u) == elapsed->rt || ((w >> 16) & 31u) == elapsed->rt)) {
                    sum = w & 31u;
                } else if ((w & 0xffe08000u) == 0x1f400000u // fmadd Dd, Dn, Dm, Da
                           && ((w >> 10) & 31u) == elapsed->rt) {
                    uint32_t const dn = (w >> 5) & 31u;
                    uint32_t const dm = (w >> 16) & 31u;
                    if (hasIntConst || ((nanoRegMask & ((1u << dn) | (1u << dm))) != 0u)) sum = w & 31u;
                }
                if (auto st = decStrDUimm(p[k]); st && st->rn == 19 && st->off == elapsed->off) {
                    if (st->rt == sum) accumulated = elapsed->off;
                    break;
                }
            }
        }
        if (stamped && accumulated >= 0) clocks.emplace(last->off, accumulated);
    }
    return clocks;
}

bool overwritesFpReg(uint32_t w, uint32_t reg) {
    bool const rd = (w & 31u) == reg;
    if ((w & 0x3e400000u) == 0x2c400000u) return rd || ((w >> 10) & 31u) == reg; // LDP (SIMD&FP)
    if ((w & 0x3e400000u) == 0x0c400000u) return ((reg - (w & 31u)) & 31u) < 4u; // LD1-LD4
    if ((w & 0x3e400000u) == 0x3c400000u) return rd;                            // LDR (SIMD&FP)
    if ((w & 0x3f000000u) == 0x1c000000u) return rd;                            // LDR literal (SIMD&FP)
    if ((w & 0x0e000000u) != 0x0e000000u) return false;
    if ((w & 0x7f203c00u) == 0x1e202000u) return false;                         // FCMP / FCMPE
    if ((w & 0x7f200c10u) == 0x1e200400u) return false;                         // FCCMP / FCCMPE
    if ((w & 0x7f20fc00u) == 0x1e200000u) {                                     // FP <-> int
        uint32_t const op = (w >> 16) & 7u;
        return (op == 2u || op == 3u || op == 7u) && rd;
    }
    return rd;
}

std::vector<AnimationPair> handHeightOffsets(uint32_t const* p, size_t n) {
    std::vector<AnimationPair> pairs;
    for (size_t i = 0; i < n; ++i) {
        auto const height = decLdrSUimm(p[i]);
        if (!height || height->rn != 19) continue;
        // A copy to oldHeight must precede the clamped update of this same height.
        int32_t old = -1;
        size_t copy = 0;
        for (size_t j = i + 1; j < std::min(n, i + 13); ++j) {
            if (arm64decode::isBl(p[j]) || decBrBlr(p[j]) || p[j] == kInsnRet
                || overwritesReg(p[j], 19) || overwritesFpReg(p[j], height->rt))
                break;
            auto const st = decStrSUimm(p[j]);
            if (!st || st->rn != 19 || st->rt != height->rt) continue;
            if (st->off != height->off) {
                old = st->off;
                copy = j;
            }
            break;
        }
        if (old < 0) continue;
        for (size_t j = copy + 1; j < n; ++j) {
            auto const st = decStrSUimm(p[j]);
            if (!st || st->rn != 19 || st->off != height->off) continue;
            auto const begin = j - std::min<size_t>(j, 40);
            bool reload = false;
            for (size_t k = std::max(begin, i); k < j; ++k) {
                auto const ld = decLdrSUimm(p[k]);
                if (ld && ld->rn == 19 && ld->off == height->off) reload = true;
            }
            if (reload && hasAnimationConstant(p + begin, j - begin, 0x3ecccccdu)
                && hasAnimationConstant(p + begin, j - begin, 0xbecccccdu))
                pairs.emplace_back(height->off, old);
            break;
        }
    }
    return pairs;
}

std::optional<AnimationPair>
resolveHandStateIndirection(uint32_t const* p, size_t n, size_t searchEnd, bool allowCallSite) {
    std::set<AnimationPair> matches;
    size_t const            limit = std::min(n, searchEnd);
    for (size_t i = 0; i < limit; ++i) {
        auto const owner = decLdrXUimm(p[i]);
        if (!owner || owner->rn != 19 || owner->rt != 0 || owner->off <= 0) continue;
        for (size_t v = i + 1; v < std::min(limit, i + 5); ++v) {
            auto const vt = decLdrXUimm(p[v]);
            if (vt && vt->rn == 0 && vt->off == 0 && vt->rt != 0 && vt->rt != 19 && vt->rt != 31) {
                for (size_t f = v + 1; f < std::min(limit, v + 5); ++f) {
                    auto const fn = decLdrXUimm(p[f]);
                    if (fn && fn->rn == vt->rt && fn->rt != 0 && fn->rt != 19 && fn->rt != 31 && fn->off > 0) {
                        for (size_t c = f + 1; c < std::min(limit, f + 4); ++c) {
                            auto const call = decBrBlr(p[c]);
                            if (call && call->isBlr && call->rn == fn->rt) {
                                for (size_t k = c + 1; k < std::min(n, c + 5); ++k) {
                                    if (auto const mv = decMovXReg(p[k]); mv && mv->dst == 19 && mv->src == 0) {
                                        matches.emplace(owner->off, fn->off);
                                        break;
                                    }
                                    if (allowCallSite && k == searchEnd) {
                                        matches.emplace(owner->off, fn->off);
                                        break;
                                    }
                                    if (arm64decode::isBl(p[k]) || decBrBlr(p[k]) || p[k] == kInsnRet
                                        || overwritesReg(p[k], 0))
                                        break;
                                }
                                break;
                            }
                            if (arm64decode::isBl(p[c]) || decBrBlr(p[c]) || p[c] == kInsnRet
                                || overwritesReg(p[c], fn->rt))
                                break;
                        }
                        break;
                    }
                    if (arm64decode::isBl(p[f]) || decBrBlr(p[f]) || p[f] == kInsnRet
                        || overwritesReg(p[f], vt->rt) || overwritesReg(p[f], 19))
                        break;
                }
                break;
            }
            if (arm64decode::isBl(p[v]) || decBrBlr(p[v]) || p[v] == kInsnRet
                || overwritesReg(p[v], 0) || overwritesReg(p[v], 19))
                break;
        }
    }
    if (matches.size() == 1) return *matches.begin();
    return std::nullopt;
}

void resolveItemInHandOffsets(ResolveContext& ctx) {
    auto& out = ctx.out;
    if (!out.itemInHandRendererTickVa) {
        out.notes.push_back("ItemInHandRenderer offsets: missing tick");
        return;
    }
    auto const tickVa = out.itemInHandRendererTickVa;
    auto const [bytes, p, n] = ctx.img.getFuncInsns(tickVa, 512);
    auto clocks = handClockOffsets(ctx.img, tickVa, p, n);
    auto heights = handHeightOffsets(p, n);
    std::optional<AnimationPair> stateIndirection;
    auto const validHeights = [](std::vector<AnimationPair> const& h) {
        return h.size() == 2
            && std::set<int32_t>{h[0].first, h[0].second, h[1].first, h[1].second}.size() == 4;
    };
    if (clocks.empty() && heights.empty()) {
        std::set<uintptr_t> callees;
        for (size_t i = 0; i < n; ++i) {
            auto const br = decBBl(p[i], tickVa + i * 4);
            if (!br || !br->isBl) continue;
            auto const target = ctx.img.resolveCallTarget(br->target);
            if (target != tickVa && ctx.img.isText(target)) callees.insert(target);
        }
        std::set<AnimationPair> matchedClocks;
        std::vector<AnimationPair> matchedHeights;
        uintptr_t matchedTarget = 0;
        size_t matches = 0;
        for (auto const target : callees) {
            auto const [sb, sp, sn] = ctx.img.getFuncInsns(target, 512);
            auto subClocks = handClockOffsets(ctx.img, target, sp, sn);
            auto subHeights = handHeightOffsets(sp, sn);
            if (subClocks.size() == 1 && validHeights(subHeights)) {
                if (++matches == 1) {
                    matchedClocks = std::move(subClocks);
                    matchedHeights = std::move(subHeights);
                    matchedTarget = target;
                } else {
                    break;
                }
            }
        }
        if (matches == 1) {
            clocks = std::move(matchedClocks);
            heights = std::move(matchedHeights);
            for (size_t i = 0; i < n; ++i) {
                auto const br = decBBl(p[i], tickVa + i * 4);
                if (!br || !br->isBl) continue;
                if (ctx.img.resolveCallTarget(br->target) == matchedTarget) {
                    stateIndirection = resolveHandStateIndirection(p, n, i, true);
                    break;
                }
            }
        }
    } else {
        stateIndirection = resolveHandStateIndirection(p, n, n, false);
    }
    if (stateIndirection) {
        std::tie(out.itemInHandStateOwnerOff, out.itemInHandStateVtableOff) = *stateIndirection;
    } else {
        out.notes.push_back("ItemInHandRenderer state indirection: expected 1 pair");
    }
    if (clocks.size() == 1) std::tie(out.itemInHandLastTimeOff, out.itemInHandElapsedOff) = *clocks.begin();
    else out.notes.push_back("ItemInHandRenderer clock: expected 1 pair, got " + std::to_string(clocks.size()));
    if (validHeights(heights)) {
        std::tie(out.itemInHandHeightOff, out.itemInHandOldHeightOff) = heights[0];
        std::tie(out.itemInHandOffHandHeightOff, out.itemInHandOldOffHandHeightOff) = heights[1];
    } else {
        out.notes.push_back("ItemInHandRenderer heights: expected 2 disjoint pairs, got " + std::to_string(heights.size()));
    }
}

constexpr uint32_t kBobScale = 0x3f266666u;

void resolveBobView(ResolveContext& ctx, std::set<uintptr_t> const& candidates) {
    std::set<std::tuple<uintptr_t, int32_t, int32_t>> matches;
    for (auto fn : candidates) {
        auto const [bytes, p, n] = ctx.img.getFuncInsns(fn);
        bool const hasOrig = hasAnimationConstant(p, n, 0x3e4ccccdu)
            && hasAnimationConstant(p, n, 0x3f19999au) && hasAnimationConstant(p, n, 0x40490fdbu);
        bool hasLutScale = hasAnimationConstant(p, n, 0x46800000u);
        for (size_t i = 0; !hasLutScale && i < n; ++i) {
            uint32_t const w = p[i];
            if ((w & 0x7fe00000u) == 0x52a00000u && ((w >> 5) & 0xffffu) == 0x4680u) hasLutScale = true;
        }
        bool const hasLut = hasAnimationConstant(p, n, 0xc699999au) && hasLutScale;
        if (bytes != n * 4 || !hasAnimationConstant(p, n, kBobScale) || !(hasOrig || hasLut)) continue;
        bool walk = false;
        size_t bobCalls = 0, second = 0;
        for (size_t i = 0; i < n; ++i) {
            auto const br = decBBl(p[i], fn + i * 4);
            if (!br || !br->isBl) continue;
            auto const target = ctx.img.resolveCallTarget(br->target);
            auto const [size, body, count] = ctx.img.getFuncInsns(target, 512);
            if (hasImm32Insn(body, count, 0xcf59bfcfu)) walk = true; // WalkDistComponent
            if (hasImm32Insn(body, count, 0x21ab4526u) && ++bobCalls == 2) second = i; // PlayerBobComponent
        }
        if (!walk || bobCalls != 2) continue;
        bool matched = false;
        for (size_t i = second + 1; i + 4 < n && i <= second + 32; ++i) {
            if (arm64decode::isBl(p[i]) || p[i] == kInsnRet) break;
            auto const old = decLdrSUimm(p[i]);
            auto const tilt = decLdrSUimm(p[i + 1]);
            if (!old || !tilt || old->rn == 31 || old->rn != tilt->rn || old->rt != 1 || tilt->rt != 2
                || old->off == tilt->off) continue;
            int stage = 0;
            size_t const winEnd = std::min(n, i + 16);
            for (size_t j = i + 2; j < winEnd; ++j) {
                uint32_t const insn = p[j];
                if (arm64decode::isBl(insn) || insn == kInsnRet) break;
                if (stage == 0 && insn == 0x1e213842u) {
                    stage = 1;
                } else if (stage == 1 && (insn & 0xffe0fc00u) == 0x1e200800u
                    && (insn & 0x1fu) == 2 && ((insn >> 5) & 0x1fu) == 2) {
                    stage = 2;
                } else if (stage == 2 && (insn & 0xffe0fc00u) == 0x1e202800u
                    && ((insn >> 5) & 0x1fu) == 1 && ((insn >> 16) & 0x1fu) == 2) {
                    matches.emplace(fn, old->off, tilt->off);
                    matched = true;
                    break;
                }
            }
        }
        if (!matched) {
            size_t const kEnd = std::min(n, second + 48);
            for (size_t k = second + 1; k < kEnd; ++k) {
                if (p[k] == kInsnRet) break;
                if (p[k] != 0x1e213842u) continue;
                bool hasFmadd = false;
                size_t const jEnd = std::min(n, k + 10);
                for (size_t j = k + 1; j < jEnd; ++j) {
                    uint32_t const w = p[j];
                    if (w == kInsnRet) break;
                    if ((w & 0xffe08000u) == 0x1f000000u && ((w >> 5) & 31u) == 2u && ((w >> 10) & 31u) == 1u) {
                        hasFmadd = true;
                        break;
                    }
                }
                if (!hasFmadd) continue;
                decltype(decLdrSUimm(0)) old, tilt;
                size_t const floorIdx = std::max(second + 1, k > 24 ? k - 24 : size_t{0});
                for (size_t b = k; b-- > floorIdx; ) {
                    if (arm64decode::isBl(p[b]) || p[b] == kInsnRet) break;
                    auto const ldr = decLdrSUimm(p[b]);
                    if (!ldr) continue;
                    if (!tilt && ldr->rt == 2) tilt = ldr;
                    else if (!old && ldr->rt == 1) old = ldr;
                    if (old && tilt) break;
                }
                if (old && tilt && old->rn != 31 && old->rn == tilt->rn && old->off != tilt->off) {
                    matches.emplace(fn, old->off, tilt->off);
                    break;
                }
            }
        }
    }
    auto& out = ctx.out;
    if (matches.size() == 1)
        std::tie(out.levelRendererPlayerBobViewVa, out.mobOTiltOff, out.mobTiltOff) = *matches.begin();
    else out.notes.push_back("LevelRendererPlayer bobView: expected 1 tilt match, got " + std::to_string(matches.size()));
}

struct PoseComponentCalls {
    std::set<uintptr_t> assure;
    std::set<uintptr_t> emplace;
};

// B.cond and CB[N]Z use imm19; TB[N]Z uses imm14. Offsets are in instructions.
unsigned poseBranchBits(uint32_t w) {
    if ((w & 0xff000010u) == 0x54000000u || (w & 0x7e000000u) == 0x34000000u) return 19;
    return (w & 0x7e000000u) == 0x36000000u ? 14 : 0;
}

void collectPoseCalls(
    ResolveContext const& ctx, uint32_t const* p, size_t n, size_t i, uint32_t hash, uint32_t zeroStore,
    PoseComponentCalls& calls
) {
    auto const& img = ctx.img;
    auto const base = img.textRange.start;
    auto const reg = p[i] & 31u;
    if (reg == 31 || !loadsHash(p, n, i, hash)) return;
    auto const pc = base + i * 4;
    auto const [fn, end] = img.funcBounds(pc);
    if (!fn || fn > pc || end <= pc) return;
    auto const limit = std::min(n, size_t((end - base) / 4));
    auto const high = 0x72a00000u | ((hash >> 16) << 5) | reg;
    size_t call = i + 1;
    bool complete = false;
    for (; call < std::min(limit, i + 13); ++call) {
        auto const w = p[call];
        if (arm64decode::isBl(w)) break;
        if (w == kInsnRet || decBrBlr(w) || decBBl(w, base + call * 4) || poseBranchBits(w)) return;
        if (w == high) complete = true;
        else if ((w & 31u) == reg) return; // Do not follow a potentially clobbered hash.
    }
    if (!complete || call >= std::min(limit, i + 13)) return;
    auto const assure = renderCall(img, base, p, call);
    if (!ctx.concreteEntry(assure)) return;
    if (img.funcSize(assure) >= 0x40) calls.assure.insert(assure);
    if (!zeroStore) return;

    // Inspect both successors of sparse-set checks, including out-of-line miss blocks.
    auto inspect = [&](size_t first) {
        for (size_t j = first; j < first + 8 && j < limit; ++j) {
            auto const br = decBBl(p[j], base + j * 4);
            if (p[j] == kInsnRet || decBrBlr(p[j]) || (br && !br->isBl) || poseBranchBits(p[j])) break;
            if (!arm64decode::isBl(p[j])) continue;
            bool hasStr = false, hasX1 = false, hasW2Z = false;
            size_t const winStart = j > first ? std::max(first, j - std::min<size_t>(j, 6)) : first;
            for (size_t k = winStart; k < j; ++k) {
                auto const w = p[k];
                if ((w & 0xffc003e0u) == 0xb90003e0u && (w & 31u) != 31u) hasStr = true;
                else if ((w & 0xffc003ffu) == 0x910003e1u) hasX1 = true;
                else if (w == 0x2a1f03e2u) hasW2Z = true;
            }
            if (!hasStr || !hasX1 || !hasW2Z) continue;
            auto const target = renderCall(img, base, p, j);
            if (!ctx.concreteEntry(target)) continue;
            auto const [bytes, body, count] = img.getFuncInsns(target, img.funcSize(target) / 4);
            if (body && std::find(body, body + count, zeroStore) != body + count) calls.emplace.insert(target);
        }
    };
    for (size_t j = call + 1; j < std::min(limit, call + 65); ++j) {
        auto const w = p[j];
        if (w == kInsnRet || decBrBlr(w) || decBBl(w, base + j * 4)) break;
        auto const bits = poseBranchBits(w);
        if (!bits) continue;
        auto const delta = static_cast<int32_t>(w << (27 - bits)) >> (32 - bits);
        auto const dest = static_cast<int64_t>(j) + delta;
        if (dest < 0 || size_t(dest) >= limit || base + size_t(dest) * 4 < fn) continue;
        inspect(size_t(dest));
        inspect(j + 1);
    }
}

bool matchesFovWithoutGameplay(uint32_t const* code, size_t count) {
    constexpr std::array<uint32_t, 5> scale = {
        0x1e201820u, // fdiv s0, s1, s0
        0x1e2e1001u, // fmov s1, #1.0
        0x1e202030u, // fcmpe s1, s0
        0x1e204c20u, // fcsel s0, s1, s0, mi
        0x1e200900u, // fmul s0, s8, s0
    };
    size_t direct = 0, indirect = 0;
    bool hasScale = false;
    for (size_t i = 0; i < count; ++i) {
        if (arm64decode::isBl(code[i])) ++direct;
        if (auto br = decBrBlr(code[i]); br && br->isBlr) ++indirect;
        if (hasScale || code[i] != scale.front()) continue;
        size_t next = 1;
        for (size_t j = i + 1; j < std::min(count, i + 8) && next < scale.size(); ++j) {
            if (code[j] == scale[next]) ++next;
        }
        hasScale = next == scale.size();
    }
    return hasScale && direct >= 3 && indirect >= 2;
}

// Require the null path to return false and the non-null path to tail-call with w2 cleared.
bool scopingPredicate(RuntimeImage const& img, uintptr_t fn) {
    auto const [size, p, n] = img.getFuncInsns(fn, 0x80 / 4);
    if (size > 0x80 || n < 6 || n * 4 != size) return false;
    for (size_t i = 1; i + 4 < n; ++i) {
        auto const tb = decTbzBit0W(p[i], fn + i * 4, false);
        if (!tb || tb->reg || tb->target <= fn + i * 4 || tb->target >= fn + size || !renderCall(img, fn, p, i - 1))
            continue;
        auto const nonNull = (tb->target - fn) / 4;
        bool zero = false, returned = false, cleared = false;
        for (size_t j = i + 1; j < nonNull; ++j) {
            if (decMovWWzr(p[j]) == 0 || p[j] == 0x52800000u) zero = true;
            else if (p[j] == kInsnRet) {
                returned = zero;
                break;
            }
            else if (overwritesReg(p[j], 0) || decBBl(p[j], fn + j * 4) || decBrBlr(p[j])) break;
        }
        if (!returned) continue;
        for (size_t j = nonNull; j < n; ++j) {
            if (auto b = decBBl(p[j], fn + j * 4))
                return cleared && !b->isBl && img.isText(b->target) && (b->target < fn || b->target >= fn + size);
            if (decBrBlr(p[j]) || p[j] == kInsnRet) break;
            if (decMovWWzr(p[j]) == 2 || p[j] == 0x52800002u) cleared = true;
            else if (overwritesReg(p[j], 2)) cleared = false;
        }
    }
    return false;
}

uintptr_t effectLookup(RuntimeImage const& img, uintptr_t wrapper) {
    auto const [size, p, n] = img.getFuncInsns(wrapper, 0x30 / 4);
    if (size > 0x30 || size != n * 4) return 0;
    for (size_t i = 0; i + 2 < n; ++i) {
        if (p[i + 1] != 0xf100001fu || p[i + 2] != 0x1a9f07e0u) continue; // cmp x0,#0; cset w0,ne
        auto const get = renderCall(img, wrapper, p, i);
        if (!get) continue;
        auto const [bytes, code, count] = img.getFuncInsns(get);
        if (bytes == count * 4 && hasImm32Insn(code, count, componentHash("MobEffectsComponent"))) return get;
    }
    return 0;
}

// Only accept a pair when the two getter results feed (current - previous) * alpha + previous.
void collectPortalTimes(RuntimeImage const& img, uintptr_t pc, std::set<AnimationPair>& pairs) {
    auto const [fn, end] = img.funcBounds(pc);
    if (pc < fn || pc >= end) return;
    auto const maxWords = static_cast<size_t>((end - pc) / 4);
    auto const [p, n] = img.getInsns(pc, std::min<size_t>((0x80 + 0x60) / 4, maxWords));
    auto const searchEnd = std::min<size_t>(n, 0x80 / 4);
    auto const portalGetterOff = [&](size_t idx) -> int32_t {
        if (!arm64decode::isBl(p[idx])) return -1;
        auto const target = renderCall(img, pc, p, idx);
        if (!target || img.funcSize(target) != 8 || img.funcBounds(target).first != target) return -1;
        auto const [g, count] = img.getInsns(target, 2);
        if (count != 2 || g[1] != kInsnRet) return -1;
        auto const ld = decLdrSUimm(g[0]);
        return ld && !ld->rn && !ld->rt ? ld->off : -1;
    };
    auto const isCalleeReceiver = [](uint32_t insn) -> unsigned {
        if ((insn & 0xffe0ffffu) != 0xaa0003e0u) return 0; // mov x0,Xn
        auto const reg = (insn >> 16) & 31u;
        return (reg >= 19 && reg <= 28) ? reg : 0;
    };
    for (size_t i = 1; i + 2 < searchEnd; ++i) {
        if (p[i] == kInsnRet) return;
        auto const first = portalGetterOff(i);
        if (first < 0) continue;
        unsigned receiverReg = 0;
        for (size_t back = 1; back <= 3 && back <= i; ++back) {
            if (auto const r = isCalleeReceiver(p[i - back])) {
                receiverReg = r;
                break;
            }
            if (arm64decode::isBl(p[i - back]) || decBrBlr(p[i - back]) || overwritesReg(p[i - back], 0)) break;
        }
        if (!receiverReg) continue;
        unsigned saved = 0;
        size_t secondIdx = 0;
        int32_t second = -1;
        for (size_t j = i + 1; j < std::min(n, i + 6); ++j) {
            if (p[j] == kInsnRet || decBrBlr(p[j]) || (p[j] & 0xfc000000u) == 0x14000000u) break;
            if (!saved && (p[j] & 0xffffffe0u) == 0x1e204000u) { // fmov Sd,s0
                auto const rd = p[j] & 31u;
                if (rd >= 8 && rd <= 15) {
                    saved = rd;
                    continue;
                }
                break;
            }
            if (arm64decode::isBl(p[j])) {
                if (!saved) break;
                second = portalGetterOff(j);
                secondIdx = j;
                break;
            }
        }
        if (!saved || second < 0 || second == first) continue;
        bool reloaded = false;
        for (size_t k = i + 1; k < secondIdx; ++k) {
            if (isCalleeReceiver(p[k]) == receiverReg) {
                reloaded = true;
                break;
            }
        }
        if (!reloaded) continue;
        auto const interpEnd = std::min(n, secondIdx + 1 + 0x60 / 4);
        for (size_t k = secondIdx + 1; k < interpEnd; ++k) {
            auto const sub = p[k];
            if ((sub & 0xffe0fc00u) != 0x1e203800u) continue; // fsub sD,sN,sM
            auto const cur = (sub >> 5) & 31u;
            auto const prev = (sub >> 16) & 31u;
            auto const diff = sub & 31u;
            if (diff == prev) continue;
            int32_t curOff = -1, prevOff = -1;
            if (cur == saved && !prev) {
                curOff = first;
                prevOff = second;
            } else if (!cur && prev == saved) {
                curOff = second;
                prevOff = first;
            } else {
                continue;
            }
            bool matched = false;
            for (size_t m = k + 1; m < interpEnd && !matched; ++m) {
                auto const w = p[m];
                if ((w & 0xffe08000u) == 0x1f000000u) { // fmadd sD,sN,sM,sA
                    if (((w >> 10) & 31u) == prev
                        && (((w >> 5) & 31u) == diff || ((w >> 16) & 31u) == diff)) {
                        matched = true;
                    }
                } else if ((w & 0xffe0fc00u) == 0x1e200800u) { // fmul sProd,sN,sM
                    if (((w >> 5) & 31u) != diff && ((w >> 16) & 31u) != diff) continue;
                    auto const prod = w & 31u;
                    for (size_t a = m + 1; a < interpEnd; ++a) {
                        auto const add = p[a];
                        if ((add & 0xffe0fc00u) != 0x1e202800u) continue; // fadd sD,sN,sM
                        auto const arn = (add >> 5) & 31u;
                        auto const arm = (add >> 16) & 31u;
                        if ((arn == prev && arm == prod) || (arn == prod && arm == prev)) {
                            matched = true;
                            break;
                        }
                    }
                }
            }
            if (matched) {
                pairs.emplace(curOff, prevOff);
                return;
            }
        }
    }
}

void resolveEffects(ResolveContext& ctx, Addresses const& effectArgs, auto const& unique) {
    auto const& img = ctx.img;
    auto& out = ctx.out;
    std::set<uintptr_t> wrappers, lookups, scopes;
    std::set<AnimationPair> times;
    for (auto pc : effectArgs) {
        auto const [fn, end] = img.funcBounds(pc);
        if (pc < fn || pc >= end) continue;
        auto const [p, n] = img.getInsns(pc, std::min<size_t>(8, (end - pc) / 4));
        for (size_t i = 1; i < n; ++i) {
            if (auto wrapper = renderCall(img, pc, p, i)) {
                if (auto get = effectLookup(img, wrapper)) {
                    wrappers.insert(wrapper);
                    lookups.insert(get);
                    collectPortalTimes(img, pc + i * 4, times);
                }
                break;
            }
            if (overwritesReg(p[i], 1) || decBBl(p[i], pc + i * 4) || decBrBlr(p[i]) || p[i] == kInsnRet) break;
        }
    }
    unique("actorHasEffectVa", wrappers, out.actorHasEffectVa);
    unique("actorGetEffectVa", lookups, out.actorGetEffectVa);
    if (out.actorHasEffectVa && out.actorGetEffectVa && times.size() == 1) {
        std::tie(out.playerPortalEffectTimeOff, out.playerOPortalEffectTimeOff) = *times.begin();
    } else {
        out.notes.emplace_back("playerPortalEffectTimeOff/playerOPortalEffectTimeOff: "
                               "no unique current/previous interpolation after hasEffect(9)");
    }
    if (out.fullScreenEffectRendererRenderVa) {
        for (auto fn : renderCallees(img, out.fullScreenEffectRendererRenderVa)) {
            if (scopingPredicate(img, fn)) scopes.insert(fn);
        }
    }
    unique("playerIsScopingVa", scopes, out.playerIsScopingVa);
    std::set<uintptr_t> portalDataCands;
    if (out.actorHasEffectVa) {
        std::set<uintptr_t> seenPortalFns;
        for (auto pc : effectArgs) {
            auto const [fn, end] = img.funcBounds(pc);
            if (!fn || fn == out.itemInHandRendererOverlayRenderVa || pc < fn || pc >= end) continue;
            if (!seenPortalFns.insert(fn).second) continue;
            if (!img.isText(fn) || !ctx.concreteEntry(fn)) continue;
            auto const [size, code, count] = img.getFuncInsns(fn);
            if (!code || count == 0 || size != count * 4) continue;
            bool callsHasEffect  = false;
            bool hasOrrPortalBit = false;
            for (size_t i = 0; i < count; ++i) {
                uint32_t const w = code[i];
                // orr x1, x?, #0x100000000 (sf=1, opc=01, N=1, immr=0x20, imms=0x00, Rd=1)
                if ((w & 0xFFFFFC1Fu) == 0xB2600001u) hasOrrPortalBit = true;
                if (!callsHasEffect && arm64decode::isBl(w)) {
                    if (auto const call = decBBl(w, fn + i * 4);
                        call && call->isBl && img.resolveVeneer(call->target) == out.actorHasEffectVa) {
                        callsHasEffect = true;
                    }
                }
                if (callsHasEffect && hasOrrPortalBit) break;
            }
            if (callsHasEffect && hasOrrPortalBit) portalDataCands.insert(fn);
        }
    }
    unique("vanillaCameraApiTryGetPortalDataVa", portalDataCands, out.vanillaCameraApiTryGetPortalDataVa);
}

bool isClientVirtualCall(uint32_t const* code, size_t at, uint32_t clientMask) noexcept {
    auto const br = decBrBlr(code[at]);
    if (!br || !br->isBlr) return false;
    size_t const         start     = at > 24u ? at - 24u : 0u;
    std::optional<MemOp> fnLoad;
    size_t               fnLoadIdx = at;
    for (size_t j = at; j > start;) {
        --j;
        auto const ld = decLdrXUimm(code[j]);
        if (ld && ld->rt == br->rn) {
            if (ld->rn == 31) return false;
            fnLoad    = ld;
            fnLoadIdx = j;
            break;
        }
        if (decBrBlr(code[j]) || arm64decode::isBl(code[j])) return false;
    }
    if (!fnLoad) return false;
    size_t const vtblStart = fnLoadIdx > 24u ? fnLoadIdx - 24u : 0u;
    for (size_t j = fnLoadIdx; j > vtblStart;) {
        --j;
        auto const ld = decLdrXUimm(code[j]);
        if (ld && ld->rt == fnLoad->rn) {
            return ld->off == 0 && ld->rn < 31 && (clientMask & (1u << ld->rn)) != 0;
        }
        if (overwritesReg(code[j], fnLoad->rn) || decBrBlr(code[j]) || arm64decode::isBl(code[j])) return false;
    }
    return false;
}

void resolveClientScreenMetrics(ResolveContext& ctx) {
    auto const& img            = ctx.img;
    auto&       out            = ctx.out;
    out.clientGuiScaleSizeSlot = -1;
    out.screenMetricsOff       = -1;
    out.screenMetricsSizeOff   = -1;
    if (!out.hudVignetteRendererRenderVa) {
        out.notes.emplace_back("clientGuiScaleSizeSlot/screenMetricsOff/screenMetricsSizeOff: "
                               "hudVignetteRendererRenderVa unresolved");
        return;
    }
    constexpr size_t kScanLimit      = 96u;
    constexpr size_t kPostBlrWindow  = 64u;
    constexpr size_t kPostHelperInsn = 64u;
    auto const [size, code, count] =
        img.getFuncInsns(out.hudVignetteRendererRenderVa, kScanLimit + kPostBlrWindow + kPostHelperInsn);
    if (!code || count == 0) {
        out.notes.emplace_back("clientGuiScaleSizeSlot/screenMetricsOff/screenMetricsSizeOff: "
                               "unable to read hudVignetteRendererRenderVa");
        return;
    }
    uint32_t                                        clientMask = (1u << 2); // x2 = ClientInstance&
    size_t const                                    scanLimit  = std::min<size_t>(count, kScanLimit);
    std::set<std::tuple<int32_t, int32_t, int32_t>> metricsCands;
    for (size_t i = 0; i < scanLimit; ++i) {
        uint32_t const w = code[i];
        if (auto const br = decBrBlr(w); br && br->isBlr) {
            int const slot = virtualSlot(code, i);
            if (slot >= 0 && isClientVirtualCall(code, i, clientMask)) {
                size_t const jEnd = std::min(count, i + kPostBlrWindow);
                for (size_t j = i + 1u; j < jEnd; ++j) {
                    if (!arm64decode::isBl(code[j])) continue;
                    auto const call = decBBl(code[j], out.hudVignetteRendererRenderVa + j * 4);
                    if (!call || !call->isBl) continue;
                    uintptr_t const helper = img.resolveVeneer(call->target);
                    if (!img.isText(helper)) continue;
                    auto const [hp, hn] = img.getInsns(helper, 2);
                    if (hn != 2 || hp[1] != kInsnRet) continue;
                    auto const add = decAddXUimm(hp[0]);
                    if (!add || add->rd != 0 || add->rn != 0 || add->imm <= 0) continue;
                    constexpr size_t kAliasWindow = 8u;
                    uint32_t         savedMask    = 0;
                    size_t const     aliasEnd     = std::min(count, j + 1u + kAliasWindow);
                    for (size_t k = j + 1u; k < aliasEnd; ++k) {
                        uint32_t const wk = code[k];
                        if (wk == kInsnRet || arm64decode::isBl(wk) || decBrBlr(wk)) break;
                        if (auto const mv = decMovXReg(wk); mv && mv->src == 0 && mv->dst >= 19 && mv->dst <= 28) {
                            savedMask |= (1u << mv->dst);
                            continue;
                        }
                        if (auto const addMv = decAddXUimm(wk);
                            addMv && addMv->imm == 0 && addMv->rn == 0 && addMv->rd >= 19 && addMv->rd <= 28) {
                            savedMask |= (1u << addMv->rd);
                            continue;
                        }
                        if (overwritesReg(wk, 0)) break;
                    }
                    bool         directX0 = true;
                    size_t const kEnd     = std::min(count, j + 1u + kPostHelperInsn);
                    for (size_t k = j + 1u; k < kEnd; ++k) {
                        uint32_t const wk = code[k];
                        if (auto const lp = decLdpS(wk);
                            lp && lp->rt1 == 0 && lp->rt2 == 1 && lp->rn < 31
                            && ((savedMask | (directX0 ? 1u : 0u)) & (1u << lp->rn)) != 0 && lp->off >= 0) {
                            metricsCands.emplace(slot, add->imm, lp->off);
                            break;
                        }
                        if (wk == kInsnRet) break;
                        if (arm64decode::isBl(wk) || decBrBlr(wk) || overwritesReg(wk, 0)) directX0 = false;
                    }
                    break;
                }
                if (!metricsCands.empty()) break;
            }
            clientMask &= ~0x7FFFFu;
            continue;
        }
        if (arm64decode::isBl(w)) {
            clientMask &= ~0x7FFFFu;
            continue;
        }
        if (auto const mv = decMovXReg(w)) {
            if (mv->dst < 31) {
                if (clientMask & (1u << mv->src)) clientMask |= (1u << mv->dst);
                else clientMask &= ~(1u << mv->dst);
            }
            continue;
        }
        for (uint32_t r = 0; r < 31; ++r) {
            if ((clientMask & (1u << r)) && overwritesReg(w, r)) clientMask &= ~(1u << r);
        }
    }
    if (metricsCands.size() == 1) {
        std::tie(out.clientGuiScaleSizeSlot, out.screenMetricsOff, out.screenMetricsSizeOff) = *metricsCands.begin();
    } else {
        out.notes.emplace_back("clientGuiScaleSizeSlot/screenMetricsOff/screenMetricsSizeOff: "
                               "expected 1 candidate tuple, got "
                               + std::to_string(metricsCands.size()));
    }
}

void resolveUiRenderContextFillRectSlot(ResolveContext& ctx, RodataExactCache const& cache) {
    auto const& img                 = ctx.img;
    auto&       out                 = ctx.out;
    out.uiRenderContextFillRectSlot = -1;

    constexpr uint32_t kFcvtzsMask = 0x7F3FFC00u;
    constexpr uint32_t kFcvtzsVal  = 0x1E380000u;
    auto               matchRect   = [&](uintptr_t rawFn, bool wantFcvtzs) -> bool {
        uintptr_t const fn = img.resolveVeneer(mc::stripTag(rawFn));
        if (!img.isText(fn)) return false;
        auto const [size, code, count] = img.getFuncInsns(fn, 64);
        if (!code || count == 0) return false;
        uint32_t area0Mask  = 0;
        uint32_t area8Mask  = 0;
        uint32_t color0Mask = 0;
        uint32_t color8Mask = 0;
        bool     hasThis10  = false;
        bool     hasFcvtzs  = false;
        for (size_t i = 0; i < count; ++i) {
            uint32_t const w = code[i];
            if ((w & kFcvtzsMask) == kFcvtzsVal) hasFcvtzs = true;
            if (auto const lp = decLdpS(w); lp && lp->rn != 31) {
                if (lp->off == 0) area0Mask |= (1u << lp->rn);
                else if (lp->off == 8) area8Mask |= (1u << lp->rn);
            } else if (auto const ld = decLdrDUimm(w); ld && ld->rn != 31 && ld->off == 0) {
                color0Mask |= (1u << ld->rn);
            } else if (auto const ls = decLdrSUimm(w); ls && ls->rn != 31 && ls->off == 8) {
                color8Mask |= (1u << ls->rn);
            } else if (auto const lx = decLdrXUimm(w); lx && lx->rn != 31 && lx->off == 0x10) {
                hasThis10 = true;
            }
        }
        return (area0Mask & area8Mask) != 0 && (color0Mask & color8Mask) != 0
               && (wantFcvtzs || hasThis10) && (hasFcvtzs == wantFcvtzs);
    };

    auto collectFillSlots = [&](std::vector<uintptr_t> const& slots, bool requireDrawRect) {
        std::set<int32_t> hits;
        bool              hasDrawRect = false;
        size_t const      limit       = std::min<size_t>(40, slots.size());
        for (size_t s = 0; s < limit; ++s) {
            if (matchRect(slots[s], false)) hits.insert(static_cast<int32_t>(s));
            else if (requireDrawRect && matchRect(slots[s], true)) hasDrawRect = true;
        }
        if (requireDrawRect && !hasDrawRect) hits.clear();
        return hits;
    };

    constexpr std::string_view   kUiRenderCtxZts = "24MinecraftUIRenderContext";
    std::vector<VtableCandidate> tables          = img.resolvePrimaryVtable(kUiRenderCtxZts, &cache, false);
    if (tables.size() == 1) {
        auto const hits = collectFillSlots(tables.front().slots, false);
        if (hits.size() == 1) {
            out.uiRenderContextFillRectSlot = *hits.begin();
            return;
        }
        out.notes.emplace_back("uiRenderContextFillRectSlot: expected 1 slot in 24MinecraftUIRenderContext, got "
                               + std::to_string(hits.size()));
        return;
    }

    if (tables.empty()) {
        std::set<uintptr_t> seenVt;
        std::set<int32_t>   fallbackHits;
        for (auto const& [va, ztsName] : img.findRodataCstrSubstr("MinecraftUIRenderContext", 32)) {
            (void)va;
            for (auto const& cand : img.resolvePrimaryVtable(ztsName, nullptr, false)) {
                if (!seenVt.insert(cand.vtable).second) continue;
                auto const hits = collectFillSlots(cand.slots, true);
                if (hits.size() == 1) fallbackHits.insert(*hits.begin());
            }
        }
        if (fallbackHits.size() == 1) {
            out.uiRenderContextFillRectSlot = *fallbackHits.begin();
            return;
        }
        out.notes.emplace_back("uiRenderContextFillRectSlot: 24MinecraftUIRenderContext vtable not unique (count="
                               + std::to_string(tables.size()) + ", fallbackSlots="
                               + std::to_string(fallbackHits.size()) + ")");
        return;
    }

    out.notes.emplace_back("uiRenderContextFillRectSlot: expected 1 vtable for 24MinecraftUIRenderContext, got "
                           + std::to_string(tables.size()));
}

void resolveItemInUseAndVisibility(ResolveContext& ctx, auto const& unique) {
    constexpr auto hash = componentHash("ItemInUseComponent");
    auto const& img = ctx.img;
    auto const range = img.textRange;
    auto const words = range.start && range.start < range.end ? (range.end - range.start) / 4 : 0;
    auto const [p, n] = img.getInsns(range.start, words);
    Addresses elementArgs, effectArgs;
    Addresses attackGetters, bareAttackGetters, swingTicks, hoistedSwingTicks;
    std::vector<std::tuple<uintptr_t, uintptr_t, int32_t>> effectDurationCands;
    std::set<uintptr_t> groundFns, bobFns;
    std::set<uintptr_t> fovFns;
    std::set<uintptr_t> overlayCands;
    std::set<uintptr_t> contextTargets;
    std::set<ItemLayout> layouts;
    PoseComponentCalls fallFly, movement, item;
    constexpr uint32_t fallFlyHash = 0x488c0df4u, movementHash = 0x9b80c0c9u, itemHash = 0x05b90aefu;
    constexpr uint32_t clearTicks = 0xb900001fu; // str wzr,[x0]
    constexpr uint32_t clearItem  = 0xa9007c1fu; // stp xzr,xzr,[x0]
    bool lookup = false;
    for (size_t i = 0; i < n; ++i) {
        if (p[i] == 0x52800061u) elementArgs.push_back(range.start + i * 4); // mov w1, #3
        if (p[i] == 0x52800121u) effectArgs.push_back(range.start + i * 4); // mov w1, #9
        if (arm64decode::isBl(p[i]) && i + 2u < n) {
            size_t const cbzEnd = std::min(n, i + 7u);
            for (size_t j = i + 1u; j < cbzEnd; ++j) {
                if (auto const cbz = decCbzX(p[j], range.start + j * 4); cbz && cbz->reg == 0) {
                    size_t const getterEnd = std::min(n, j + 7u);
                    for (size_t k = j + 1u; k < getterEnd; ++k) {
                        if (!arm64decode::isBl(p[k])) continue;
                        auto const getterCall = decBBl(p[k], range.start + k * 4);
                        if (!getterCall || !getterCall->isBl) break;
                        uintptr_t const getterVa = img.resolveVeneer(getterCall->target);
                        if (img.isText(getterVa)) {
                            auto const [gp, gn] = img.getInsns(getterVa, 2);
                            if (gn == 2 && gp[1] == kInsnRet) {
                                if (auto const ld = decLdrWUimm(gp[0]);
                                    ld && ld->rn == 0 && ld->rt == 0 && ld->off > 0) {
                                    auto const firstCall = decBBl(p[i], range.start + i * 4);
                                    if (firstCall && firstCall->isBl) {
                                        effectDurationCands.emplace_back(
                                            img.resolveVeneer(firstCall->target), getterVa, ld->off);
                                    }
                                }
                            }
                        }
                        break;
                    }
                    break;
                }
                if (arm64decode::isBl(p[j]) || decBrBlr(p[j]) || p[j] == kInsnRet || overwritesReg(p[j], 0)) break;
            }
        }
        if (ctx.out.actorGetDimensionBlockSourceVa && arm64decode::isBl(p[i])) {
            auto const pc = range.start + i * 4;
            if (auto const b = decBBl(p[i], pc); b && b->isBl && b->target == ctx.out.actorGetDimensionBlockSourceVa) {
                auto const [fn, end] = img.funcBounds(pc);
                if (range.start <= fn && fn <= pc && pc < end && end <= range.start + n * 4
                    && end - fn >= 0x600 && end - fn <= 0x1000 && ctx.concreteEntry(fn)) {
                    overlayCands.insert(fn);
                }
            }
        }
        if (p[i] == 0x528005e1u) { // mov w1, #0x2f
            auto const pc = range.start + i * 4;
            auto const [fn, end] = img.funcBounds(pc);
            if (range.start <= fn && fn <= pc && pc < end && end <= range.start + n * 4
                && end - fn >= 0x60 && end - fn <= 0x100
                && matchesFovWithoutGameplay(p + (fn - range.start) / 4, (end - fn) / 4)) {
                fovFns.insert(fn);
            }
        }
        if ((p[i] & 0xffc003e0u) == 0x39400000u && i + 8 < n) {
            if (i + 16 < n && matchesAttackAnim(p + i)) attackGetters.push_back(range.start + i * 4);
            if (p[i + 1] == 0xaa0003f3u && (p[i + 2] & 0xfff8001fu) == (0x36000000u | (p[i] & 31u)))
                swingTicks.push_back(range.start + i * 4);
        }
        if (i >= 2 && (p[i] & 0xffc003e0u) == 0x39400260u && p[i - 2] == 0xaa0003f3u && arm64decode::isBl(p[i - 1])
            && i + 8 < n && (p[i + 1] & 0xff00001fu) == (0x34000000u | (p[i] & 31u))) {
            hoistedSwingTicks.push_back(range.start + i * 4);
        }
        if (((p[i] & 0xffc003ffu) == 0xbd400002u && i + 11 < n && matchesAttackAnimBody(p + i)
             && p[i + 5] == 0x54000085u)
            || ((p[i] & 0xffc003ffu) == 0xbd400021u && i + 8 < n && matchesAttackAnimFcselBody(p + i))) {
            bareAttackGetters.push_back(range.start + i * 4);
        }
        if ((p[i] & 0x7fc00000u) == 0x52800000u) {
            auto const half = (p[i] >> 5) & 0xffffu;
            auto const shift = (p[i] & (1u << 21)) ? 16u : 0u;
            if (!shift && !(p[i] >> 31)) {
                switch (half) {
                case fallFlyHash & 0xffffu: collectPoseCalls(ctx, p, n, i, fallFlyHash, clearTicks, fallFly); break;
                case movementHash & 0xffffu: collectPoseCalls(ctx, p, n, i, movementHash, 0, movement); break;
                case itemHash & 0xffffu: collectPoseCalls(ctx, p, n, i, itemHash, clearItem, item); break;
                }
            }
            bool const ground = half == ((kOnGroundFlagHash >> shift) & 0xffffu);
            if ((ground || half == ((kBobScale >> shift) & 0xffffu))
                && hasAnimationConstant(p + i, std::min<size_t>(n - i, 17), ground ? kOnGroundFlagHash : kBobScale)) {
                auto const pc = range.start + i * 4;
                auto const [fn, end] = img.funcBounds(pc);
                if (fn <= pc && pc < end) (ground ? groundFns : bobFns).insert(fn);
            }
        }
        if (p[i] == 0x91002000u && i + 1 < n) { // add x0, x0, #8; b <EntityContext helper>
            auto const br = decBBl(p[i + 1], range.start + (i + 1) * 4);
            if (br && !br->isBl && img.isText(br->target)) contextTargets.insert(br->target);
        }
        if ((p[i] & 0xffffffe0u) != (0x52800000u | ((hash & 0xffffu) << 5)) || !loadsHash(p, n, i, hash)) continue;
        auto const pc = range.start + i * 4;
        auto const [fn, end] = img.funcBounds(pc);
        if (fn > pc || end <= pc) continue;
        auto const limit = std::min(n, i + std::min<size_t>(128, (end - pc) / 4));
        bool context = false, access = false;
        for (size_t j = i - std::min({i, size_t(16), size_t((pc - fn) / 4)}); j < limit; ++j) {
            if (auto ld = decLdrXUimm(p[j]); ld && ld->rn != 31 && ld->off <= 0x30) context = true;
            if (j > i && (arm64decode::isBl(p[j]) || (p[j] & 0xffe00c00u) == 0xf8600800u)) access = true;
        }
        if (!context || !access) continue;
        lookup = true;
        collectItemLayout(p, limit, i, layouts);
    }
    auto& anchors = ctx.out;
    std::erase_if(overlayCands, [&](uintptr_t fn) {
        auto const [size, code, count] = img.getFuncInsns(fn, 0x1000 / 4);
        if (size != count * 4) return true;
        for (size_t i = 0; i < count; ++i) {
            auto const br = decBrBlr(code[i]);
            if (br && br->isBlr && virtualSlot(code, i) == 0x180 / 8) return false;
        }
        return true;
    });
    if (overlayCands.size() > 1 && anchors.fullScreenEffectRendererRenderVa) {
        std::set<uintptr_t> fsHelpers;
        for (auto callee : renderCallees(img, anchors.fullScreenEffectRendererRenderVa)) {
            if (img.funcSize(callee) >= 0x200) fsHelpers.insert(callee);
        }
        if (!fsHelpers.empty()) {
            std::set<uintptr_t> shared;
            for (auto fn : overlayCands) {
                for (auto callee : renderCallees(img, fn)) {
                    if (fsHelpers.count(callee)) {
                        shared.insert(fn);
                        break;
                    }
                }
            }
            if (!shared.empty()) overlayCands = std::move(shared);
        }
    }
    unique("itemInHandRendererOverlayRenderVa", overlayCands, anchors.itemInHandRendererOverlayRenderVa);
    resolveEffects(ctx, effectArgs, unique);
    {
        std::set<int32_t> durationOffs;
        if (anchors.actorGetEffectVa) {
            for (auto const& [target, getterVa, off] : effectDurationCands) {
                if (target != anchors.actorGetEffectVa || off <= 0) continue;
                auto const [ap, an] = img.getInsns(getterVa + 8u, 0x20u / 4u);
                bool hasCmnSentinel = false;
                for (size_t m = 0; m + 1u < an; ++m) {
                    auto const ld = decLdrWUimm(ap[m]);
                    if (ld && ld->rn == 0 && ld->rt < 31 && ld->off == off
                        && (ap[m + 1u] & 0xFFFFFC1Fu) == 0x3100041Fu
                        && ((ap[m + 1u] >> 5) & 0x1Fu) == ld->rt) {
                        hasCmnSentinel = true;
                        break;
                    }
                }
                if (hasCmnSentinel) durationOffs.insert(off);
            }
        }
        if (durationOffs.size() == 1) {
            anchors.mobEffectDurationOff = *durationOffs.begin();
        } else {
            anchors.mobEffectDurationOff = -1;
            anchors.notes.emplace_back("mobEffectDurationOff: expected 1 offset, got "
                                       + std::to_string(durationOffs.size()));
        }
    }
    if (anchors.itemInHandRendererOverlayRenderVa) {
        auto const [size, code, count] = img.getFuncInsns(anchors.itemInHandRendererOverlayRenderVa, 0x1000 / 4);
        if (size == count * 4 && code && count > 0) {
            if (anchors.actorGetDimensionBlockSourceVa) {
                std::set<uintptr_t> cameraPosCands;
                for (size_t i = 0; i < count; ++i) {
                    if (!arm64decode::isBl(code[i])) continue;
                    auto const pc   = anchors.itemInHandRendererOverlayRenderVa + i * 4;
                    auto const call = decBBl(code[i], pc);
                    if (!call || !call->isBl || img.resolveVeneer(call->target) != anchors.actorGetDimensionBlockSourceVa)
                        continue;
                    size_t const callEnd = std::min(count, i + 10u);
                    for (size_t j = i + 1u; j < callEnd; ++j) {
                        if (!arm64decode::isBl(code[j])) continue;
                        auto const tgtBr = decBBl(code[j], anchors.itemInHandRendererOverlayRenderVa + j * 4);
                        if (!tgtBr || !tgtBr->isBl) continue;
                        uintptr_t const tgt = img.resolveVeneer(tgtBr->target);
                        if (!img.isText(tgt) || !ctx.concreteEntry(tgt)) continue;
                        bool         hasStp   = false;
                        bool         hasStr   = false;
                        size_t const storeEnd = std::min(count, j + 5u);
                        for (size_t k = j + 1u; k < storeEnd; ++k) {
                            if (arm64decode::isBl(code[k]) || decBrBlr(code[k])) break;
                            // stp s0, s1, [sp, #imm7*4] (opc=00, V=1, L=0, Rt2=1, Rn=31, Rt=0)
                            if ((code[k] & 0xFFC07FFFu) == 0x2D0007E0u) hasStp = true;
                            if (auto const st = decStrSUimm(code[k]); st && st->rt == 2 && st->rn == 31) hasStr = true;
                        }
                        if (hasStp && hasStr) {
                            cameraPosCands.insert(tgt);
                            break;
                        }
                    }
                }
                unique("vanillaOffsetGetCameraPosVa", cameraPosCands, anchors.vanillaOffsetGetCameraPosVa);
            }
            if (anchors.vtableLocalPlayer && anchors.vtableRemotePlayer) {
                constexpr uint32_t kOnFireComponentHash = 0x7e613ff3u;
                auto const&        lpSlots              = ctx.getSlots("LocalPlayer");
                auto const&        rpSlots              = ctx.getSlots("RemotePlayer");
                std::set<uintptr_t> onFireCands;
                std::set<int>       seenSlots;
                auto const          readSlotFn = [&](uintptr_t vt, uintptr_t slotOff) -> uintptr_t {
                    uintptr_t const addr = mc::stripTag(vt) + slotOff;
                    if (addr < img.relroRange.start || addr > img.relroRange.end
                        || img.relroRange.end - addr < sizeof(uint64_t)) {
                        return 0;
                    }
                    return img.resolveVeneer(mc::stripTag(img.readRelroU64(addr)));
                };
                for (size_t i = 0; i < count; ++i) {
                    auto const br = decBrBlr(code[i]);
                    if (!br || !br->isBlr) continue;
                    int const slot = virtualSlot(code, i);
                    if (slot < 0 || !seenSlots.insert(slot).second) continue;
                    if ((anchors.lpSlotCount > 0 && slot >= anchors.lpSlotCount)
                        || (!lpSlots.empty() && static_cast<size_t>(slot) >= lpSlots.size())
                        || (!rpSlots.empty() && static_cast<size_t>(slot) >= rpSlots.size())) {
                        continue;
                    }
                    uintptr_t const slotOff = static_cast<uintptr_t>(slot) * sizeof(uintptr_t);
                    uintptr_t const lpFn    = readSlotFn(anchors.vtableLocalPlayer, slotOff);
                    uintptr_t const rpFn    = readSlotFn(anchors.vtableRemotePlayer, slotOff);
                    if (!lpFn || lpFn != rpFn || !img.isText(lpFn) || !ctx.concreteEntry(lpFn)) continue;
                    auto const [fnSize, fnCode, fnCount] = img.getFuncInsns(lpFn, 0x200u / 4);
                    if (fnCode && fnCount > 0 && fnSize == fnCount * 4
                        && hasImm32Insn(fnCode, fnCount, kOnFireComponentHash)) {
                        onFireCands.insert(lpFn);
                    }
                }
                unique("actorIsOnFireVa", onFireCands, anchors.actorIsOnFireVa);
            }
        }
    }
    unique("levelRendererPlayerGetFovWithoutGameplayVa", fovFns, anchors.levelRendererPlayerGetFovWithoutGameplayVa);
    unique("fallFlyTicksAssureVa", fallFly.assure, anchors.fallFlyTicksAssureVa);
    unique("fallFlyTicksEmplaceRawVa", fallFly.emplace, anchors.fallFlyTicksEmplaceRawVa,
           anchors.fallFlyTicksAssureVa != 0);
    unique("itemInUseTicksDuringMovementAssureVa", movement.assure, anchors.itemInUseTicksDuringMovementAssureVa);
    unique("itemInUseAssureVa", item.assure, anchors.itemInUseAssureVa);
    unique("itemInUseEmplaceRawVa", item.emplace, anchors.itemInUseEmplaceRawVa, anchors.itemInUseAssureVa != 0);
    resolveHudTouchControls(ctx, elementArgs);
    resolveEntityStatusFlags(ctx, contextTargets);
    resolveMobSwing(ctx, attackGetters, bareAttackGetters, swingTicks, hoistedSwingTicks);
    resolveOnGroundSetFlag(ctx, groundFns);
    resolveItemInHandOffsets(ctx);
    resolveBobView(ctx, bobFns);
    if (!lookup) return;
    ctx.out.itemInUseTypeHash = hash;
    constexpr std::string_view storage = "N4entt13basic_storageI18ItemInUseComponent";
    auto const names = img.findRodataCstrSubstr(storage);
    RodataExactCache cache;
    for (auto const& [va, name] : names) {
        if (name.starts_with(storage)) cache[name].push_back(va);
    }
    std::set<ItemLayout> storageLayouts;
    for (auto const& [name, hits] : cache) {
        for (auto const& vt : img.resolvePrimaryVtable(name, &cache, false)) {
            for (auto fn : vt.slots) {
                if (!ctx.concreteEntry(fn)) continue;
                auto const [sz, code, count] = img.getFuncInsns(fn, 256);
                collectItemLayout(code, count, 0, storageLayouts);
            }
        }
    }
    if (!storageLayouts.empty()) {
        if (layouts.empty()) layouts = std::move(storageLayouts);
        else std::erase_if(layouts, [&](auto const& entry) { return !storageLayouts.count(entry); });
    }
    auto& out = ctx.out;
    if (layouts.size() == 1)
        std::tie(out.itemInUsePayloadOff, out.itemInUseStride, out.itemInUseItemOff, out.itemInUseDurationOff) =
            *layouts.begin();
}

int32_t extractLrMemberOff(RuntimeImage const& img, uintptr_t getter) {
    if (!img.isText(getter) || img.isPltStub(getter)) return -1;
    auto const [bytes, p, n] = img.getFuncInsns(getter, 40);
    if (!n || bytes != n * 4 || n > 40) return -1;
    std::array<bool, 32> isSelf{};
    isSelf[0] = true;
    std::set<int32_t> offs;
    for (size_t i = 0; i < n; ++i) {
        auto const w = p[i];
        if (auto const ld = decLdrXUimm(w)) {
            if (ld->rn < 31 && isSelf[ld->rn] && ld->off >= 0x200 && ld->off <= 0x600) offs.insert(ld->off);
            if (ld->rt < 31) isSelf[ld->rt] = false;
        } else if (auto const ad = decAddXUimm(w)) {
            if (ad->rn < 31 && isSelf[ad->rn] && ad->imm >= 0x200 && ad->imm <= 0x600) offs.insert(ad->imm);
            if (ad->rd < 31) isSelf[ad->rd] = false;
        } else if (auto const mv = decMovXReg(w)) {
            if (mv->dst < 31) isSelf[mv->dst] = mv->src < 31 ? isSelf[mv->src] : false;
        } else if (arm64decode::isBl(w) || decBrBlr(w)) {
            return -1;
        } else {
            for (uint32_t reg = 0; reg < 31; ++reg) {
                if (isSelf[reg] && overwritesReg(w, reg)) isSelf[reg] = false;
            }
        }
        if (w == kInsnRet) break;
    }
    return offs.size() == 1 ? *offs.begin() : -1;
}

int32_t resolveLrOffFromClear(RuntimeImage const& img, uintptr_t clearVa) {
    if (!img.isText(clearVa) || img.isPltStub(clearVa)) return -1;
    auto const callers = img.findBranchCallersBatch({clearVa});
    std::vector<uintptr_t> callPcs, veneers;
    if (auto it = callers.find(clearVa); it != callers.end()) {
        for (auto const& hit : it->second) {
            if (hit.isBl) callPcs.push_back(hit.pc);
            else if (img.resolveVeneer(hit.pc) == clearVa) veneers.push_back(hit.pc);
        }
    }
    if (!veneers.empty()) {
        for (auto const& [vPc, vHits] : img.findBranchCallersBatch(veneers)) {
            (void)vPc;
            for (auto const& hit : vHits) {
                if (hit.isBl) callPcs.push_back(hit.pc);
            }
        }
    }
    std::set<int32_t> offs;
    for (uintptr_t callPc : callPcs) {
        auto const fnStart = img.funcBounds(callPc).first;
        if (!img.isText(fnStart) || callPc <= fnStart) continue;
        uint32_t curReg = 0;
        size_t const maxBack = std::min<size_t>(8u, static_cast<size_t>((callPc - fnStart) / 4u));
        for (size_t k = 1u; k <= maxBack; ++k) {
            uintptr_t const pc = callPc - k * 4u;
            auto const [wPtr, wCnt] = img.getInsns(pc, 1u);
            if (wCnt != 1u) break;
            uint32_t const w = wPtr[0];
            if (curReg == 0u) {
                if (auto const mv = decMovXReg(w); mv && mv->dst == 0u && mv->src >= 19u && mv->src <= 28u) {
                    curReg = mv->src;
                    continue;
                }
                if (auto const b = decBBl(w, pc); b && b->isBl) {
                    auto const off = extractLrMemberOff(img, img.resolveCallTarget(b->target));
                    if (off >= 0) offs.insert(off);
                    break;
                }
            }
            if (auto const ld = decLdrXUimm(w);
                ld && ld->rt == curReg && ld->rn >= 19u && ld->rn <= 28u && ld->off >= 0x200 && ld->off <= 0x600) {
                offs.insert(ld->off);
                break;
            }
            if (decBBl(w, pc) || decBrBlr(w)) break;
        }
    }
    return offs.size() == 1 ? *offs.begin() : -1;
}

void resolveParticleRender(RuntimeImage const& img, AndroidGameAnchors& out) {
    uintptr_t const render = out.lrcRenderVa;
    if (!img.isText(render)) return;
    auto const [size, code, count] = img.getFuncInsns(render, img.funcSize(render) / 4);
    if (!count || size != count * 4) return;
    auto executable = [&](uintptr_t va) {
        return !(va & 3u) && img.isText(va) && !img.isPltStub(va) && img.funcBounds(va).first == va;
    };

    // Decode references locally: the profiler initialization blocks are sometimes outlined
    // at the end of render, with a backwards B to the actual pass construction.
    std::vector<size_t> oldSites, newSites;
    std::vector<uintptr_t> operators(count);
    for (size_t i = 0; i < count; ++i) {
        auto const page = decAdrp(code[i], render + i * 4);
        if (!page) continue;
        for (size_t j = i + 1; j < count && j <= i + 16; ++j) {
            auto const add = decAddXUimm(code[j]);
            if (!add || add->rn != page->rd) continue;
            uintptr_t const va = page->page + add->imm;
            if (img.isRodata(va)) {
                auto const label = img.readRodataCstr(va);
                if (label == "Level renderer camera - Render particles (old)") oldSites.push_back(j);
                if (label == "Level renderer camera - Render particles (new)") newSites.push_back(j);
            }
            // libc++ __function::__func address point: six virtuals before operator().
            if (!(va & 7u) && va >= img.relroRange.start && va < img.relroRange.end && img.relroRange.end - va >= 0x38
                && img.isVtableSlotStrict(img.readRelroU64(va)) && img.isVtableSlotStrict(img.readRelroU64(va + 8))) {
                auto const op = img.readRelroU64(va + 0x30);
                if (executable(op)) operators[j] = op;
            }
            if (add->rd == page->rd) break;
        }
    }
    auto pass = [&](std::vector<size_t> const& sites) -> uintptr_t {
        std::set<uintptr_t> candidates;
        for (size_t i : sites) {
            for (size_t step = 0; step < 128 && i < count; ++step) {
                if (operators[i]) {
                    candidates.insert(operators[i]);
                    break;
                }
                auto const b = decBBl(code[i], render + i * 4);
                if (b && !b->isBl) {
                    if (b->target < render || b->target >= render + size) break;
                    i = (b->target - render) / 4;
                } else if (code[i] == kInsnRet) break;
                else ++i;
            }
        }
        return candidates.size() == 1 ? *candidates.begin() : 0;
    };
    auto const oldOp = pass(oldSites), newOp = pass(newSites);
    if (!oldOp || !newOp || oldOp == newOp) return;

    struct Calls {
        Addresses           direct;
        std::set<uintptr_t> system;
        std::set<uintptr_t> renderCalls;
        std::set<uintptr_t> tails;
        std::vector<std::pair<uintptr_t, int32_t>> memberOffCalls;
    };
    auto inspect = [&](uintptr_t op) {
        Calls result;
        auto const [bytes, p, n] = img.getFuncInsns(op, 512);
        if (bytes != n * 4) return result;
        enum RegKind { Unknown, Self, CaptureCam, CaptureCtx, RetVal, MemberPtr, CamFieldAddr };
        std::array<bool, 32>    sysReg{};
        std::array<RegKind, 32> kind{};
        std::array<int32_t, 32> memberOff{};
        memberOff.fill(-1);
        kind[0] = Self;
        for (size_t i = 0; i < n; ++i) {
            auto const w = p[i];
            if (auto ld = decLdrXUimm(w)) {
                if (out.lrParticleSystemEngineOff >= 0 && ld->off == out.lrParticleSystemEngineOff) sysReg[ld->rt] = true;
                else if (sysReg[ld->rt]) sysReg[ld->rt] = false;
                if (ld->rt < 31) {
                    memberOff[ld->rt] = (ld->rn < 31 && kind[ld->rn] == MemberPtr
                                         && ld->off >= 0x200 && ld->off <= 0x600)
                                          ? ld->off
                                          : -1;
                    if (ld->rn < 31 && kind[ld->rn] == Self && ld->off == 8) kind[ld->rt] = CaptureCam;
                    else if (ld->rn < 31 && kind[ld->rn] == Self && ld->off == 0x10) kind[ld->rt] = CaptureCtx;
                    else if (ld->rn < 31 && (kind[ld->rn] == CaptureCam || kind[ld->rn] == MemberPtr))
                        kind[ld->rt] = MemberPtr;
                    else kind[ld->rt] = Unknown;
                }
            } else if (auto ld = decLdpXSigned(w)) {
                for (uint32_t rt : {ld->rt1, ld->rt2}) {
                    if (rt < 31) {
                        sysReg[rt] = false;
                        memberOff[rt] = -1;
                    }
                }
                if (ld->rn < 31 && kind[ld->rn] == Self && ld->off == 8) {
                    if (ld->rt1 < 31) kind[ld->rt1] = CaptureCam;
                    if (ld->rt2 < 31) kind[ld->rt2] = CaptureCtx;
                } else {
                    auto const next = (ld->rn < 31 && (kind[ld->rn] == CaptureCam || kind[ld->rn] == MemberPtr))
                                        ? MemberPtr
                                        : Unknown;
                    if (ld->rt1 < 31) kind[ld->rt1] = next;
                    if (ld->rt2 < 31) kind[ld->rt2] = next;
                }
            } else if (auto ad = decAddXUimm(w)) {
                if (ad->rd < 31) {
                    sysReg[ad->rd] = false;
                    memberOff[ad->rd] = -1;
                    kind[ad->rd]   = (ad->rn < 31 && kind[ad->rn] == CaptureCam) ? CamFieldAddr : Unknown;
                }
            } else if (auto mv = decMovXReg(w)) {
                if (mv->dst != 31) {
                    sysReg[mv->dst] = sysReg[mv->src];
                    memberOff[mv->dst] = (mv->src < 31) ? memberOff[mv->src] : -1;
                    kind[mv->dst]   = (mv->src < 31) ? kind[mv->src] : Unknown;
                }
            } else if (auto b = decBBl(w, op + i * 4)) {
                auto const target = img.resolveCallTarget(b->target);
                if (b->isBl) {
                    int32_t retOff = -1;
                    if (executable(target)) {
                        result.direct.push_back(target);
                        if (sysReg[0] && kind[1] == CaptureCtx) result.system.insert(target);
                        if (memberOff[0] >= 0 && kind[1] == CaptureCtx)
                            result.memberOffCalls.emplace_back(target, memberOff[0]);
                        if (kind[0] == MemberPtr) retOff = extractLrMemberOff(img, target);
                        if ((kind[0] == RetVal || kind[0] == MemberPtr) && kind[1] == CaptureCtx
                            && kind[2] == CamFieldAddr) {
                            result.renderCalls.insert(target);
                        }
                    }
                    std::fill_n(sysReg.begin(), 19, false);
                    std::fill_n(kind.begin(), 19, Unknown);
                    std::fill_n(memberOff.begin(), 19, -1);
                    kind[0] = RetVal;
                    memberOff[0] = retOff;
                } else if ((b->target < op || b->target >= op + bytes) && executable(target) && target != op) {
                    result.tails.insert(target);
                }
            } else if (auto const rbr = decBrBlr(w); rbr && rbr->isBlr) {
                std::fill_n(sysReg.begin(), 19, false);
                std::fill_n(kind.begin(), 19, Unknown);
                std::fill_n(memberOff.begin(), 19, -1);
                kind[0] = RetVal;
            } else {
                for (uint32_t reg = 0; reg < 31; ++reg) {
                    if (sysReg[reg] && overwritesReg(w, reg)) sysReg[reg] = false;
                    if (memberOff[reg] >= 0 && overwritesReg(w, reg)) memberOff[reg] = -1;
                    if (kind[reg] != Unknown && overwritesReg(w, reg)) kind[reg] = Unknown;
                }
            }
        }
        return result;
    };
    auto const legacy = inspect(oldOp), modern = inspect(newOp);
    std::set<uintptr_t> repeated;
    for (auto va : legacy.direct)
        if (std::count(legacy.direct.begin(), legacy.direct.end(), va) + legacy.tails.count(va) == 2) repeated.insert(va);
    if (repeated.size() != 1) return;
    out.particleEngineRenderVa = *repeated.begin();
    if (modern.system.size() == 1) out.particleSystemEngineRenderVa = *modern.system.begin();
    else if (modern.system.empty()) {
        std::set<uintptr_t> candidates;
        for (auto target : modern.renderCalls) {
            if (target != out.particleEngineRenderVa && executable(target)) candidates.insert(target);
        }
        if (candidates.size() == 1) out.particleSystemEngineRenderVa = *candidates.begin();
    }
    if (out.particleSystemEngineRenderVa == out.particleEngineRenderVa) out.particleSystemEngineRenderVa = 0;
    auto collectOff = [](auto const& calls, uintptr_t targetVa) -> int32_t {
        std::set<int32_t> offs;
        for (auto const& [t, off] : calls.memberOffCalls) {
            if (t == targetVa && off >= 0) offs.insert(off);
        }
        return offs.size() == 1 ? *offs.begin() : -1;
    };
    if (out.lrParticleEngineOff < 0) {
        int32_t off = collectOff(legacy, out.particleEngineRenderVa);
        if (off < 0) off = collectOff(modern, out.particleEngineRenderVa);
        if (off < 0) off = resolveLrOffFromClear(img, out.particleEngineClearVa);
        if (off >= 0) out.lrParticleEngineOff = off;
    }
    if (out.lrParticleSystemEngineOff < 0) {
        int32_t off = collectOff(modern, out.particleSystemEngineRenderVa);
        if (off < 0) off = resolveLrOffFromClear(img, out.particleSystemEngineClearVa);
        if (off >= 0) out.lrParticleSystemEngineOff = off;
    }

    // Identify the later custom pass by its call graph, independent of feature ID and lambda numbering.
    std::set<uintptr_t> custom;
    for (auto op : operators) {
        if (!op || op == oldOp || op == newOp) continue;
        auto const calls = inspect(op);
        if (calls.tails.size() != 1 || std::count(calls.direct.begin(), calls.direct.end(), out.particleEngineRenderVa) != 1)
            continue;
        auto const tail = *calls.tails.begin();
        if (tail != out.particleEngineRenderVa && tail != out.particleSystemEngineRenderVa) custom.insert(tail);
    }
    if (custom.size() == 1) out.particleEngineRenderCustomParticlesVa = *custom.begin();
}

uintptr_t adjacentRenderer(RuntimeImage const& img, uintptr_t render6) {
    auto const& starts = img.ehStarts;
    auto it = std::lower_bound(starts.begin(), starts.end(), render6);
    if (!render6 || it == starts.end() || *it != render6 || std::next(it) == starts.end()) return 0;
    auto const fn = *std::next(it);
    if (fn != img.funcBounds(render6).second || img.isPltStub(fn)) return 0;
    auto const [size, p, n] = img.getFuncInsns(fn, 0x200 / 4);
    if (size < 0x60 || size > 0x200 || n * 4 != size) return 0;
    for (size_t i = 0; i < n; ++i) {
        if (renderCall(img, fn, p, i)) return fn;
        if (auto br = decBrBlr(p[i]); br && br->isBlr && virtualSlot(p, i) >= 0) return fn;
    }
    return 0;
}

void resolveMapDataAnchors(
    ResolveContext&                                              ctx,
    uintptr_t                                                    mapPacketVptr,
    std::unordered_map<uintptr_t, Addresses> const&              refs
) {
    auto const& img = ctx.img;
    auto&       out = ctx.out;

    std::set<uintptr_t> mapPacketCtors;
    if (mapPacketVptr == 0) {
        out.notes.emplace_back(
            "mapItemSavedDataGetFullDataPacketVa/ColorsOff: ClientboundMapItemDataPacket vtable not unique"
        );
    } else if (auto it = refs.find(mapPacketVptr); it != refs.end()) {
        for (uintptr_t pc : it->second) {
            auto const [insns, cnt] = img.getInsns(pc, 28u);
            if (!insns || cnt < 2u) continue;
            auto const adrp = decAdrp(insns[0], pc);
            if (!adrp) continue;
            uint8_t vptrReg = 31u;
            size_t  addIdx  = 0u;
            for (size_t i = 1u; i < std::min<size_t>(cnt, 17u); ++i) {
                if (auto const add = decAddXUimm(insns[i]);
                    add && add->rn == adrp->rd
                    && (adrp->page + static_cast<uintptr_t>(add->imm)) == mapPacketVptr) {
                    vptrReg = add->rd;
                    addIdx  = i;
                    break;
                }
                if (overwritesReg(insns[i], adrp->rd)) break;
            }
            if (vptrReg == 31u) continue;
            bool         storesVptr = false;
            size_t const storeEnd   = std::min<size_t>(cnt, addIdx + 12u);
            for (size_t i = addIdx + 1u; i < storeEnd; ++i) {
                uint32_t const w = insns[i];
                if (auto const st = decStrXUimm(w);
                    st && st->rt == vptrReg && (st->rn == 0u || st->rn == 19u) && st->off == 0) {
                    storesVptr = true;
                    break;
                }
                if (w == kInsnRet || arm64decode::isBl(w) || decBrBlr(w) || overwritesReg(w, vptrReg)) break;
            }
            if (!storesVptr) continue;
            uintptr_t const fn = img.funcBounds(pc).first;
            if (fn != 0 && img.isText(fn) && !img.isPltStub(fn) && ctx.concreteEntry(fn)) {
                mapPacketCtors.insert(fn);
            }
        }
    }

    Addresses branchTargets;
    if (out.mapItemGetMapIdVa != 0) branchTargets.push_back(out.mapItemGetMapIdVa);
    for (uintptr_t ctor : mapPacketCtors) branchTargets.push_back(ctor);
    if (branchTargets.empty()) return;
    auto const branchCallers = img.findBranchCallersBatch(branchTargets);

    if (out.mapItemGetMapIdVa != 0) {
        std::set<int32_t>  slotCands;
        constexpr uint32_t kCalleeSavedMask = 0x1FF80000u; // x19..x28
        if (auto it = branchCallers.find(out.mapItemGetMapIdVa); it != branchCallers.end()) {
            for (auto const& hit : it->second) {
                if (!hit.isBl) continue;
                uintptr_t const fnEnd    = img.funcBounds(hit.pc).second;
                size_t          maxCount = 32u;
                if (fnEnd > hit.pc + 4u) {
                    maxCount = std::min<size_t>(maxCount, static_cast<size_t>((fnEnd - (hit.pc + 4u)) / 4u));
                }
                auto const [code, cnt] = img.getInsns(hit.pc + 4u, maxCount);
                if (!code || cnt == 0u) continue;
                uint32_t mapIdMask = 1u << 0; // return value in x0
                bool     wroteArg2 = false;
                for (size_t j = 0u; j < cnt; ++j) {
                    uint32_t const w = code[j];
                    if (w == kInsnRet) break;
                    if (auto const br = decBrBlr(w)) {
                        if (br->isBlr) {
                            if (!wroteArg2 && (mapIdMask & (1u << 1)) != 0u) {
                                int const slot = virtualSlot(code, j);
                                if (slot >= 32) slotCands.insert(slot);
                            }
                            mapIdMask &= kCalleeSavedMask;
                            wroteArg2  = false;
                            continue;
                        }
                        break; // tail-call br
                    }
                    if (auto const bt = decBBl(w, hit.pc + 4u + j * 4u)) {
                        if (bt->isBl) {
                            mapIdMask &= kCalleeSavedMask;
                            wroteArg2  = false;
                            continue;
                        }
                        break; // unconditional b
                    }
                    if (overwritesReg(w, 2)) wroteArg2 = true;
                    if (auto const mv = decMovXReg(w)) {
                        if (mv->dst < 31u) {
                            if (mv->src < 31u && (mapIdMask & (1u << mv->src)) != 0u) {
                                mapIdMask |= (1u << mv->dst);
                            } else {
                                mapIdMask &= ~(1u << mv->dst);
                            }
                        }
                        continue;
                    }
                    for (uint32_t reg = 0u; reg < 29u; ++reg) {
                        if ((mapIdMask & (1u << reg)) != 0u && overwritesReg(w, reg)) {
                            mapIdMask &= ~(1u << reg);
                        }
                    }
                    if (mapIdMask == 0u) break;
                }
            }
        }
        if (slotCands.size() == 1u) {
            out.levelGetMapSavedDataSlot = *slotCands.begin();
        } else {
            out.notes.push_back(
                "levelGetMapSavedDataSlot: expected 1 candidate, got " + std::to_string(slotCands.size())
            );
        }
    }

    if (mapPacketVptr != 0 && !mapPacketCtors.empty()) {
        std::set<uintptr_t> wrappers;
        for (uintptr_t ctor : mapPacketCtors) {
            auto it = branchCallers.find(ctor);
            if (it == branchCallers.end()) continue;
            for (auto const& hit : it->second) {
                if (!hit.isBl) continue;
                uintptr_t const wfn = img.funcBounds(hit.pc).first;
                if (wfn != 0 && img.isText(wfn) && !img.isPltStub(wfn) && ctx.concreteEntry(wfn)
                    && mapPacketCtors.count(wfn) == 0u) {
                    wrappers.insert(wfn);
                }
            }
        }

        std::unordered_map<uintptr_t, std::set<uintptr_t>> targetToWrappers;
        for (uintptr_t wfn : wrappers) {
            auto const [sz, ins, cnt] = img.getFuncInsns(wfn, 256u);
            (void)sz;
            if (!ins) continue;
            for (size_t i = 0u; i < cnt; ++i) {
                auto const bt = decBBl(ins[i], wfn + i * 4u);
                if (!bt || !bt->isBl) continue;
                uintptr_t const tgt = img.resolveVeneer(bt->target);
                if (mapPacketCtors.count(tgt) != 0u) break;
                if (!img.isText(tgt) || tgt != bt->target || img.isPltStub(tgt) || tgt == wfn) continue;
                targetToWrappers[tgt].insert(wfn);
            }
        }

        std::set<std::pair<uintptr_t, uintptr_t>> wrapperPairs;
        for (auto const& [tgt, ws] : targetToWrappers) {
            (void)tgt;
            if (ws.size() == 2u) {
                auto            it = ws.begin();
                uintptr_t const w1 = *it++;
                uintptr_t const w2 = *it;
                wrapperPairs.emplace(w1, w2);
            }
        }

        if (wrapperPairs.empty()) {
            out.notes.push_back("mapItemSavedDataGetFullDataPacketVa: no wrapper pair sharing fullCtor");
            return;
        }

        std::set<uintptr_t> allWrapperSet;
        for (auto const& [w1, w2] : wrapperPairs) {
            allWrapperSet.insert(w1);
            allWrapperSet.insert(w2);
        }
        std::vector<uintptr_t> const             allWrappers(allWrapperSet.begin(), allWrapperSet.end());
        auto const                               wCallers = img.findBranchCallersBatch(allWrappers);
        std::unordered_map<uintptr_t, uintptr_t> uniqueBlCaller;
        for (uintptr_t wfn : allWrappers) {
            std::set<uintptr_t> blCallerFns;
            if (auto it = wCallers.find(wfn); it != wCallers.end()) {
                for (auto const& hit : it->second) {
                    if (!hit.isBl) continue;
                    uintptr_t const cfn = img.funcBounds(hit.pc).first;
                    if (cfn != 0 && img.isText(cfn) && !img.isPltStub(cfn) && ctx.concreteEntry(cfn)) {
                        blCallerFns.insert(cfn);
                    }
                }
            }
            if (blCallerFns.size() == 1u) {
                uniqueBlCaller[wfn] = *blCallerFns.begin();
            }
        }
        std::set<std::pair<uintptr_t, uintptr_t>> packetFns;
        for (auto const& [w1, w2] : wrapperPairs) {
            auto const it1 = uniqueBlCaller.find(w1);
            auto const it2 = uniqueBlCaller.find(w2);
            if (it1 == uniqueBlCaller.end() || it2 == uniqueBlCaller.end()) continue;
            packetFns.emplace(it1->second, w1);
            packetFns.emplace(it2->second, w2);
        }

        std::set<std::pair<uintptr_t, int32_t>> fullDataCands;
        for (auto const& [cfn, wfn] : packetFns) {
            auto const [sz, ins, cnt] = img.getFuncInsns(cfn, 256u);
            (void)sz;
            if (!ins || cnt == 0u) continue;
            uint32_t                  selfMask = 1u << 0;
            std::array<uintptr_t, 32> adrpPage{};
            std::array<bool, 32>      hasAdrpPage{};
            std::array<uintptr_t, 32> rodataPtr{};
            int32_t                   x4SelfOff = -1;
            for (size_t i = 0u; i < cnt; ++i) {
                uint32_t const  w  = ins[i];
                uintptr_t const pc = cfn + i * 4u;
                if (auto const bt = decBBl(w, pc); bt && bt->isBl) {
                    if (img.resolveVeneer(bt->target) == wfn) {
                        uintptr_t const x7Va = rodataPtr[7];
                        if (x7Va != 0 && img.isRodata(x7Va) && img.isReadableAddr(x7Va, sizeof(int32_t))
                            && x4SelfOff > 0) {
                            int32_t x7Val = 0;
                            std::memcpy(&x7Val, reinterpret_cast<void const*>(x7Va), sizeof(x7Val));
                            if (x7Val == 128) {
                                fullDataCands.emplace(cfn, x4SelfOff);
                            }
                        }
                        break;
                    }
                    selfMask &= 0x1FF80000u;
                    for (uint32_t r = 0u; r < 19u; ++r) {
                        hasAdrpPage[r] = false;
                        rodataPtr[r]   = 0;
                    }
                    x4SelfOff = -1;
                    continue;
                }
                if (auto const br = decBrBlr(w)) {
                    if (br->isBlr) {
                        selfMask &= 0x1FF80000u;
                        for (uint32_t r = 0u; r < 19u; ++r) {
                            hasAdrpPage[r] = false;
                            rodataPtr[r]   = 0;
                        }
                        x4SelfOff = -1;
                    }
                    continue;
                }
                if (auto const adrp = decAdrp(w, pc)) {
                    if (adrp->rd < 31u) {
                        adrpPage[adrp->rd]    = adrp->page;
                        hasAdrpPage[adrp->rd] = true;
                        rodataPtr[adrp->rd]   = 0;
                        selfMask             &= ~(1u << adrp->rd);
                        if (adrp->rd == 4u) x4SelfOff = -1;
                    }
                    continue;
                }
                if (auto const add = decAddXUimm(w)) {
                    if (add->rd < 31u) {
                        if (add->rn < 31u && hasAdrpPage[add->rn]) {
                            rodataPtr[add->rd]   = adrpPage[add->rn] + static_cast<uintptr_t>(add->imm);
                            hasAdrpPage[add->rd] = false;
                        } else {
                            rodataPtr[add->rd]   = 0;
                            hasAdrpPage[add->rd] = false;
                        }
                        if (add->rd == 4u) {
                            if (add->rn < 31u && (selfMask & (1u << add->rn)) != 0u && add->imm > 0) {
                                x4SelfOff = add->imm;
                            } else {
                                x4SelfOff = -1;
                            }
                        }
                        selfMask &= ~(1u << add->rd);
                    }
                    continue;
                }
                if (auto const mv = decMovXReg(w)) {
                    if (mv->dst < 31u) {
                        if (mv->src < 31u && (selfMask & (1u << mv->src)) != 0u) {
                            selfMask |= (1u << mv->dst);
                        } else {
                            selfMask &= ~(1u << mv->dst);
                        }
                        rodataPtr[mv->dst]   = (mv->src < 31u) ? rodataPtr[mv->src] : 0;
                        hasAdrpPage[mv->dst] = (mv->src < 31u) ? hasAdrpPage[mv->src] : false;
                        if (mv->dst == 4u) x4SelfOff = -1;
                    }
                    continue;
                }
                for (uint32_t r = 0u; r < 29u; ++r) {
                    if (overwritesReg(w, r)) {
                        selfMask       &= ~(1u << r);
                        hasAdrpPage[r]  = false;
                        rodataPtr[r]    = 0;
                        if (r == 4u) x4SelfOff = -1;
                    }
                }
            }
        }
        if (fullDataCands.size() == 1u) {
            out.mapItemSavedDataGetFullDataPacketVa = fullDataCands.begin()->first;
            out.mapItemSavedDataColorsOff           = fullDataCands.begin()->second;
        } else {
            out.notes.push_back(
                "mapItemSavedDataGetFullDataPacketVa/ColorsOff: expected 1 candidate, got "
                + std::to_string(fullDataCands.size())
            );
        }
    }
}

void resolveScreenAndObserver(ResolveContext& ctx) {
    auto const& img = ctx.img;
    auto& out = ctx.out;
    auto unique = [&](char const* name, std::set<uintptr_t> const& targets, uintptr_t& va, bool ready = true) {
        va = ready && targets.size() == 1 ? *targets.begin() : 0;
        if (!va) {
            auto note = std::string(name) + ": expected 1 target, got " + std::to_string(targets.size());
            if (!ready) note += "; prerequisite assure target unresolved";
            out.notes.push_back(std::move(note));
        }
    };
    constexpr std::string_view render = "Game play screen - Render";
    constexpr std::string_view workaround = "Game Play Screen - Render 1st person objects workaround";
    constexpr std::string_view skin = "variable.use_blinking_animation";
    constexpr std::string_view mesh = "Fullscreen Effect Mesh", opacity = "opacity_override", mapId = "map_uuid";
    constexpr std::string_view onScreenEffect    = "on_screen_effect";
    constexpr std::string_view vignette          = "19HudVignetteRenderer";
    constexpr std::string_view uiRenderCtx       = "24MinecraftUIRenderContext";
    constexpr std::string_view perspectiveLocked = "commands.camera.perspective.locked";
    constexpr std::string_view mapPacket         = "28ClientboundMapItemDataPacket";
    auto cache = img.findRodataCstrTailBatch(
        {render, workaround, skin, mesh, opacity, mapId, onScreenEffect, vignette, "16InGamePlayScreen",
         uiRenderCtx, perspectiveLocked, mapPacket}
    );
    Addresses targets;
    for (auto key : {render, workaround, skin, mesh, opacity, mapId, onScreenEffect, perspectiveLocked}) {
        auto& hits = cache[key];
        if (key == render || key == workaround) {
            Addresses scopes;
            for (auto va : hits) {
                for (auto ref : img.findRelroRefs(va)) {
                    for (uintptr_t delta : {0u, 8u, 16u}) {
                        if (ref >= delta) scopes.push_back(ref - delta);
                    }
                }
            }
            hits.insert(hits.end(), scopes.begin(), scopes.end());
        }
        targets.insert(targets.end(), hits.begin(), hits.end());
    }
    uintptr_t mapPacketVptr = 0;
    {
        auto const mapPacketTables = img.resolvePrimaryVtable(mapPacket, &cache, false);
        if (mapPacketTables.size() == 1u && mapPacketTables.front().vtable != 0) {
            mapPacketVptr = mapPacketTables.front().vtable;
            targets.push_back(mapPacketVptr);
        }
    }
    auto const refs = img.findAdrpAddXrefsBatch(targets);
    auto references = [&](std::string_view key) {
        Addresses pcs;
        for (auto va : cache.at(key)) {
            if (auto it = refs.find(va); it != refs.end()) pcs.insert(pcs.end(), it->second.begin(), it->second.end());
        }
        return pcs;
    };
    auto functions = [&](std::string_view key, size_t minSize, size_t maxSize) {
        std::set<uintptr_t> result;
        for (auto pc : references(key)) {
            auto const [fn, end] = img.funcBounds(pc);
            if (fn <= pc && pc < end && end - fn >= minSize && end - fn <= maxSize && img.isText(fn)
                && !img.isPltStub(fn) && std::binary_search(img.ehStarts.begin(), img.ehStarts.end(), fn))
                result.insert(fn);
        }
        return result;
    };
    auto const meshRefs = references(mesh);
    auto fullScreen = functions(mesh, 0x400, 0x1500);
    if (fullScreen.size() > 1) {
        std::set<uintptr_t> multi;
        for (auto fn : fullScreen) {
            auto const count = std::count_if(meshRefs.begin(), meshRefs.end(), [&](uintptr_t pc) {
                return img.funcBounds(pc).first == fn;
            });
            if (count >= 2) multi.insert(fn);
        }
        if (!multi.empty()) fullScreen = std::move(multi);
    }
    if (fullScreen.size() > 1) {
        std::set<uintptr_t> narrowed;
        for (auto fn : fullScreen) {
            auto const [size, p, n] = img.getFuncInsns(fn, 0x1500 / 4);
            bool hasHalf = false, hasScoping = false;
            for (size_t i = 0; i < n; ++i) {
                if ((p[i] & 0xffffffe0u) == 0x1e2c1000u       // fmov sD, #0.5
                    || (p[i] & 0xffffffe0u) == 0x52a7e000u    // movz wD, #0x3f00, lsl #16
                    || (p[i] & 0xffffffe0u) == 0x72a7e000u) { // movk wD, #0x3f00, lsl #16
                    hasHalf = true;
                }
                if (auto const target = renderCall(img, fn, p, i); target && scopingPredicate(img, target)) {
                    hasScoping = true;
                }
            }
            if (size >= 0x800 && hasHalf && hasScoping) narrowed.insert(fn);
        }
        if (!narrowed.empty()) fullScreen = std::move(narrowed);
    }
    unique("fullScreenEffectRendererRenderVa", fullScreen, out.fullScreenEffectRendererRenderVa);
    auto hud = functions(opacity, 0x300, 0x1000);
    auto const tables = img.resolvePrimaryVtable(vignette, &cache, false);
    if (tables.size() == 1 && !tables.front().slots.empty()) {
        auto const& slots = tables.front().slots;
        std::erase_if(hud, [&](uintptr_t fn) { return std::find(slots.begin(), slots.end(), fn) == slots.end(); });
    }
    unique("hudVignetteRendererRenderVa", hud, out.hudVignetteRendererRenderVa);
    resolveClientScreenMetrics(ctx);
    resolveUiRenderContextFillRectSlot(ctx, cache);
    {
        std::set<uintptr_t> togglePerspectiveCands;
        Addresses           exactLockedVas;
        for (auto va : cache.at(perspectiveLocked)) {
            if (auto const str = img.readRodataCstr(va); str && *str == perspectiveLocked) exactLockedVas.push_back(va);
        }
        if (exactLockedVas.size() == 1) {
            auto const va = exactLockedVas.front();
            if (auto const it = refs.find(va); it != refs.end() && it->second.size() == 1) {
                uintptr_t const xpc = it->second.front();
                auto const [fn, end] = img.funcBounds(xpc);
                if (fn && fn <= xpc && xpc < end && img.isText(fn) && !img.isPltStub(fn) && ctx.concreteEntry(fn)) {
                    togglePerspectiveCands.insert(fn);
                }
            }
        }
        unique("togglePerspectiveVa", togglePerspectiveCands, out.togglePerspectiveVa);
    }
    auto maps = functions(mapId, 0x20, 0xa0);
    std::erase_if(maps, [&](uintptr_t fn) {
        auto const [size, p, n] = img.getFuncInsns(fn);
        if (size != n * 4 || std::find(p, p + n, 0x52800102u) == p + n) return true; // mov w2,#8
        bool invalid = false;
        for (size_t i = 0; i < n; ++i) {
            if (p[i] == 0x92800000u) invalid = true; // mov x0,#-1
            else if (invalid && p[i] == kInsnRet) return false;
            else if (overwritesReg(p[i], 0) || decBBl(p[i], fn + 4 * i) || decBrBlr(p[i])) invalid = false;
        }
        return true;
    });
    unique("mapItemGetMapIdVa", maps, out.mapItemGetMapIdVa);
    resolveMapDataAnchors(ctx, mapPacketVptr, refs);
    std::set<uintptr_t> onScreenCands;
    auto const onScreenCtors = functions(onScreenEffect, 0x20, 0x20000);
    if (onScreenCtors.size() == 1) {
        auto const ctor = *onScreenCtors.begin();
        auto const& starts = img.ehStarts;
        auto const it = std::lower_bound(starts.begin(), starts.end(), ctor);
        if (it != starts.end() && *it == ctor && std::next(it) != starts.end()) {
            auto const nextFn = *std::next(it);
            if (nextFn == img.funcBounds(ctor).second && ctx.concreteEntry(nextFn)) {
                auto const [size, code, count] = img.getFuncInsns(nextFn, 0x180 / 4);
                if (size >= 0x80 && size <= 0x180 && size == count * 4) {
                    bool hasMov78NearBl = false;
                    for (size_t i = 0; i < count && !hasMov78NearBl; ++i) {
                        if (code[i] != 0x52800f01u) continue; // mov w1, #0x78
                        auto const limit = std::min(count, i + 5);
                        for (size_t j = i + 1; j < limit; ++j) {
                            if (arm64decode::isBl(code[j])) {
                                hasMov78NearBl = true;
                                break;
                            }
                            if (overwritesReg(code[j], 1) || decBBl(code[j], nextFn + j * 4) || decBrBlr(code[j])
                                || code[j] == kInsnRet) {
                                break;
                            }
                        }
                    }
                    if (hasMov78NearBl) onScreenCands.insert(nextFn);
                }
            }
        }
    }
    unique("onScreenEffectRenderVa", onScreenCands, out.onScreenEffectRenderVa);
    auto const screens = img.resolvePrimaryVtable("16InGamePlayScreen", &cache, false);
    Addresses const empty;
    auto const& igpsSlots = screens.size() == 1 ? screens.front().slots : empty;
    resolveHands(ctx, igpsSlots, references(render), references(workaround));
    resolveCameraRoll(ctx);
    resolveFrameAlpha(ctx, igpsSlots);
    resolveParticleRender(img, ctx.out);
    resolveObserverSkin(ctx, references(skin), observerHandler(ctx, "Dispatcher_PlayerSkinPacket"));
    resolveInventory(ctx, observerHandler(ctx, "Dispatcher_PlayerHotbarPacket"), ctx.getSlots("Inventory"));
    resolveGameType(ctx, observerHandler(ctx, "Dispatcher_SetPlayerGameTypePacket"));
    resolveItemInUseAndVisibility(ctx, unique);
}

} // namespace

void resolveEntityRenderAnchors(ResolveContext& ctx) {
    resolveScreenAndObserver(ctx);
    auto&       img                     = ctx.img;
    auto&       out                     = ctx.out;
    auto const& acSlots                 = ctx.getSlots("Actor");
    auto const& hitsNoRendererFound     = ctx.hitsNoRendererFound;
    auto const& cnhHandleAddItemActorVa = ctx.cnhHandleAddItemActorVa;

    // A5.4) Entity render & live pose (ActorRenderDispatcher::render6/5/3, Actor::getSpatialNetworkData)
    {
        auto const          ardXrefs = ctx.collectXrefs(hitsNoRendererFound);
        std::set<uintptr_t> r6Fns;
        for (uintptr_t xpc : ardXrefs) {
            uintptr_t const fn = img.funcBounds(xpc).first;
            if (img.isText(fn) && !img.isPltStub(fn)) {
                r6Fns.insert(fn);
            }
        }
        if (r6Fns.size() > 1u && out.vtableActorRenderDispatcher != 0) {
            auto const& ardSlots = ctx.getSlots("ActorRenderDispatcher");
            uintptr_t   ardMin   = UINTPTR_MAX;
            uintptr_t   ardMax   = 0;
            for (uintptr_t sfn : ardSlots) {
                if (img.isText(sfn) && !img.isPltStub(sfn)) {
                    ardMin = std::min(ardMin, sfn);
                    ardMax = std::max(ardMax, sfn);
                }
            }
            if (ardMin <= ardMax) {
                uintptr_t const     lo = (ardMin > 0x60000u) ? (ardMin - 0x60000u) : img.textRange.start;
                uintptr_t const     hi = ardMax + 0x60000u;
                std::set<uintptr_t> narrowed;
                for (uintptr_t fn : r6Fns) {
                    if (fn >= lo && fn <= hi) narrowed.insert(fn);
                }
                if (!narrowed.empty()) r6Fns = std::move(narrowed);
            }
        }
        if (r6Fns.size() == 1u) {
            uintptr_t const render6            = *r6Fns.begin();
            out.actorRenderDispatcherRender6Va = render6;

            std::set<uintptr_t> bCallers;
            std::set<uintptr_t> blCallers;
            auto                scanRender6Callers = [&](uintptr_t rangeLo, uintptr_t rangeHi) {
                if (rangeLo < img.textRange.start) rangeLo = img.textRange.start;
                if (rangeHi > img.textRange.end) rangeHi = img.textRange.end;
                if (rangeLo >= rangeHi) return;
                auto const*  words = reinterpret_cast<uint32_t const*>(rangeLo);
                size_t const count = static_cast<size_t>((rangeHi - rangeLo) / 4u);
                for (size_t i = 0u; i < count; ++i) {
                    uintptr_t const pc = rangeLo + i * 4u;
                    auto const      br = decBBl(words[i], pc);
                    if (!br || br->target != render6) continue;
                    uintptr_t const cfn = img.funcBounds(pc).first;
                    if (!img.isText(cfn) || img.isPltStub(cfn) || cfn == render6) continue;
                    if (br->isBl) {
                        blCallers.insert(cfn);
                    } else {
                        bCallers.insert(cfn);
                    }
                }
            };
            uintptr_t const nearLo = (render6 > 0x40000u) ? (render6 - 0x40000u) : img.textRange.start;
            uintptr_t const nearHi = render6 + 0x40000u;
            scanRender6Callers(nearLo, nearHi);
            if (bCallers.empty()) {
                std::set<uintptr_t> savedBl = std::move(blCallers);
                blCallers.clear();
                scanRender6Callers(img.textRange.start, img.textRange.end);
                if (!savedBl.empty()) {
                    blCallers = std::move(savedBl);
                }
            } else if (blCallers.empty()) {
                std::set<uintptr_t> savedB = std::move(bCallers);
                bCallers.clear();
                scanRender6Callers(img.textRange.start, img.textRange.end);
                bCallers = std::move(savedB);
            }
            if (blCallers.size() == 1u) {
                out.actorRenderDispatcherRender3Va = *blCallers.begin();
            } else {
                out.notes.push_back(
                    "ActorRenderDispatcher::render3: expected 1 BL caller, got " + std::to_string(blCallers.size())
                );
            }
            if (bCallers.size() == 1u) {
                out.actorRenderDispatcherRender5Va = *bCallers.begin();
            } else {
                out.notes.push_back(
                    "ActorRenderDispatcher::render5: expected 1 B caller, got " + std::to_string(bCallers.size())
                );
            }
        } else {
            out.notes.push_back(
                "ActorRenderDispatcher::render6: expected 1 candidate, got " + std::to_string(r6Fns.size())
            );
        }

        out.actorRenderDispatcherGetRendererVa = adjacentRenderer(img, out.actorRenderDispatcherRender6Va);
        if (!out.actorRenderDispatcherGetRendererVa)
            out.notes.emplace_back("actorRenderDispatcherGetRendererVa: no confirmed function immediately after render6");

        if (out.actorRenderDispatcherGetRendererVa != 0 && out.vtableActor != 0) {
            auto const [gIns, gCnt] = img.getInsns(out.actorRenderDispatcherGetRendererVa, 16u);
            uint32_t vptrMask  = 0u;
            bool     x1Alive   = true;
            int32_t  foundSlot = -1;
            for (size_t i = 0u; gIns && i < gCnt && foundSlot < 0; ++i) {
                uint32_t const w = gIns[i];
                if (w == kInsnRet || arm64decode::isBl(w)) break;
                if (auto const br = decBBl(w, out.actorRenderDispatcherGetRendererVa + i * 4u); br && !br->isBl) break;
                if (auto const ld = decLdrXUimm(w)) {
                    if (ld->rt < 31u && ld->rn < 31u && (vptrMask & (1u << ld->rn)) != 0u && ld->off >= 0
                        && (ld->off % 8) == 0) {
                        for (size_t j = i + 1u; j < gCnt && j <= i + 4u; ++j) {
                            uint32_t const wj = gIns[j];
                            if (arm64decode::isBl(wj) || wj == kInsnRet) break;
                            if (auto const rbr = decBrBlr(wj); rbr && rbr->isBlr && rbr->rn == ld->rt) {
                                foundSlot = ld->off / 8;
                                break;
                            }
                            if (overwritesReg(wj, ld->rt)) break;
                        }
                        if (foundSlot >= 0) break;
                    }
                    if (ld->rt < 31u) {
                        if (x1Alive && ld->rn == 1u && ld->off == 0) {
                            vptrMask |= (1u << ld->rt);
                        } else {
                            vptrMask &= ~(1u << ld->rt);
                        }
                        if (ld->rt == 1u) x1Alive = false;
                    }
                    continue;
                }
                if (auto const mv = decMovXReg(w)) {
                    if (mv->dst < 31u) {
                        if (mv->src < 31u && (vptrMask & (1u << mv->src)) != 0u) {
                            vptrMask |= (1u << mv->dst);
                        } else {
                            vptrMask &= ~(1u << mv->dst);
                        }
                        if (mv->dst == 1u) x1Alive = false;
                    }
                    continue;
                }
                if (overwritesReg(w, 1u)) x1Alive = false;
                if (vptrMask != 0u) {
                    for (uint32_t reg = 0u; reg < 31u; ++reg) {
                        if ((vptrMask & (1u << reg)) != 0u && overwritesReg(w, reg)) {
                            vptrMask &= ~(1u << reg);
                        }
                    }
                }
            }

            if (foundSlot >= 0) {
                out.actorGetRendererIdSlot = foundSlot;
                uintptr_t const slotAddr   = out.vtableActor + static_cast<uintptr_t>(foundSlot) * 8u;
                uintptr_t const getter     = img.isReadableAddr(slotAddr, sizeof(uint64_t))
                                                 ? static_cast<uintptr_t>(img.readRelroU64(slotAddr))
                                                 : 0u;
                if (img.isText(getter) && !img.isPltStub(getter)) {
                    auto const [gtIns, gtCnt] = img.getInsns(getter, 2u);
                    auto const addG           = (gtIns && gtCnt == 2u) ? decAddXUimm(gtIns[0]) : std::nullopt;
                    if (addG && addG->rd == 0u && addG->rn == 0u && addG->imm > 0 && gtIns[1] == kInsnRet) {
                        out.actorRendererIdOff = addG->imm;
                        uintptr_t const setter = getter + 8u;
                        if (img.isText(setter) && !img.isPltStub(setter)) {
                            auto const [stIns, stCnt] = img.getInsns(setter, 2u);
                            auto const addS = (stIns && stCnt == 2u) ? decAddXUimm(stIns[0]) : std::nullopt;
                            auto const brS  = (stIns && stCnt == 2u) ? decBBl(stIns[1], setter + 4u) : std::nullopt;
                            if (addS && addS->rd == 0u && addS->rn == 0u && addS->imm == addG->imm && brS && !brS->isBl
                                && img.isText(brS->target) && !img.isPltStub(brS->target)) {
                                out.actorSetActorRendererIdVa = setter;
                                out.hashedStringMoveAssignVa  = brS->target;

                                auto const& starts = img.ehStarts;
                                auto const  it     = std::lower_bound(starts.begin(), starts.end(), brS->target);
                                if (it != starts.end() && *it == brS->target && it != starts.begin()) {
                                    uintptr_t const prevStart = *std::prev(it);
                                    uintptr_t const prevEnd   = img.funcBounds(prevStart).second;
                                    size_t const    prevSize =
                                        (prevEnd > prevStart) ? static_cast<size_t>(prevEnd - prevStart) : 0u;
                                    if (prevEnd == brS->target && prevSize >= 0x20u && prevSize <= 0x100u
                                        && img.isText(prevStart) && !img.isPltStub(prevStart)) {
                                        auto const [pSz, pIns, pCnt] = img.getFuncInsns(prevStart, 0x100u / 4u);
                                        if (pIns && pCnt > 0u && pSz == prevSize) {
                                            uint32_t const  last   = pIns[pCnt - 1u];
                                            uintptr_t const lastPc = prevStart + (pCnt - 1u) * 4u;
                                            auto const      tailB  = decBBl(last, lastPc);
                                            auto const      tailBr = decBrBlr(last);
                                            if (last == kInsnRet || (tailB && !tailB->isBl)
                                                || (tailBr && !tailBr->isBlr)) {
                                                out.hashedStringCopyAssignVa = prevStart;
                                            }
                                        }
                                    }
                                }
                                if (!out.hashedStringCopyAssignVa) {
                                    out.notes.emplace_back(
                                        "hashedStringCopyAssignVa: no valid function immediately before move-assign"
                                    );
                                }
                            } else {
                                out.notes.emplace_back(
                                    "actorSetActorRendererIdVa: getter+8 does not match add x0,x0,#off; b target"
                                );
                            }
                        } else {
                            out.notes.emplace_back("actorSetActorRendererIdVa: getter+8 is not in executable .text");
                        }
                    } else {
                        out.notes.emplace_back("actorRendererIdOff: getter does not match add x0,x0,#off; ret");
                    }
                } else {
                    out.notes.emplace_back("actorRendererIdOff: vtableActor slot target is not in executable .text");
                }
            } else {
                out.notes.emplace_back(
                    "actorGetRendererIdSlot: no ldr xB,[xA,#imm] + blr xB from [x1] in first 16 insns"
                );
            }
        } else if (out.actorRenderDispatcherGetRendererVa != 0) {
            out.notes.emplace_back("actorGetRendererIdSlot: vtableActor not resolved");
        }

        if (cnhHandleAddItemActorVa != 0) {
            auto const [hSz, hIns, hCnt] = img.getFuncInsns(cnhHandleAddItemActorVa, 1024u);
            (void)hSz;
            std::set<std::pair<uintptr_t, int32_t>> spatialCands;
            for (size_t i = 0u; hIns && i < hCnt; ++i) {
                auto const br = decBBl(hIns[i], cnhHandleAddItemActorVa + i * 4u);
                if (!br || !br->isBl) continue;
                uintptr_t const tgt = img.resolveVeneer(br->target);
                if (!img.isText(tgt) || img.isPltStub(tgt)) continue;
                auto const [tSt, tEn] = img.funcBounds(tgt);
                if (tSt != tgt || (tEn - tSt) != 8u) continue;
                auto const [tIns, tCnt] = img.getInsns(tgt, 2u);
                if (!tIns || tCnt != 2u || tIns[1] != kInsnRet) continue;
                auto const ld = decLdrXUimm(tIns[0]);
                if (ld && ld->rt == 0u && ld->rn == 0u && ld->off > 0) {
                    spatialCands.emplace(tgt, ld->off);
                }
            }
            if (spatialCands.size() == 1u) {
                out.actorGetSpatialNetworkDataVa = spatialCands.begin()->first;
                out.actorSpatialNetworkDataOff   = spatialCands.begin()->second;
            } else {
                if (spatialCands.empty() && hIns && hCnt > 0u) {
                    std::set<int32_t> inlineOffs;
                    for (size_t i = 0u; i + 4u < hCnt; ++i) {
                        auto const ld = decLdrXUimm(hIns[i]);
                        if (!ld || ld->rt == 31u || ld->rn == 31u || ld->off < 0x100 || ld->off > 0x200) continue;
                        for (size_t j = i + 1u; j < hCnt && j <= i + 6u; ++j) {
                            auto const st = decStrXUimm(hIns[j]);
                            if (st && st->rn == ld->rt && st->off == 0x30) {
                                inlineOffs.insert(ld->off);
                                break;
                            }
                        }
                    }
                    if (inlineOffs.size() == 1u) {
                        out.actorSpatialNetworkDataOff = *inlineOffs.begin();
                    }
                }
                out.notes.push_back(
                    "Actor::getSpatialNetworkData: expected 1 candidate, got " + std::to_string(spatialCands.size())
                );
            }
        } else {
            out.notes.push_back("CNH::handle(AddItemActorPacket) not resolved");
        }

        std::set<int32_t> catOffCands;
        for (uintptr_t fn : acSlots) {
            if (!img.isText(fn)) continue;
            auto const [fSz, fIns, fCnt] = img.getFuncInsns(fn, 2048u);
            (void)fSz;
            for (size_t i = 0u; fIns && i + 4u < fCnt; ++i) {
                uintptr_t const pc  = fn + i * 4u;
                auto const      cbz = decCbzX(fIns[i], pc);
                if (!cbz || cbz->reg == 31u) continue;
                auto const ld1 = decLdrWUimm(fIns[i + 1u]);
                if (!ld1 || ld1->rt == 31u || ld1->rn == 31u || ld1->off <= 0) continue;
                auto const tbz = decTbzBit0W(fIns[i + 2u], pc + 8u, false);
                if (!tbz || tbz->reg != ld1->rt || tbz->target != cbz->target) continue;
                auto const ld2 = decLdrbUimm(fIns[i + 3u]);
                if (!ld2 || ld2->rt != ld1->rt || ld2->rn != cbz->reg || ld2->off != ld1->off) continue;
                auto const tbnz = decTbzBit0W(fIns[i + 4u], pc + 16u, true);
                if (!tbnz || tbnz->reg != ld1->rt || tbnz->target != cbz->target) continue;
                catOffCands.insert(ld1->off);
            }
        }
        if (catOffCands.size() == 1u) {
            out.actorCategoriesOff = *catOffCands.begin();
        } else {
            out.notes.push_back("Actor::mCategories: expected 1 candidate, got " + std::to_string(catOffCands.size()));
        }
    }
}

} // namespace playback::platform::android::anchors_detail
