#include "playback/platform/android/mc/anchors/ResolveInternal.h"

#include "playback/platform/android/mc/anchors/Arm64Decode.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace playback::platform::android::anchors_detail {

namespace {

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
            if (!scCands.empty()) {
                out.lrpSetupCameraVa = *scCands.rbegin();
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

void resolveEntityRenderAnchors(ResolveContext& ctx) {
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
            if (bCallers.empty() || blCallers.empty()) {
                bCallers.clear();
                blCallers.clear();
                scanRender6Callers(img.textRange.start, img.textRange.end);
            }
            if (bCallers.size() == 1u) {
                out.actorRenderDispatcherRender5Va = *bCallers.begin();
            } else {
                out.notes.push_back(
                    "ActorRenderDispatcher::render5: expected 1 B caller, got " + std::to_string(bCallers.size())
                );
            }
            if (blCallers.size() == 1u) {
                out.actorRenderDispatcherRender3Va = *blCallers.begin();
            } else {
                out.notes.push_back(
                    "ActorRenderDispatcher::render3: expected 1 BL caller, got " + std::to_string(blCallers.size())
                );
            }
        } else {
            out.notes.push_back(
                "ActorRenderDispatcher::render6: expected 1 candidate, got " + std::to_string(r6Fns.size())
            );
        }

        if (cnhHandleAddItemActorVa != 0) {
            auto const [hSz, hIns, hCnt] = img.getFuncInsns(cnhHandleAddItemActorVa, 512u);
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
