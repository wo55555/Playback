#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/anchors/ResolveInternal.h"

#include "playback/platform/android/mc/anchors/Arm64Decode.h"

#if !defined(PLAYBACK_OFFLINE_ELF_LOADER) && __has_include(<dlfcn.h>)
#include <dlfcn.h>
#endif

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

bool overwritesReg(uint32_t w, uint32_t reg);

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
    if (out.lrRenderLevelVa == 0 && lrLo > 0 && lrHi > lrLo) {
        auto igpsTables = img.resolvePrimaryVtable("16InGamePlayScreen", nullptr, false);
        if (igpsTables.empty()) {
            std::set<uintptr_t> seenVt;
            for (auto const& [va, ztsName] : img.findRodataCstrSubstr("InGamePlayScreen", 16)) {
                (void)va;
                for (auto const& cand : img.resolvePrimaryVtable(ztsName, nullptr, false)) {
                    if (seenVt.insert(cand.vtable).second) igpsTables.push_back(cand);
                }
            }
        }
        std::set<uintptr_t> igpsSlotFns;
        for (auto const& vt : igpsTables) {
            for (uintptr_t rawFn : vt.slots) {
                uintptr_t const sfn = img.resolveVeneer(mc::stripTag(rawFn));
                if (img.isText(sfn) && !img.isPltStub(sfn)) igpsSlotFns.insert(sfn);
            }
        }
        size_t              bestSz = 0;
        uintptr_t           bestVa = 0;
        std::set<uintptr_t> visitedD1;
        auto considerTarget = [&](uintptr_t rawTarget) {
            uintptr_t const tgt = img.resolveVeneer(rawTarget);
            if (tgt < lrLo || tgt > lrHi) return;
            auto const [tst, ten] = img.funcBounds(tgt);
            size_t const fsz      = (ten > tst) ? static_cast<size_t>(ten - tst) : 0u;
            if (tst == tgt && fsz >= 0x1000u && fsz > bestSz) {
                bestSz = fsz;
                bestVa = tgt;
            }
        };
        for (uintptr_t slotFn : igpsSlotFns) {
            auto const [sSz, sIns, sCnt] = img.getFuncInsns(slotFn, 1024u);
            (void)sSz;
            if (!sIns || sCnt == 0) continue;
            for (size_t j = 0; j < sCnt; ++j) {
                auto const br = decBBl(sIns[j], slotFn + j * 4u);
                if (!br || !br->isBl) continue;
                uintptr_t const d1 = img.resolveVeneer(br->target);
                considerTarget(d1);
                if (!img.isText(d1) || img.isPltStub(d1) || !visitedD1.insert(d1).second) continue;
                auto const [dSz, dIns, dCnt] = img.getFuncInsns(d1, 1024u);
                (void)dSz;
                if (!dIns || dCnt == 0) continue;
                for (size_t k = 0; k < dCnt; ++k) {
                    auto const br2 = decBBl(dIns[k], d1 + k * 4u);
                    if (br2 && br2->isBl) considerTarget(br2->target);
                }
            }
        }
        if (bestVa != 0) out.lrRenderLevelVa = bestVa;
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

    // Fallback: locate Actor::setPos impl via unique "2 Actor setPos" rodata xref.
    if (out.actorSetPosImplVa == 0) {
        auto strVas = img.findRodataCstrExact("2 Actor setPos");
        if (strVas.empty()) {
            for (auto const& [va, text] : img.findRodataCstrSubstr("2 Actor setPos", 16u)) {
                (void)text;
                strVas.push_back(va);
            }
        }
        if (!strVas.empty()) {
            std::set<uintptr_t> cands;
            for (auto const& [va, pcs] : img.findAdrpAddXrefsBatch(strVas)) {
                (void)va;
                for (uintptr_t pc : pcs) {
                    uintptr_t const fn = img.funcBounds(pc).first;
                    if (img.isText(fn) && !img.isPltStub(fn) && ctx.concreteEntry(fn)) {
                        cands.insert(fn);
                    }
                }
            }
            auto teleportCallsWithAdd8 = [&](uintptr_t target) {
                if (out.actorTeleportToVa == 0 || !img.isText(out.actorTeleportToVa)) return false;
                auto const [tSz, tCode, tCnt] = img.getFuncInsns(out.actorTeleportToVa, 512u);
                (void)tSz;
                for (size_t i = 0; tCode && i < tCnt; ++i) {
                    auto const br = decBBl(tCode[i], out.actorTeleportToVa + i * 4u);
                    if (!br || !br->isBl || img.resolveVeneer(br->target) != target) continue;
                    size_t const start = (i > 4u) ? (i - 4u) : 0u;
                    for (size_t j = i; j > start; --j) {
                        uint32_t const w = tCode[j - 1u];
                        if (auto const ad = decAddXUimm(w); ad && ad->rd == 0 && ad->rn < 31 && ad->imm == 8) {
                            return true;
                        }
                        if (arm64decode::isBl(w) || decBrBlr(w) || w == kInsnRet || overwritesReg(w, 0)) break;
                    }
                }
                return false;
            };
            std::set<uintptr_t> confirmed;
            for (uintptr_t fn : cands) {
                auto const [fSz, fCode, fCnt] = img.getFuncInsns(fn, 512u);
                (void)fSz;
                if (fCode && fCnt > 0 && (hasImm32Insn(fCode, fCnt, 0x5e3ca211u) || teleportCallsWithAdd8(fn))) {
                    confirmed.insert(fn);
                }
            }
            if (confirmed.size() == 1u) {
                out.actorSetPosImplVa = *confirmed.begin();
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
    // Fallback: when render string scan missed, locate the unique igps slot that directly BL-calls _renderLevel.
    if (!out.inGamePlayScreenRenderVa && out.inGamePlayScreenRenderLevelVa != 0) {
        std::set<uintptr_t> blScreens;
        for (auto slotFn : slots) {
            if (!ctx.concreteEntry(slotFn) || slotFn == out.inGamePlayScreenRenderLevelVa) continue;
            if (renderCallees(img, slotFn).count(out.inGamePlayScreenRenderLevelVa)) {
                blScreens.insert(slotFn);
            }
        }
        if (blScreens.size() == 1) out.inGamePlayScreenRenderVa = *blScreens.begin();
    }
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

uintptr_t resolveGameTypeComponentRead(ResolveContext const& ctx, uintptr_t getter) {
    if (!getter || !ctx.concreteEntry(getter)) return 0;
    auto const& img = ctx.img;
    auto const [sz, code, count] = img.getFuncInsns(getter, 0x20);
    if (!code || count == 0 || count > sz / sizeof(*code)) return 0;

    auto targetLoadsGameTypeHash = [&](uintptr_t target) -> bool {
        if (!target || !ctx.concreteEntry(target)) return false;
        auto const [tSz, tCode, tCount] = img.getFuncInsns(target, 12);
        if (!tCode || tCount == 0 || tCount > tSz / sizeof(*tCode)) return false;
        for (size_t k = 0; k < tCount; ++k) {
            if (loadsHash(tCode, tCount, k, 0x88d3eddfu)) return true;
        }
        return false;
    };

    std::set<uintptr_t> strictTargets;
    std::set<uintptr_t> directTargets;
    for (size_t i = 0; i < count; ++i) {
        if (code[i] == kInsnRet) break;
        if (!arm64decode::isBl(code[i])) continue;
        auto const target = renderCall(img, getter, code, i);
        if (!targetLoadsGameTypeHash(target)) continue;
        directTargets.insert(target);

        if (i == 0 || code[i - 1] != 0x91002000u) continue; // add x0, x0, #8
        for (size_t j = i + 1; j < count && j - i <= 3; ++j) {
            if (code[j] == kInsnRet) break;
            if (code[j] == 0x7100141fu) { // cmp w0, #5
                strictTargets.insert(target);
                break;
            }
        }
    }
    if (strictTargets.size() == 1) return *strictTargets.begin();
    if (strictTargets.empty() && directTargets.size() == 1) return *directTargets.begin();
    return 0;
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

    if (ctx.out.playerGetGameTypeVa) {
        ctx.out.gameTypeComponentReadVa = resolveGameTypeComponentRead(ctx, ctx.out.playerGetGameTypeVa);
    }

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
    // Fallback: when elementArgs scan misses, trace SetHudPacket dispatcher -> LegacyClientNetworkHandler
    // to recover getGuiData vtable offset and mHudVisibility base offset, then match the unique function
    // referencing (mHudVisibilityOff + 12), getGuiDataOff, and 0xdeadc0de.
    if (callers.empty()) {
        auto const dispVts =
            img.resolvePrimaryVtable("31PacketHandlerDispatcherInstanceI12SetHudPacketLb0EE", nullptr, false);
        size_t const dispSlot =
            (ctx.out.dispatcherHandleSlot >= 0) ? static_cast<size_t>(ctx.out.dispatcherHandleSlot) : 2u;
        uintptr_t handleSetHud = 0;
        if (dispVts.size() == 1u && dispSlot < dispVts.front().slots.size()) {
            uintptr_t const dispFn = dispVts.front().slots[dispSlot];
            auto const&     handlers = ctx.getSlots("ClientNetworkHandler");
            if (img.isText(dispFn) && !img.isPltStub(dispFn)) {
                auto const [dSz, dp, dn] = img.getFuncInsns(dispFn, 32u);
                (void)dSz;
                for (size_t i = 0; dp && i < dn && dp[i] != kInsnRet && !handleSetHud; ++i) {
                    auto const ld = decLdrXUimm(dp[i]);
                    if (!ld || ld->off <= 0 || ld->off % 8 != 0) continue;
                    size_t const cnhSlot = static_cast<size_t>(ld->off / 8);
                    if (cnhSlot >= handlers.size() || !img.isText(handlers[cnhSlot])) continue;
                    for (size_t j = i + 1u; j < std::min(dn, i + 5u) && dp[j] != kInsnRet; ++j) {
                        auto const br = decBrBlr(dp[j]);
                        if (!br) continue;
                        if (br->rn == ld->rt) handleSetHud = handlers[cnhSlot];
                        break;
                    }
                }
            }
        }
        auto findHudVisBaseOff = [](uint32_t const* code, size_t len, size_t start, size_t end) -> int32_t {
            std::set<int32_t> offs;
            end = std::min(end, len);
            for (size_t i = start; i < end; ++i) {
                uint32_t const w = code[i];
                // add xR, xB, wI, (uxtw|sxtw) #2 -> ldr/str w?, [xR, #baseOff]
                if ((w & 0xFFE07C00u) == 0x8B204800u) {
                    uint8_t const rd = static_cast<uint8_t>(w & 0x1Fu);
                    for (size_t j = i + 1u; j < std::min(end, i + 7u); ++j) {
                        auto mem = decStrWUimm(code[j]);
                        if (!mem) mem = decLdrWUimm(code[j]);
                        if (mem && mem->rn == rd && mem->off > 0 && (mem->off % 4) == 0) {
                            offs.insert(mem->off);
                            break;
                        }
                        if (code[j] == kInsnRet || arm64decode::isBl(code[j]) || decBrBlr(code[j])
                            || overwritesReg(code[j], rd)) {
                            break;
                        }
                    }
                }
                // add xR, xB, #baseOff -> ldr/str w?, [xR, wI, (uxtw|sxtw) #2]
                if (auto const ad = decAddXUimm(w); ad && ad->rd < 31u && ad->rn < 31u && ad->imm > 0
                    && (ad->imm % 4) == 0) {
                    for (size_t j = i + 1u; j < std::min(end, i + 24u); ++j) {
                        uint32_t const wj = code[j];
                        if ((wj & 0xFFA05C00u) == 0xB8205800u && ((wj >> 5) & 0x1Fu) == ad->rd) {
                            offs.insert(ad->imm);
                            break;
                        }
                        if (wj == kInsnRet || arm64decode::isBl(wj) || decBrBlr(wj) || overwritesReg(wj, ad->rd)) {
                            break;
                        }
                    }
                }
            }
            return offs.size() == 1u ? *offs.begin() : -1;
        };
        if (handleSetHud != 0) {
            auto const [hSz, hp, hn] = img.getFuncInsns(handleSetHud, 512u);
            (void)hSz;
            std::set<std::pair<int32_t, int32_t>> pairs;
            for (size_t i = 0; hp && i < hn; ++i) {
                auto const rbr = decBrBlr(hp[i]);
                if (!rbr || !rbr->isBlr) continue;
                int const slot = virtualSlot(hp, i);
                if (slot <= 0) continue;
                int32_t const guiOff = slot * 8;
                size_t        spanEnd = hn;
                for (size_t j = i + 1u; j < hn; ++j) {
                    auto const nextBr = decBrBlr(hp[j]);
                    if (hp[j] == kInsnRet || (nextBr && nextBr->isBlr)) {
                        spanEnd = j;
                        break;
                    }
                }
                int32_t hudOff = findHudVisBaseOff(hp, hn, i + 1u, spanEnd);
                if (hudOff < 0) {
                    for (size_t j = i + 1u; j < spanEnd; ++j) {
                        auto const br = decBBl(hp[j], handleSetHud + j * 4u);
                        if (!br || !br->isBl) continue;
                        uintptr_t const callee = img.resolveVeneer(br->target);
                        if (!img.isText(callee) || img.isPltStub(callee)) continue;
                        auto const [cSz, cp, cn] = img.getFuncInsns(callee, 128u);
                        (void)cSz;
                        if (cp && cn > 0) {
                            hudOff = findHudVisBaseOff(cp, cn, 0u, cn);
                            if (hudOff >= 0) break;
                        }
                    }
                }
                if (hudOff > 0) pairs.emplace(guiOff, hudOff);
            }
            if (pairs.size() == 1u) {
                auto const [getGuiDataOff, mHudVisibilityOff] = *pairs.begin();
                int32_t const touchVisOff = mHudVisibilityOff + 12;
                for (uintptr_t fn : img.ehStarts) {
                    if (!img.isText(fn) || img.isPltStub(fn)) continue;
                    auto const [fSz, fp, fnCnt] = img.getFuncInsns(fn, 512u);
                    if (!fp || fnCnt == 0 || fSz != fnCnt * 4u) continue;
                    bool hasTouchOff = false;
                    bool hasGuiOff   = false;
                    for (size_t j = 0; j < fnCnt && (!hasTouchOff || !hasGuiOff); ++j) {
                        if (!hasTouchOff) {
                            if (auto const lw = decLdrWUimm(fp[j]);
                                lw && lw->off == touchVisOff && j + 1 < fnCnt &&
                                (fp[j + 1] & 0xFF00001Fu) == (0x34000000u | lw->rt)) {
                                hasTouchOff = true;
                            }
                        }
                        if (!hasGuiOff) {
                            if (auto const lx = decLdrXUimm(fp[j]); lx && lx->off == getGuiDataOff) {
                                hasGuiOff = true;
                            }
                        }
                    }
                    if (hasTouchOff && hasGuiOff) {
                        callers.insert(fn);
                    }
                }
            }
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
            std::vector<int32_t> fpStrOffs, fpX1Offs;
            size_t const winStart = j > first ? std::max(first, j - std::min<size_t>(j, 6)) : first;
            for (size_t k = winStart; k < j; ++k) {
                auto const w = p[k];
                if ((w & 0xffc003e0u) == 0xb90003e0u && (w & 31u) != 31u) hasStr = true;
                else if ((w & 0xffc003ffu) == 0x910003e1u) hasX1 = true;
                else if (w == 0x2a1f03e2u) hasW2Z = true;
                else if ((w & 0xffe00fe0u) == 0xb80003a0u && (w & 31u) != 31u) {
                    // stur wT, [x29, #simm9]
                    fpStrOffs.push_back(static_cast<int32_t>(signExt((w >> 12) & 0x1ffu, 9)));
                } else if (auto const sub = decSubXUimm(w); sub && sub->rd == 1 && sub->rn == 29) {
                    fpX1Offs.push_back(-sub->imm);
                } else if (auto const add = decAddXUimm(w); add && add->rd == 1 && add->rn == 29) {
                    fpX1Offs.push_back(add->imm);
                }
            }
            bool const fpMatch = (!hasStr || !hasX1)
                && std::any_of(fpStrOffs.begin(), fpStrOffs.end(), [&](int32_t off) {
                       return std::find(fpX1Offs.begin(), fpX1Offs.end(), off) != fpX1Offs.end();
                   });
            if ((!hasStr || !hasX1) && !fpMatch) continue;
            if (!hasW2Z) continue;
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
    auto const [size, p, n] = img.getFuncInsns(fn, 0x200 / 4);
    if (n < 6 || n * 4 != size || size > 0x200) return false;
    if (size <= 0x80) {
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
    }
    uint8_t xSaved  = 32u;
    int32_t itemImm = -1;
    size_t  firstBl = n;
    for (size_t i = 0; i < n; ++i) {
        uint32_t const w = p[i];
        if (xSaved >= 31u) {
            if (auto const mv = decMovXReg(w); mv && mv->src == 0u && mv->dst >= 19u && mv->dst <= 28u) {
                xSaved = mv->dst;
            }
        }
        if (arm64decode::isBl(w)) {
            firstBl = i;
            break;
        }
        if (auto const add = decAddXUimm(w); add && add->rd == 0u && add->rn == 0u && add->imm >= 0x100) {
            itemImm = add->imm;
        } else if (overwritesReg(w, 0u)) {
            itemImm = -1;
        }
    }
    if (xSaved < 31u && itemImm >= 0x100 && firstBl + 1u < n) {
        bool hasTbnzRetZero = false;
        bool hasLdrNext     = false;
        for (size_t i = firstBl + 1u; i < n; ++i) {
            uint32_t const w = p[i];
            if (auto const tb = decTbzBit0W(w, fn + i * 4u, true);
                tb && tb->reg == 0u && tb->target > fn + i * 4u && tb->target < fn + size) {
                size_t const tgt  = (tb->target - fn) / 4u;
                bool         zero = false;
                for (size_t j = tgt; j < n; ++j) {
                    if (decMovWWzr(p[j]) == 0 || p[j] == 0x52800000u) zero = true;
                    else if (p[j] == kInsnRet) {
                        if (zero) hasTbnzRetZero = true;
                        break;
                    } else if (overwritesReg(p[j], 0u) || decBBl(p[j], fn + j * 4u) || decBrBlr(p[j])) {
                        break;
                    }
                }
            }
            if (auto const ld = decLdrXUimm(w); ld && ld->rn == xSaved && ld->off == itemImm + 8) {
                hasLdrNext = true;
            }
        }
        if (hasTbnzRetZero && hasLdrNext) return true;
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
    if (!out.actorGetEffectVa) {
        constexpr uint32_t kMobEffectsHash = 0xe6a1b550u;
        constexpr uint16_t kMobLo          = static_cast<uint16_t>(kMobEffectsHash & 0xffffu);
        constexpr uint16_t kMobHi          = static_cast<uint16_t>((kMobEffectsHash >> 16) & 0xffffu);
        auto const         range           = img.textRange;
        auto const         words           = range.start && range.start < range.end ? (range.end - range.start) / 4 : 0;
        auto const [tp, tn]                = img.getInsns(range.start, words);
        std::set<uintptr_t> seenMobFns;
        Addresses           mobEffCands;
        for (size_t i = 0; i < tn; ++i) {
            uint32_t const w = tp[i];
            bool const     maybeHash =
                ((w & 0xffe00000u) == 0x52800000u && ((w >> 5) & 0xffffu) == kMobLo)
                || ((w & 0xffe00000u) == 0x52a00000u && ((w >> 5) & 0xffffu) == kMobHi);
            if (!maybeHash) continue;
            auto const pc        = range.start + i * 4;
            auto const [fn, end] = img.funcBounds(pc);
            if (!fn || fn > pc || pc >= end || !seenMobFns.insert(fn).second) continue;
            if (!img.isText(fn) || img.isPltStub(fn) || !ctx.concreteEntry(fn)) continue;
            size_t const fsz = end - fn;
            if (fsz < 0x40 || fsz > 0x400) continue;
            auto const [bytes, code, count] = img.getFuncInsns(fn, 0x400 / 4);
            if (!code || count == 0 || bytes != count * 4) continue;
            if (!hasImm32Insn(code, count, kMobEffectsHash)) continue;
            bool hasLdrX1_8 = false;
            bool hasCselEq  = false;
            for (size_t j = 0; j < count; ++j) {
                if (auto const ld = decLdrWUimm(code[j]); ld && ld->rn == 1 && ld->off == 8 && ld->rt < 31) {
                    hasLdrX1_8 = true;
                }
                // csel x0, xzr, xM, eq
                if ((code[j] & 0xffe0ffffu) == 0x9a8003e0u && ((code[j] >> 16) & 0x1fu) < 31) {
                    hasCselEq = true;
                }
                if (hasLdrX1_8 && hasCselEq) break;
            }
            if (hasLdrX1_8 && hasCselEq) mobEffCands.push_back(fn);
        }
        uintptr_t chosen = 0;
        if (mobEffCands.size() == 1) {
            chosen = mobEffCands.front();
        } else if (mobEffCands.size() > 1) {
            auto const callerMap = img.findBranchCallersBatch(mobEffCands);
            size_t     bestCount = 0;
            size_t     bestSize  = SIZE_MAX;
            for (uintptr_t fn : mobEffCands) {
                size_t hits = 0;
                if (auto it = callerMap.find(fn); it != callerMap.end()) {
                    for (auto const& h : it->second) {
                        uintptr_t const cfn = img.funcBounds(h.pc).first;
                        if (cfn && cfn != fn && img.isText(cfn) && !img.isPltStub(cfn)) ++hits;
                    }
                }
                size_t const fsz = img.funcSize(fn);
                if (hits > bestCount || (hits == bestCount && fsz < bestSize)) {
                    bestCount = hits;
                    bestSize  = fsz;
                    chosen    = fn;
                }
            }
        }
        if (chosen) {
            out.actorGetEffectVa = chosen;
            if (!out.notes.empty() && out.notes.back().rfind("actorGetEffectVa:", 0) == 0) out.notes.pop_back();
        }
    }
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
    if (out.playerIsScopingVa != 0) {
        auto const [scSize, scCode, scCount] = img.getFuncInsns(out.playerIsScopingVa, 0x200u / 4u);
        if (scCode && scCount > 0 && scCount * 4u == scSize) {
            uint8_t      xSaved      = 32u;
            size_t const scanLimit   = std::min<size_t>(scCount, 24u);
            int32_t      candImm     = -1;
            size_t       firstBlIdx  = scCount;
            for (size_t i = 0; i < scanLimit; ++i) {
                uint32_t const w = scCode[i];
                if (xSaved >= 31u) {
                    if (auto const mv = decMovXReg(w); mv && mv->src == 0u && mv->dst >= 19u && mv->dst <= 28u) {
                        xSaved = mv->dst;
                    }
                }
                if (arm64decode::isBl(w)) {
                    firstBlIdx = i;
                    break;
                }
                // add x0, x0, #imm (shift 0, imm > 0) immediately before first bl
                if ((w & 0xffc003ffu) == 0x91000000u) {
                    uint32_t const imm = (w >> 10) & 0xfffu;
                    candImm            = (imm > 0u) ? static_cast<int32_t>(imm) : -1;
                } else if (overwritesReg(w, 0u)) {
                    candImm = -1;
                }
            }
            if (candImm > 0 && firstBlIdx < scCount) {
                bool ok = true;
                for (size_t i = firstBlIdx + 1u; i < scCount; ++i) {
                    uint32_t const w  = scCode[i];
                    uintptr_t const pc = out.playerIsScopingVa + i * 4u;
                    if (auto const br = decBBl(w, pc);
                        br && !br->isBl && (br->target < out.playerIsScopingVa
                                            || br->target >= out.playerIsScopingVa + scSize)) {
                        break;
                    }
                    if (xSaved < 31u) {
                        if (auto const add = decAddXUimm(w);
                            add && add->rd == 0u && add->rn == xSaved && add->imm > 0) {
                            if (add->imm != candImm) {
                                ok = false;
                                break;
                            }
                        }
                    }
                }
                if (ok) out.playerItemInUseOff = candImm;
            }
        }
    }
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
    if (!out.vanillaCameraApiTryGetPortalDataVa && out.actorGetEffectVa) {
        auto camTables = img.resolvePrimaryVtable("16VanillaCameraAPI", nullptr, false);
        if (camTables.empty()) {
            std::set<uintptr_t> seenVt;
            for (auto const& [va, ztsName] : img.findRodataCstrSubstr("VanillaCameraAPI", 16)) {
                (void)va;
                for (auto const& cand : img.resolvePrimaryVtable(ztsName, nullptr, false)) {
                    if (seenVt.insert(cand.vtable).second) camTables.push_back(cand);
                }
            }
        }
        std::set<uintptr_t> seenSlotFns;
        std::set<uintptr_t> fallbackPortalCands;
        for (auto const& vt : camTables) {
            for (uintptr_t rawFn : vt.slots) {
                uintptr_t const fn = img.resolveVeneer(mc::stripTag(rawFn));
                if (!fn || !seenSlotFns.insert(fn).second) continue;
                if (!img.isText(fn) || img.isPltStub(fn) || !ctx.concreteEntry(fn)) continue;
                auto const [size, code, count] = img.getFuncInsns(fn);
                if (!code || count == 0 || size != count * 4) continue;
                bool callsGetEffect = false;
                bool hasFmov7       = false;
                bool hasFmov20      = false;
                bool hasOrrX0       = false;
                bool hasMovW1_1     = false;
                for (size_t i = 0; i < count; ++i) {
                    uint32_t const w = code[i];
                    if (arm64decode::isBl(w)) {
                        if (auto const call = decBBl(w, fn + i * 4);
                            call && call->isBl && img.resolveVeneer(call->target) == out.actorGetEffectVa) {
                            callsGetEffect = true;
                        }
                    }
                    // fmov sD, #7.0 (imm8=0x1c) / fmov sD, #20.0 (imm8=0x34)
                    if ((w & 0xFFFFFFE0u) == 0x1E239000u) hasFmov7 = true;
                    if ((w & 0xFFFFFFE0u) == 0x1E269000u) hasFmov20 = true;
                    // orr x0/x1, x?, #0x100000000 paired with mov w1, #1
                    if ((w & 0xFFFFFC1Fu) == 0xB2600000u || (w & 0xFFFFFC1Fu) == 0xB2600001u) hasOrrX0 = true;
                    if (decMovWImm1(w) == 1u) hasMovW1_1 = true;
                    if (callsGetEffect && ((hasFmov7 && hasFmov20) || (hasOrrX0 && hasMovW1_1))) break;
                }
                if (callsGetEffect && ((hasFmov7 && hasFmov20) || (hasOrrX0 && hasMovW1_1))) {
                    fallbackPortalCands.insert(fn);
                }
            }
        }
        if (fallbackPortalCands.size() == 1) {
            out.vanillaCameraApiTryGetPortalDataVa = *fallbackPortalCands.begin();
            if (!out.notes.empty() && out.notes.back().rfind("vanillaCameraApiTryGetPortalDataVa:", 0) == 0) {
                out.notes.pop_back();
            }
        }
    }
    if (out.playerPortalEffectTimeOff < 0 || out.playerOPortalEffectTimeOff < 0) {
        std::set<AnimationPair> inlinedTimes;
        auto scanInlinedPortalTimes = [&](uint32_t const* code, size_t count, size_t start, size_t end) {
            std::array<std::optional<MemOp>, 32> sLoad{};
            for (size_t k = start; k < end; ++k) {
                uint32_t const w = code[k];
                if (auto const ld = decLdrSUimm(w)) {
                    if (ld->rn != 31u && ld->off > 0x100) sLoad[ld->rt] = *ld;
                    else sLoad[ld->rt].reset();
                    continue;
                }
                if ((w & 0xffe0fc00u) == 0x1e203800u) { // fsub sDiff, sCur, sPrev
                    uint32_t const diff = w & 31u;
                    uint32_t const cur  = (w >> 5) & 31u;
                    uint32_t const prev = (w >> 16) & 31u;
                    auto const     ldCur  = sLoad[cur];
                    auto const     ldPrev = sLoad[prev];
                    if (diff != prev && ldCur && ldPrev && ldCur->rn == ldPrev->rn && ldCur->rn != 31u
                        && ldCur->off != ldPrev->off && ldCur->off > 0x100 && ldPrev->off > 0x100) {
                        bool         matched   = false;
                        size_t const interpEnd = std::min(count, k + 1u + 16u);
                        for (size_t m = k + 1u; m < interpEnd && !matched; ++m) {
                            uint32_t const wm = code[m];
                            if ((wm & 0xffe08000u) == 0x1f000000u) { // fmadd sOut, sN, sM, sPrev
                                if (((wm >> 10) & 31u) == prev
                                    && (((wm >> 5) & 31u) == diff || ((wm >> 16) & 31u) == diff)) {
                                    matched = true;
                                }
                            } else if ((wm & 0xffe0fc00u) == 0x1e200800u) { // fmul sProd, sN, sM
                                if (((wm >> 5) & 31u) != diff && ((wm >> 16) & 31u) != diff) continue;
                                uint32_t const prod = wm & 31u;
                                for (size_t a = m + 1u; a < interpEnd; ++a) {
                                    uint32_t const wa = code[a];
                                    if ((wa & 0xffe0fc00u) != 0x1e202800u) continue; // fadd sOut, sN, sM
                                    uint32_t const arn = (wa >> 5) & 31u;
                                    uint32_t const arm = (wa >> 16) & 31u;
                                    if ((arn == prev && arm == prod) || (arn == prod && arm == prev)) {
                                        matched = true;
                                        break;
                                    }
                                }
                            }
                        }
                        if (matched) inlinedTimes.emplace(ldCur->off, ldPrev->off);
                    }
                    sLoad[diff].reset();
                    continue;
                }
                if (arm64decode::isBl(w) || decBrBlr(w)) {
                    for (size_t r = 0; r < sLoad.size(); ++r) {
                        if (sLoad[r] && (r < 8u || r >= 16u || sLoad[r]->rn < 19u)) sLoad[r].reset();
                    }
                    continue;
                }
                for (size_t r = 0; r < sLoad.size(); ++r) {
                    if (sLoad[r] && overwritesReg(w, sLoad[r]->rn)) sLoad[r].reset();
                }
            }
        };
        if (out.vanillaCameraApiTryGetPortalDataVa) {
            auto const [size, code, count] = img.getFuncInsns(out.vanillaCameraApiTryGetPortalDataVa);
            if (code && count > 0 && size == count * 4u) {
                scanInlinedPortalTimes(code, count, 0u, count);
            }
        }
        if (inlinedTimes.empty() && out.itemInHandRendererOverlayRenderVa && out.actorGetEffectVa) {
            auto const [size, code, count] = img.getFuncInsns(out.itemInHandRendererOverlayRenderVa, 0x1000u / 4u);
            if (code && count > 0 && size == count * 4u) {
                for (size_t i = 0; i < count; ++i) {
                    if (!arm64decode::isBl(code[i])) continue;
                    auto const call = decBBl(code[i], out.itemInHandRendererOverlayRenderVa + i * 4u);
                    if (!call || !call->isBl || img.resolveVeneer(call->target) != out.actorGetEffectVa) continue;
                    scanInlinedPortalTimes(code, count, i + 1u, std::min(count, i + 1u + 24u));
                }
            }
        }
        if (inlinedTimes.size() == 1) {
            std::tie(out.playerPortalEffectTimeOff, out.playerOPortalEffectTimeOff) = *inlinedTimes.begin();
            std::erase_if(out.notes, [](std::string const& note) {
                return note.rfind("playerPortalEffectTimeOff/playerOPortalEffectTimeOff:", 0) == 0;
            });
        }
    }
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

void resolveHudVignetteBoostAnchors(ResolveContext& ctx) {
    auto const& img               = ctx.img;
    auto&       out               = ctx.out;
    out.hudVignetteBrightnessOff  = -1;
    out.uiControlGetPropertyBagVa = 0;
    out.jsonValueIsNullVa         = 0;
    out.jsonValueIsObjectVa       = 0;
    out.jsonValueIsMemberVa       = 0;
    out.jsonValueIndexVa          = 0;
    out.jsonValueIsNumericVa      = 0;
    out.jsonValueAsFloatVa        = 0;
    out.jsonValueCtorDoubleVa     = 0;
    out.jsonValueMoveAssignVa     = 0;
    out.jsonValueDtorVa           = 0;
    out.jsonValueRemoveMemberVa   = 0;
    if (!out.hudVignetteRendererRenderVa) {
        out.notes.emplace_back("hudVignetteBoost: hudVignetteRendererRenderVa unresolved");
        return;
    }

    auto const [size, code, count] = img.getFuncInsns(out.hudVignetteRendererRenderVa, 0x1000u / 4u);
    (void)size;
    if (!code || count == 0) {
        out.notes.emplace_back("hudVignetteBoost: unable to read hudVignetteRendererRenderVa");
        return;
    }

    // Match the 0.95f EMA update: movz wD,#0x3333 + movk wD,#0x3f73,lsl #16, followed by
    // str s?,[xThis,#off] and the UIControl::getPropertyBag() BL (with mov x0, xOwner -> bl -> add x0, x?, #8).
    std::set<std::pair<int32_t, uintptr_t>> hits;
    for (size_t i = 0; i < count; ++i) {
        auto const mz = decMovzW(code[i]);
        if (!mz || mz->imm16 != 0x3333u) continue;
        uint32_t const movkHi = 0x72A00000u | (0x3F73u << 5) | mz->rd;
        size_t         movkIdx = count;
        for (size_t k = i + 1u; k < std::min(count, i + 4u); ++k) {
            if (arm64decode::isBl(code[k]) || decBrBlr(code[k])) break;
            if (code[k] == movkHi) {
                movkIdx = k;
                break;
            }
        }
        if (movkIdx == count) continue;

        size_t const strEnd = std::min(count, movkIdx + 12u);
        for (size_t s = movkIdx + 1u; s < strEnd; ++s) {
            if (code[s] == kInsnRet || arm64decode::isBl(code[s]) || decBrBlr(code[s])) break;
            auto const st = decStrSUimm(code[s]);
            if (!st || st->rn < 19u || st->rn > 28u || st->off <= 0 || st->off > 0x40) continue;

            size_t const blEnd = std::min(count, s + 4u);
            for (size_t b = s + 1u; b < blEnd; ++b) {
                if (code[b] == kInsnRet) break;
                auto const br = decBBl(code[b], out.hudVignetteRendererRenderVa + b * 4u);
                if (!br || !br->isBl) continue;

                bool hasOwnerArg = false;
                size_t const argStart = (i > 4u) ? (i - 4u) : 0u;
                for (size_t m = b; m > argStart;) {
                    --m;
                    if (arm64decode::isBl(code[m]) || decBrBlr(code[m]) || code[m] == kInsnRet) break;
                    if (auto const mv = decMovXReg(code[m]); mv && mv->dst == 0u) {
                        hasOwnerArg = (mv->src >= 19u && mv->src <= 28u);
                        break;
                    }
                    if (overwritesReg(code[m], 0u)) break;
                }
                if (!hasOwnerArg) break;

                bool hasBagPlus8 = false;
                size_t const addEnd = std::min(count, b + 8u);
                for (size_t a = b + 1u; a < addEnd; ++a) {
                    if (code[a] == kInsnRet || arm64decode::isBl(code[a]) || decBrBlr(code[a])) break;
                    if (auto const add = decAddXUimm(code[a]); add && add->rd == 0u && add->imm == 8) {
                        hasBagPlus8 = true;
                        break;
                    }
                }
                if (!hasBagPlus8) break;

                uintptr_t const tgt = img.resolveVeneer(br->target);
                if (img.isText(tgt) && !img.isPltStub(tgt)) {
                    hits.emplace(st->off, tgt);
                }
                break;
            }
            break;
        }
    }

    if (hits.size() != 1u) {
        out.notes.push_back(
            "hudVignetteBoost: expected 1 brightness/getPropertyBag hit, got " + std::to_string(hits.size())
        );
        return;
    }

    auto resolveJsonSym = [&](char const* name) -> uintptr_t {
#ifdef PLAYBACK_OFFLINE_ELF_LOADER
        if (img.dynsymAddr == 0 || img.dynstrRange.start == 0 || img.jmprelRange.start == 0) return 0;
        std::string_view const target(name);
        for (uintptr_t p  = img.jmprelRange.start; p + sizeof(Elf64_Rela) <= img.jmprelRange.end;
             p           += sizeof(Elf64_Rela)) {
            Elf64_Rela r{};
            std::memcpy(&r, reinterpret_cast<void const*>(p), sizeof(r));
            uint32_t const symIdx = static_cast<uint32_t>(r.r_info >> 32);
            Elf64_Sym      sym{};
            std::memcpy(
                &sym,
                reinterpret_cast<void const*>(img.dynsymAddr + static_cast<size_t>(symIdx) * sizeof(Elf64_Sym)),
                sizeof(sym)
            );
            uintptr_t const strOff = img.dynstrRange.start + sym.st_name;
            if (strOff >= img.dynstrRange.end) continue;
            auto const*  s     = reinterpret_cast<char const*>(strOff);
            size_t const avail = static_cast<size_t>(img.dynstrRange.end - strOff);
            if (avail > target.size() && std::memcmp(s, target.data(), target.size()) == 0
                && s[target.size()] == '\0') {
                if (sym.st_shndx != SHN_UNDEF) {
                    uintptr_t const base = (sym.st_shndx == SHN_ABS) ? 0u : img.loadBias;
                    return mc::stripTag(base + static_cast<uintptr_t>(sym.st_value));
                }
                uintptr_t const gotVa = img.loadBias + static_cast<uintptr_t>(r.r_offset);
                if (img.isReadableAddr(gotVa, sizeof(uintptr_t))) {
                    return mc::stripTag(img.readRelroU64(gotVa));
                }
            }
        }
        return 0;
#elif __has_include(<dlfcn.h>)
        if (void* sym = ::dlsym(RTLD_DEFAULT, name)) {
            return mc::stripTag(reinterpret_cast<uintptr_t>(sym));
        }
        for (char const* lib : {"libminecraftpe.so", "libc++_shared.so"}) {
            if (void* h = ::dlopen(lib, RTLD_NOLOAD | RTLD_NOW)) {
                void* sym = ::dlsym(h, name);
                ::dlclose(h);
                if (sym) return mc::stripTag(reinterpret_cast<uintptr_t>(sym));
            }
        }
        return 0;
#else
        (void)name;
        return 0;
#endif
    };

    uintptr_t const isNullVa       = resolveJsonSym("_ZNK4Json5Value6isNullEv");
    uintptr_t const isObjectVa     = resolveJsonSym("_ZNK4Json5Value8isObjectEv");
    uintptr_t const isMemberVa     = resolveJsonSym("_ZNK4Json5Value8isMemberEPKc");
    uintptr_t const indexVa        = resolveJsonSym("_ZN4Json5ValueixEPKc");
    uintptr_t const isNumericVa    = resolveJsonSym("_ZNK4Json5Value9isNumericEv");
    uintptr_t const asFloatVa      = resolveJsonSym("_ZNK4Json5Value7asFloatEf");
    uintptr_t const ctorDoubleVa   = resolveJsonSym("_ZN4Json5ValueC1Ed");
    uintptr_t const moveAssignVa   = resolveJsonSym("_ZN4Json5ValueaSEOS0_");
    uintptr_t const dtorVa         = resolveJsonSym("_ZN4Json5ValueD1Ev");
    uintptr_t const removeMemberVa = resolveJsonSym("_ZN4Json5Value12removeMemberEPKc");

    if (!isNullVa || !isObjectVa || !isMemberVa || !indexVa || !isNumericVa || !asFloatVa || !ctorDoubleVa
        || !moveAssignVa || !dtorVa || !removeMemberVa) {
        out.notes.emplace_back("hudVignetteBoost: missing one or more Json::Value dynsym exports");
        return;
    }

    auto const [brightnessOff, getBagVa] = *hits.begin();
    out.hudVignetteBrightnessOff         = brightnessOff;
    out.uiControlGetPropertyBagVa        = getBagVa;
    out.jsonValueIsNullVa                = isNullVa;
    out.jsonValueIsObjectVa              = isObjectVa;
    out.jsonValueIsMemberVa              = isMemberVa;
    out.jsonValueIndexVa                 = indexVa;
    out.jsonValueIsNumericVa             = isNumericVa;
    out.jsonValueAsFloatVa               = asFloatVa;
    out.jsonValueCtorDoubleVa            = ctorDoubleVa;
    out.jsonValueMoveAssignVa            = moveAssignVa;
    out.jsonValueDtorVa                  = dtorVa;
    out.jsonValueRemoveMemberVa          = removeMemberVa;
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
    constexpr size_t kMetricsCap     = 288u;
    auto const [size, code, count]   = img.getFuncInsns(out.hudVignetteRendererRenderVa, kMetricsCap);
    if (!code || count == 0) {
        out.notes.emplace_back("clientGuiScaleSizeSlot/screenMetricsOff/screenMetricsSizeOff: "
                               "unable to read hudVignetteRendererRenderVa");
        return;
    }
    uint32_t                                        clientMask = (1u << 2); // x2 = ClientInstance&
    size_t const                                    scanLimit  = std::min<size_t>(count, kScanLimit);
    std::set<std::tuple<int32_t, int32_t, int32_t>> metricsCands;
    std::vector<std::tuple<size_t, int32_t, int32_t>> sretSites;
    for (size_t i = 0; i < scanLimit; ++i) {
        uint32_t const w = code[i];
        if (auto const br = decBrBlr(w); br && br->isBlr) {
            int const slot = virtualSlot(code, i);
            if (slot >= 0 && isClientVirtualCall(code, i, clientMask)) {
                size_t const jEnd = std::min(count, i + kPostBlrWindow);
                bool         foundHelper = false;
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
                    foundHelper = true;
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
                if (!foundHelper) {
                    size_t const backStart = i > 16u ? i - 16u : 0u;
                    for (size_t b = i; b > backStart;) {
                        --b;
                        uint32_t const wb = code[b];
                        if (auto const add8 = decAddXUimm(wb); add8 && add8->rd == 8 && add8->rn == 31) {
                            sretSites.emplace_back(i, slot, add8->imm);
                            break;
                        }
                        if (overwritesReg(wb, 8) || arm64decode::isBl(wb) || decBrBlr(wb)) break;
                    }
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
    if (metricsCands.empty()) {
        for (auto const& [blrIdx, slot, sretOff] : sretSites) {
            uint32_t     guiMask = 0;
            size_t const jEnd    = std::min(count, blrIdx + 96u);
            for (size_t j = blrIdx + 1u; j < jEnd; ++j) {
                uint32_t const wj = code[j];
                if (wj == kInsnRet) break;
                if (auto const lpx = decLdpXSigned(wj);
                    lpx && lpx->rn == 31 && (lpx->off == sretOff || lpx->off == sretOff + 8)) {
                    if (lpx->rt1 < 31) guiMask &= ~(1u << lpx->rt1);
                    if (lpx->rt2 < 31) guiMask |= (1u << lpx->rt2);
                    continue;
                }
                if (auto const ldx = decLdrXUimm(wj);
                    ldx && ldx->rn == 31 && (ldx->off == sretOff + 8 || ldx->off == sretOff + 16) && ldx->rt < 31) {
                    guiMask |= (1u << ldx->rt);
                    continue;
                }
                if (auto const lps = decLdpS(wj);
                    lps && lps->rn < 31 && (guiMask & (1u << lps->rn)) != 0 && lps->off > 0) {
                    bool         fcvtzsA = false;
                    bool         fcvtzsB = false;
                    bool const   fpSaved = (lps->rt1 >= 8 && lps->rt1 <= 15) && (lps->rt2 >= 8 && lps->rt2 <= 15);
                    size_t const fEnd    = std::min<size_t>(count, j + 160u);
                    for (size_t k = j + 1u; k < fEnd; ++k) {
                        uint32_t const wk = code[k];
                        if (auto const fc = decFcvtzsWS(wk)) {
                            if (fc->src == lps->rt1) fcvtzsA = true;
                            if (fc->src == lps->rt2) fcvtzsB = true;
                        }
                        if (fcvtzsA && fcvtzsB) {
                            metricsCands.emplace(slot, 0, lps->off);
                            break;
                        }
                        if (wk == kInsnRet || (!fpSaved && (arm64decode::isBl(wk) || decBrBlr(wk)))) break;
                    }
                    if (!metricsCands.empty()) break;
                    continue;
                }
                if (arm64decode::isBl(wj) || decBrBlr(wj)) {
                    guiMask &= 0x1FF80000u;
                    continue;
                }
                if (auto const mv = decMovXReg(wj)) {
                    if (mv->dst < 31) {
                        if (guiMask & (1u << mv->src)) guiMask |= (1u << mv->dst);
                        else guiMask &= ~(1u << mv->dst);
                    }
                    continue;
                }
                for (uint32_t r = 0; r < 31; ++r) {
                    if ((guiMask & (1u << r)) && overwritesReg(wj, r)) guiMask &= ~(1u << r);
                }
            }
            if (!metricsCands.empty()) break;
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

void resolveItemInUseAndVisibility(ResolveContext& ctx, auto const& unique, Addresses const& meshRefs) {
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
        if (i + 1 < n && p[i] == 0x1e201820u && p[i + 1] == 0x1e2e1001u) { // fdiv s0, s1, s0; fmov s1, #1.0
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
        if (anchors.fullScreenEffectRendererRenderVa) {
            uintptr_t const fs   = anchors.fullScreenEffectRendererRenderVa;
            uintptr_t const dist = fn > fs ? fn - fs : fs - fn;
            if (dist > 0x10000u) return true;
        }
        auto const [size, code, count] = img.getFuncInsns(fn, 0x1000 / 4);
        if (size != count * 4) return true;
        for (size_t i = 0; i < count; ++i) {
            auto const br = decBrBlr(code[i]);
            if (br && br->isBlr && virtualSlot(code, i) == 0x180 / 8) return false;
        }
        return true;
    });
    constexpr uint32_t kOnFireComponentHash = 0x7e613ff3u;
    auto const         readLpRpSlotFn       = [&](uintptr_t vt, uintptr_t slotOff) -> uintptr_t {
        uintptr_t const addr = mc::stripTag(vt) + slotOff;
        if (addr < img.relroRange.start || addr > img.relroRange.end
            || img.relroRange.end - addr < sizeof(uint64_t)) {
            return 0;
        }
        return img.resolveVeneer(mc::stripTag(img.readRelroU64(addr)));
    };
    auto const isOnFireSlot = [&](uint32_t const* code, size_t i) -> bool {
        if (!anchors.vtableLocalPlayer || !anchors.vtableRemotePlayer) return false;
        auto const& lpSlots = ctx.getSlots("LocalPlayer");
        auto const& rpSlots = ctx.getSlots("RemotePlayer");
        int const   slot    = virtualSlot(code, i);
        if (slot < 0) return false;
        if ((anchors.lpSlotCount > 0 && slot >= anchors.lpSlotCount)
            || (!lpSlots.empty() && static_cast<size_t>(slot) >= lpSlots.size())
            || (!rpSlots.empty() && static_cast<size_t>(slot) >= rpSlots.size())) {
            return false;
        }
        uintptr_t const slotOff = static_cast<uintptr_t>(slot) * sizeof(uintptr_t);
        uintptr_t const lpFn    = readLpRpSlotFn(anchors.vtableLocalPlayer, slotOff);
        uintptr_t const rpFn    = readLpRpSlotFn(anchors.vtableRemotePlayer, slotOff);
        if (!lpFn || lpFn != rpFn || !img.isText(lpFn) || !ctx.concreteEntry(lpFn)) return false;
        auto const [fnSize, fnCode, fnCount] = img.getFuncInsns(lpFn, 0x200u / 4);
        return fnCode && fnCount > 0 && fnSize == fnCount * 4
               && hasImm32Insn(fnCode, fnCount, kOnFireComponentHash);
    };
    if (overlayCands.empty()) {
        std::set<uintptr_t> fsHelperSet;
        if (anchors.fullScreenEffectRendererRenderVa) {
            for (auto callee : renderCallees(img, anchors.fullScreenEffectRendererRenderVa)) {
                if (img.funcSize(callee) >= 0x200) fsHelperSet.insert(callee);
            }
        }
        if (fsHelperSet.empty()) {
            for (uintptr_t pc : meshRefs) {
                auto const [fn, end] = img.funcBounds(pc);
                if (fn && fn <= pc && pc < end && end - fn >= 0x200 && img.isText(fn) && !img.isPltStub(fn)) {
                    fsHelperSet.insert(fn);
                }
            }
        }
        if (!fsHelperSet.empty()) {
            Addresses  fsHelpers(fsHelperSet.begin(), fsHelperSet.end());
            auto const callerMap = img.findBranchCallersBatch(fsHelpers);
            for (uintptr_t helper : fsHelpers) {
                auto it = callerMap.find(helper);
                if (it == callerMap.end()) continue;
                for (auto const& hit : it->second) {
                    if (!hit.isBl) continue;
                    auto const [fn, end] = img.funcBounds(hit.pc);
                    if (!fn || fn == anchors.fullScreenEffectRendererRenderVa || fn > hit.pc || hit.pc >= end)
                        continue;
                    size_t const fsz = end - fn;
                    if (fsz < 0x600 || fsz > 0x1000 || !ctx.concreteEntry(fn)) continue;
                    auto const [size, code, count] = img.getFuncInsns(fn, 0x1000 / 4);
                    if (size != count * 4 || !code || count == 0) continue;
                    bool          matches = false;
                    std::set<int> seenSlots;
                    for (size_t i = 0; i < count; ++i) {
                        auto const br = decBrBlr(code[i]);
                        if (!br || !br->isBlr) continue;
                        int const slot = virtualSlot(code, i);
                        if (slot == 0x180 / 8) {
                            matches = true;
                            break;
                        }
                        if (slot >= 0 && seenSlots.insert(slot).second && isOnFireSlot(code, i)) {
                            matches = true;
                            break;
                        }
                    }
                    if (matches) overlayCands.insert(fn);
                }
            }
        }
    }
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
        if (durationOffs.empty() && anchors.actorGetEffectVa) {
            auto const callerMap = img.findBranchCallersBatch({anchors.actorGetEffectVa});
            if (auto it = callerMap.find(anchors.actorGetEffectVa); it != callerMap.end()) {
                for (auto const& hit : it->second) {
                    if (!hit.isBl) continue;
                    uintptr_t const fnEnd = img.funcBounds(hit.pc).second;
                    if (fnEnd <= hit.pc + 4u) continue;
                    size_t const maxWords =
                        std::min<size_t>(24u, static_cast<size_t>((fnEnd - (hit.pc + 4u)) / 4u));
                    auto const [ap, an] = img.getInsns(hit.pc + 4u, maxWords);
                    if (!ap || an == 0) continue;
                    for (size_t m = 0; m < an; ++m) {
                        uint32_t const w = ap[m];
                        if (auto const ld = decLdrWUimm(w);
                            ld && ld->rn == 0 && ld->rt < 31 && ld->off > 0 && ld->off < 0x40) {
                            size_t const cmnEnd = std::min(an, m + 4u);
                            for (size_t k = m + 1u; k < cmnEnd; ++k) {
                                uint32_t const wk = ap[k];
                                if ((wk & 0xFFFFFC1Fu) == 0x3100041Fu && ((wk >> 5) & 0x1Fu) == ld->rt) {
                                    durationOffs.insert(ld->off);
                                    break;
                                }
                                if (wk == kInsnRet || arm64decode::isBl(wk) || decBrBlr(wk)
                                    || overwritesReg(wk, ld->rt)) {
                                    break;
                                }
                            }
                        }
                        if (w == kInsnRet || arm64decode::isBl(w) || decBrBlr(w) || overwritesReg(w, 0)) break;
                    }
                }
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
            if (!anchors.vanillaOffsetGetCameraPosVa) {
                std::set<uintptr_t> afterSlotCands;
                std::set<uintptr_t> anySlotCands;
                bool                seenSlot68 = false;
                for (size_t i = 0; i < count; ++i) {
                    if (auto const br = decBrBlr(code[i]); br && br->isBlr && virtualSlot(code, i) == 0x68 / 8) {
                        seenSlot68 = true;
                        continue;
                    }
                    if (!arm64decode::isBl(code[i])) continue;
                    auto const tgtBr = decBBl(code[i], anchors.itemInHandRendererOverlayRenderVa + i * 4);
                    if (!tgtBr || !tgtBr->isBl) continue;
                    uintptr_t const tgt = img.resolveVeneer(tgtBr->target);
                    if (!img.isText(tgt) || !ctx.concreteEntry(tgt)) continue;
                    bool         hasStp   = false;
                    bool         hasStr   = false;
                    size_t const storeEnd = std::min(count, i + 5u);
                    for (size_t k = i + 1u; k < storeEnd; ++k) {
                        if (arm64decode::isBl(code[k]) || decBrBlr(code[k])) break;
                        // stp s0, s1, [sp, #imm7*4] (opc=00, V=1, L=0, Rt2=1, Rn=31, Rt=0)
                        if ((code[k] & 0xFFC07FFFu) == 0x2D0007E0u) hasStp = true;
                        if (auto const st = decStrSUimm(code[k]); st && st->rt == 2 && st->rn == 31) hasStr = true;
                    }
                    if (hasStp && hasStr) {
                        anySlotCands.insert(tgt);
                        if (seenSlot68) afterSlotCands.insert(tgt);
                    }
                }
                auto const& chosen = !afterSlotCands.empty() ? afterSlotCands : anySlotCands;
                if (chosen.size() == 1) {
                    anchors.vanillaOffsetGetCameraPosVa = *chosen.begin();
                    if (!anchors.notes.empty()
                        && anchors.notes.back().rfind("vanillaOffsetGetCameraPosVa:", 0) == 0) {
                        anchors.notes.pop_back();
                    }
                }
            }
            if (anchors.vtableLocalPlayer && anchors.vtableRemotePlayer) {
                auto const&         lpSlots = ctx.getSlots("LocalPlayer");
                auto const&         rpSlots = ctx.getSlots("RemotePlayer");
                std::set<uintptr_t> onFireCands;
                std::set<int>       seenSlots;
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
                    uintptr_t const lpFn    = readLpRpSlotFn(anchors.vtableLocalPlayer, slotOff);
                    uintptr_t const rpFn    = readLpRpSlotFn(anchors.vtableRemotePlayer, slotOff);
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
    if (!anchors.vanillaOffsetGetCameraPosVa) {
        constexpr uint32_t  kVanillaOffsetComponentHash = 0x4f6ba419u;
        std::set<uintptr_t> seeds;
        auto                voTables = img.resolvePrimaryVtable("19VanillaOffsetSystem", nullptr, false);
        if (voTables.empty()) {
            std::set<uintptr_t> seenVt;
            for (auto const& [va, ztsName] : img.findRodataCstrSubstr("VanillaOffsetSystem", 16)) {
                (void)va;
                for (auto const& cand : img.resolvePrimaryVtable(ztsName, nullptr, false)) {
                    if (seenVt.insert(cand.vtable).second) voTables.push_back(cand);
                }
            }
        }
        for (auto const& vt : voTables) {
            if (vt.slots.size() > 6u) {
                uintptr_t const s6 = img.resolveVeneer(mc::stripTag(vt.slots[6]));
                if (img.isText(s6) && !img.isPltStub(s6)) seeds.insert(s6);
            }
        }
        if (seeds.empty()) {
            Addresses strVas;
            for (auto const& [va, text] : img.findRodataCstrSubstr("VanillaOffsetSystem::ClientSide", 8)) {
                (void)text;
                strVas.push_back(va);
            }
            if (!strVas.empty()) {
                for (auto const& [va, pcs] : img.findAdrpAddXrefsBatch(strVas)) {
                    (void)va;
                    for (auto pc : pcs) {
                        uintptr_t const fn = img.funcBounds(pc).first;
                        if (img.isText(fn) && !img.isPltStub(fn)) seeds.insert(fn);
                    }
                }
            }
        }
        std::set<uintptr_t> hashCands;
        for (uintptr_t seed : seeds) {
            uintptr_t const winEnd = seed + 0x2000u;
            for (auto it = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), seed);
                 it != img.ehStarts.end() && *it <= winEnd; ++it) {
                uintptr_t const fn = *it;
                if (!img.isText(fn) || img.isPltStub(fn) || !ctx.concreteEntry(fn)) continue;
                auto const [fsz, code, cnt] = img.getFuncInsns(fn, 0x400u);
                if (!code || cnt == 0 || fsz != cnt * 4u) continue;
                if (hasImm32Insn(code, cnt, kVanillaOffsetComponentHash)) {
                    hashCands.insert(fn);
                }
            }
        }
        if (hashCands.size() > 1u) {
            std::set<uintptr_t> vec3Cands;
            for (uintptr_t fn : hashCands) {
                auto const [fsz, code, cnt] = img.getFuncInsns(fn, 0x400u);
                (void)fsz;
                bool wS0 = false, wS1 = false, wS2 = false;
                for (size_t i = 0; i < cnt; ++i) {
                    uint32_t const w = code[i];
                    if ((w & 0xffc00000u) == 0x2d400000u || (w & 0xffc00000u) == 0x2cc00000u
                        || (w & 0xffc00000u) == 0x2d800000u) { // ldp sRt, sRt2, ...
                        uint8_t const rt  = static_cast<uint8_t>(w & 0x1fu);
                        uint8_t const rt2 = static_cast<uint8_t>((w >> 10) & 0x1fu);
                        if (rt == 0u || rt2 == 0u) wS0 = true;
                        if (rt == 1u || rt2 == 1u) wS1 = true;
                        if (rt == 2u || rt2 == 2u) wS2 = true;
                    } else if ((w & 0xffc00000u) == 0xbd400000u || (w & 0xffe00c00u) == 0xbc400000u
                               || ((w & 0xff200000u) == 0x1e200000u
                                   && (w & 0xffe0fc00u) != 0x1e202000u)) { // ldr/ldur/scalar fp -> sRd (excl. fcmp)
                        uint8_t const rd = static_cast<uint8_t>(w & 0x1fu);
                        if (rd == 0u) wS0 = true;
                        else if (rd == 1u) wS1 = true;
                        else if (rd == 2u) wS2 = true;
                    }
                }
                if (wS0 && wS1 && wS2) vec3Cands.insert(fn);
            }
            if (!vec3Cands.empty()) hashCands = std::move(vec3Cands);
        }
        if (hashCands.size() == 1u) {
            anchors.vanillaOffsetGetCameraPosVa = *hashCands.begin();
            std::erase_if(anchors.notes, [](std::string const& note) {
                return note.rfind("vanillaOffsetGetCameraPosVa:", 0) == 0;
            });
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
        bool                hasVirtualBlr = false;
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
                if (virtualSlot(p, i) >= 0) result.hasVirtualBlr = true;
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
    else if (custom.empty()) {
        std::set<uintptr_t> customFallback;
        for (auto op : operators) {
            if (!op || op == oldOp || op == newOp) continue;
            auto const calls = inspect(op);
            if (calls.tails.empty()
                && std::count(calls.direct.begin(), calls.direct.end(), out.particleEngineRenderVa) == 1
                && calls.hasVirtualBlr) {
                customFallback.insert(op);
            }
        }
        if (customFallback.size() == 1) out.particleEngineRenderCustomParticlesVa = *customFallback.begin();
    }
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
        std::set<int32_t>  tailSlotCands;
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
                        if (!wroteArg2 && (mapIdMask & (1u << 1)) != 0u) {
                            int const slot = virtualSlot(code, j);
                            if (slot >= 32) tailSlotCands.insert(slot);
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
        if (slotCands.empty()) slotCands = std::move(tailSlotCands);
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

        std::set<std::pair<uintptr_t, int32_t>> fullDataCands;
        if (!wrapperPairs.empty()) {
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
        }
        if (fullDataCands.empty()) {
            // Fallback: check direct callers of mapPacketCtors passing add x3, xSelf, #off,
            // two stack stores of #0x80 (128 width/height), and w6 = w7 = 0.
            for (uintptr_t ctor : mapPacketCtors) {
                auto it = branchCallers.find(ctor);
                if (it == branchCallers.end()) continue;
                for (auto const& hit : it->second) {
                    if (!hit.isBl) continue;
                    uintptr_t const cfn = img.funcBounds(hit.pc).first;
                    if (cfn == 0 || !img.isText(cfn) || img.isPltStub(cfn) || !ctx.concreteEntry(cfn)
                        || mapPacketCtors.count(cfn) != 0u) {
                        continue;
                    }
                    size_t const maxInsns = std::min<size_t>(
                        512u, hit.pc >= cfn ? static_cast<size_t>((hit.pc - cfn) / 4u + 1u) : 0u);
                    if (maxInsns == 0u) continue;
                    auto const [sz, ins, cnt] = img.getFuncInsns(cfn, maxInsns);
                    (void)sz;
                    if (!ins || cnt == 0u) continue;
                    uint32_t selfMask       = 1u << 0;
                    uint32_t reg128Mask     = 0u;
                    int32_t  x3SelfOff      = -1;
                    bool     w6Zero         = false;
                    bool     w7Zero         = false;
                    int      stack128Stores = 0;
                    for (size_t i = 0u; i < cnt; ++i) {
                        uint32_t const  w  = ins[i];
                        uintptr_t const pc = cfn + i * 4u;
                        if (auto const bt = decBBl(w, pc); bt && bt->isBl) {
                            if (pc == hit.pc && img.resolveVeneer(bt->target) == ctor) {
                                if (x3SelfOff > 0 && w6Zero && w7Zero && stack128Stores >= 2) {
                                    fullDataCands.emplace(cfn, x3SelfOff);
                                }
                                break;
                            }
                            selfMask   &= 0x1FF80000u;
                            reg128Mask &= 0x1FF80000u;
                            x3SelfOff   = -1;
                            w6Zero      = false;
                            w7Zero      = false;
                            continue;
                        }
                        if (auto const br = decBrBlr(w); br && br->isBlr) {
                            selfMask   &= 0x1FF80000u;
                            reg128Mask &= 0x1FF80000u;
                            x3SelfOff   = -1;
                            w6Zero      = false;
                            w7Zero      = false;
                            continue;
                        }
                        if (auto const stp = decStpWSigned(w);
                            stp && stp->rn == 31u && stp->rt1 < 31u && stp->rt2 < 31u
                            && (reg128Mask & (1u << stp->rt1)) != 0u && (reg128Mask & (1u << stp->rt2)) != 0u) {
                            stack128Stores += 2;
                            continue;
                        }
                        if (auto const st = decStrWUimm(w);
                            st && st->rn == 31u && st->rt < 31u && (reg128Mask & (1u << st->rt)) != 0u) {
                            ++stack128Stores;
                            continue;
                        }
                        if (auto const st = decStrXUimm(w);
                            st && st->rn == 31u && st->rt < 31u && (reg128Mask & (1u << st->rt)) != 0u) {
                            ++stack128Stores;
                            continue;
                        }
                        if (w == 0x2a1f03e6u || w == 0x52800006u) { // mov w6, wzr / #0
                            w6Zero     = true;
                            selfMask   &= ~(1u << 6);
                            reg128Mask &= ~(1u << 6);
                            continue;
                        }
                        if (w == 0x2a1f03e7u || w == 0x52800007u) { // mov w7, wzr / #0
                            w7Zero     = true;
                            selfMask   &= ~(1u << 7);
                            reg128Mask &= ~(1u << 7);
                            continue;
                        }
                        if ((w & 0x7fe00000u) == 0x52800000u && ((w >> 5) & 0xffffu) == 0x80u) {
                            uint32_t const rd = w & 0x1fu;
                            if (rd < 31u) {
                                reg128Mask |= (1u << rd);
                                selfMask   &= ~(1u << rd);
                                if (rd == 3u) x3SelfOff = -1;
                                if (rd == 6u) w6Zero = false;
                                if (rd == 7u) w7Zero = false;
                            }
                            continue;
                        }
                        if (auto const add = decAddXUimm(w)) {
                            if (add->rd < 31u) {
                                if (add->rd == 3u) {
                                    if (add->rn < 31u && (selfMask & (1u << add->rn)) != 0u && add->imm > 0) {
                                        x3SelfOff = add->imm;
                                    } else {
                                        x3SelfOff = -1;
                                    }
                                }
                                if (add->rd == 6u) w6Zero = false;
                                if (add->rd == 7u) w7Zero = false;
                                selfMask   &= ~(1u << add->rd);
                                reg128Mask &= ~(1u << add->rd);
                            }
                            continue;
                        }
                        if (auto const mv = decMovXReg(w)) {
                            if (mv->dst < 31u) {
                                if (mv->src < 31u && (selfMask & (1u << mv->src)) != 0u) selfMask |= (1u << mv->dst);
                                else selfMask &= ~(1u << mv->dst);
                                if (mv->src < 31u && (reg128Mask & (1u << mv->src)) != 0u) reg128Mask |= (1u << mv->dst);
                                else reg128Mask &= ~(1u << mv->dst);
                                if (mv->dst == 3u) x3SelfOff = -1;
                                if (mv->dst == 6u) w6Zero = false;
                                if (mv->dst == 7u) w7Zero = false;
                            }
                            continue;
                        }
                        for (uint32_t r = 0u; r < 29u; ++r) {
                            if (overwritesReg(w, r)) {
                                selfMask   &= ~(1u << r);
                                reg128Mask &= ~(1u << r);
                                if (r == 3u) x3SelfOff = -1;
                                if (r == 6u) w6Zero = false;
                                if (r == 7u) w7Zero = false;
                            }
                        }
                    }
                }
            }
        }
        if (fullDataCands.size() == 1u) {
            out.mapItemSavedDataGetFullDataPacketVa = fullDataCands.begin()->first;
            out.mapItemSavedDataColorsOff           = fullDataCands.begin()->second;
        } else if (wrapperPairs.empty() && fullDataCands.empty()) {
            out.notes.push_back("mapItemSavedDataGetFullDataPacketVa: no wrapper pair sharing fullCtor");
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
    if (!out.fullScreenEffectRendererRenderVa) {
        auto fserTables = img.resolvePrimaryVtable("24FullScreenEffectRenderer", nullptr, false);
        if (fserTables.empty()) {
            std::set<uintptr_t> seenVt;
            for (auto const& [va, ztsName] : img.findRodataCstrSubstr("FullScreenEffectRenderer", 16)) {
                (void)va;
                for (auto const& cand : img.resolvePrimaryVtable(ztsName, nullptr, false)) {
                    if (seenVt.insert(cand.vtable).second) fserTables.push_back(cand);
                }
            }
        }
        Addresses           vtAddrs;
        std::set<uintptr_t> dtorSlots;
        for (auto const& vt : fserTables) {
            if (vt.vtable) vtAddrs.push_back(vt.vtable);
            for (size_t s = 0; s < std::min<size_t>(vt.slots.size(), 2u); ++s) {
                uintptr_t const fn = img.resolveVeneer(mc::stripTag(vt.slots[s]));
                if (fn) dtorSlots.insert(fn);
            }
        }
        std::set<uintptr_t> ctors;
        if (!vtAddrs.empty()) {
            for (auto const& [vt, pcs] : img.findAdrpAddXrefsBatch(vtAddrs)) {
                (void)vt;
                for (auto pc : pcs) {
                    uintptr_t const fn = img.funcBounds(pc).first;
                    if (fn && img.isText(fn) && !img.isPltStub(fn) && ctx.concreteEntry(fn) && !dtorSlots.count(fn)) {
                        ctors.insert(fn);
                    }
                }
            }
        }
        if (ctors.size() == 1u) {
            uintptr_t const     ctorVa = *ctors.begin();
            uintptr_t const     winEnd = ctorVa + 0x5000u;
            std::set<uintptr_t> fserCands;
            for (auto it = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), ctorVa);
                 it != img.ehStarts.end() && *it <= winEnd; ++it) {
                uintptr_t const fn = *it;
                if (fn == ctorVa || !img.isText(fn) || img.isPltStub(fn) || !ctx.concreteEntry(fn)) continue;
                auto const [fsz, p, n] = img.getFuncInsns(fn, 0x2000u / 4u);
                if (!p || n == 0 || fsz < 0x800u || fsz > 0x2000u || n * 4u != fsz) continue;
                size_t halfCnt = 0;
                for (size_t i = 0; i < n; ++i) {
                    if ((p[i] & 0xffffffe0u) == 0x1e2c1000u) ++halfCnt; // fmov sD, #0.5
                }
                if (halfCnt >= 4u) fserCands.insert(fn);
            }
            if (fserCands.size() > 1u) {
                std::set<uintptr_t> scopeCallers;
                for (auto fn : fserCands) {
                    auto const [fsz, p, n] = img.getFuncInsns(fn, 0x2000u / 4u);
                    (void)fsz;
                    for (size_t i = 0; i < n; ++i) {
                        if (auto const target = renderCall(img, fn, p, i); target && scopingPredicate(img, target)) {
                            scopeCallers.insert(fn);
                            break;
                        }
                    }
                }
                if (!scopeCallers.empty()) fserCands = std::move(scopeCallers);
            }
            if (fserCands.size() > 1u) {
                std::set<uintptr_t> igpsFnSet;
                for (auto const& vt : img.resolvePrimaryVtable("16InGamePlayScreen", &cache, false)) {
                    for (uintptr_t rawFn : vt.slots) {
                        uintptr_t const sfn = img.resolveVeneer(mc::stripTag(rawFn));
                        if (img.isText(sfn) && !img.isPltStub(sfn)) igpsFnSet.insert(sfn);
                    }
                }
                if (ctx.igpsRenderLevelVa) igpsFnSet.insert(ctx.igpsRenderLevelVa);
                if (!igpsFnSet.empty()) {
                    Addresses const     candVec(fserCands.begin(), fserCands.end());
                    auto const          callerMap = img.findBranchCallersBatch(candVec);
                    std::set<uintptr_t> fromIgps;
                    for (auto fn : fserCands) {
                        if (auto it = callerMap.find(fn); it != callerMap.end()) {
                            for (auto const& h : it->second) {
                                if (igpsFnSet.count(img.funcBounds(h.pc).first)) {
                                    fromIgps.insert(fn);
                                    break;
                                }
                            }
                        }
                    }
                    if (!fromIgps.empty()) fserCands = std::move(fromIgps);
                }
            }
            if (fserCands.size() == 1u) {
                out.fullScreenEffectRendererRenderVa = *fserCands.begin();
                if (!out.notes.empty()
                    && out.notes.back().rfind("fullScreenEffectRendererRenderVa:", 0) == 0) {
                    out.notes.pop_back();
                }
            }
        }
    }
    auto hud = functions(opacity, 0x300, 0x1000);
    auto const tables = img.resolvePrimaryVtable(vignette, &cache, false);
    if (tables.size() == 1 && !tables.front().slots.empty()) {
        auto const& slots = tables.front().slots;
        std::erase_if(hud, [&](uintptr_t fn) { return std::find(slots.begin(), slots.end(), fn) == slots.end(); });
    }
    unique("hudVignetteRendererRenderVa", hud, out.hudVignetteRendererRenderVa);
    resolveHudVignetteBoostAnchors(ctx);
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
    if (maps.empty()) {
        maps = functions(mapId, 0x20, 0x180);
        std::erase_if(maps, [&](uintptr_t fn) {
            auto const [size, p, n] = img.getFuncInsns(fn);
            if (size != n * 4
                || std::none_of(p, p + n, [](uint32_t w) { return (w & 0xffffffe0u) == 0x52800100u; })) {
                return true; // mov wR,#8
            }
            bool invalid = false;
            for (size_t i = 0; i < n; ++i) {
                if (p[i] == 0x92800000u) invalid = true; // mov x0,#-1
                else if (invalid && p[i] == kInsnRet) return false;
                else if (overwritesReg(p[i], 0) || decBBl(p[i], fn + 4 * i) || decBrBlr(p[i])) invalid = false;
            }
            return true;
        });
    }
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
                    bool hasLdr3c0 = false;
                    if (!hasMov78NearBl) {
                        for (size_t i = 0; i < count; ++i) {
                            if (auto const ld = decLdrXUimm(code[i]);
                                ld && ld->rn != 31 && ld->rt < 31 && ld->off == 0x3c0) {
                                hasLdr3c0 = true;
                                break;
                            }
                        }
                    }
                    if (hasMov78NearBl || hasLdr3c0) onScreenCands.insert(nextFn);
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
    resolveItemInUseAndVisibility(ctx, unique, meshRefs);
}

void resolveAnimCompAndUseSync(ResolveContext const& ctx, AndroidGameAnchors& out) {
    auto const& img = ctx.img;

    auto const isCodeAddr = [&](uintptr_t va) -> bool {
        return va != 0 && img.isText(va) && !img.isPltStub(va);
    };
    auto const resolveBl = [&](uint32_t const* code, uintptr_t baseVa, size_t idx) -> uintptr_t {
        auto const b = decBBl(code[idx], baseVa + idx * 4u);
        if (!b || !b->isBl) return 0;
        auto const target = img.resolveCallTarget(b->target);
        return isCodeAddr(target) ? target : 0;
    };
    auto const readSlotFn = [&](uintptr_t vt, size_t slot) -> uintptr_t {
        uintptr_t const addr = mc::stripTag(vt) + slot * sizeof(uintptr_t);
        if (addr < img.relroRange.start || addr > img.relroRange.end
            || img.relroRange.end - addr < sizeof(uint64_t)) {
            return 0;
        }
        return img.resolveVeneer(mc::stripTag(img.readRelroU64(addr)));
    };
    auto const isSubXImm1 = [](uint32_t w) -> std::optional<AddImmOp> {
        if (auto const s = decSubXUimm(w); s && s->imm == 1) return s;
        if ((w & 0xFFC00000u) == 0xF1000000u && ((w >> 10) & 0xFFFu) == 1u) {
            return AddImmOp{
                static_cast<uint8_t>(w & 0x1Fu),
                static_cast<uint8_t>((w >> 5) & 0x1Fu),
                1,
            };
        }
        return std::nullopt;
    };
    auto const isLdarX = [](uint32_t w) -> bool { return (w & 0xFFFFFC00u) == 0xC8DFFC00u; };
    auto const isBHi   = [](uint32_t w) -> bool { return (w & 0xFF00001Fu) == 0x54000008u; };
    auto const isTbzOrTbnz = [](uint32_t w) -> bool { return (w & 0x7E000000u) == 0x36000000u; };
    auto const isSetFirstPersonFlagFn = [&](uintptr_t fn) -> bool {
        if (!isCodeAddr(fn)) return false;
        auto const [sz, fc, fcnt] = img.getFuncInsns(fn, 4u);
        if (!fc || sz != 8u || fcnt != 2u || fc[1] != kInsnRet) return false;
        auto const st = decStrbUimm(fc[0]);
        return st && st->rt == 1u && st->rn == 0u && st->off > 0;
    };
    auto const findStampOffFrom = [&](uint32_t const* code, size_t count, size_t start, size_t maxLook,
                                      bool requireStartAtZero, uint8_t initAnimReg) -> int32_t {
        size_t const end = std::min(count, start + maxLook);
        uint8_t animReg  = initAnimReg;
        for (size_t i = start; i < end; ++i) {
            if (!requireStartAtZero) {
                if (auto const mv = decMovXReg(code[i]); mv && mv->src == animReg && mv->dst < 31u) {
                    animReg = mv->dst;
                    continue;
                }
            }
            if (requireStartAtZero && i != start) break;
            if (i + 2u >= count) break;
            auto const ld = decLdrWUimm(code[i]);
            if (!ld || ld->rn != animReg || ld->off < 0) continue;
            auto const cmpReg = decCmpWImm(code[i + 1u], 5u);
            if (!cmpReg || *cmpReg != ld->rt || !isBHi(code[i + 2u])) continue;
            size_t const ldarEnd = std::min(count, i + 18u);
            for (size_t j = i + 3u; j < ldarEnd; ++j) {
                if (code[j] == kInsnRet) break;
                if (!isLdarX(code[j])) continue;
                uint8_t const ldarRt = static_cast<uint8_t>(code[j] & 0x1Fu);
                size_t const  subEnd = std::min(count, j + 6u);
                for (size_t k = j + 1u; k < subEnd; ++k) {
                    auto const sub = isSubXImm1(code[k]);
                    if (!sub || sub->rn != ldarRt) continue;
                    size_t const stEnd = std::min(count, k + 6u);
                    for (size_t m = k + 1u; m < stEnd; ++m) {
                        auto const st = decStrXUimm(code[m]);
                        if (st && st->rn == animReg && st->rt == sub->rd && st->off >= 0) {
                            return st->off;
                        }
                    }
                }
            }
        }
        return -1;
    };
    auto const inspectAnimCompInvalidate = [&](uintptr_t fn) -> int32_t {
        if (!isCodeAddr(fn)) return -1;
        auto const [sz, fc, fcnt] = img.getFuncInsns(fn, 64u);
        if (!fc || fcnt < 6u || sz != fcnt * 4u) return -1;
        if (std::find(fc, fc + fcnt, kInsnRet) == fc + fcnt) return -1;
        return findStampOffFrom(fc, fcnt, 0u, 1u, true, 0u);
    };
    auto const isMagicDiv5 = [&](uint32_t const* code, size_t mulIdx, uint8_t reg) -> bool {
        uint8_t  curReg = reg;
        uint64_t val    = 0;
        uint64_t mask   = 0;
        bool     addOne = false;
        size_t const floorIdx = mulIdx > 32u ? mulIdx - 32u : 0u;
        for (size_t k = mulIdx; k > floorIdx;) {
            --k;
            uint32_t const wk = code[k];
            if (auto const mv = decMovXReg(wk); mv && mv->dst == curReg && mv->src < 31u) {
                curReg = mv->src;
                continue;
            }
            if (auto const ad = decAddXUimm(wk); ad && ad->rd == curReg && ad->imm == 1 && !addOne && mask == 0u) {
                addOne = true;
                curReg = ad->rn;
                continue;
            }
            if (wk == (0xB2400000u | (static_cast<uint32_t>(curReg) << 5) | curReg) && !addOne && mask == 0u) {
                addOne = true;
                continue;
            }
            // orr xD, xzr, #0xcccccccccccccccc (N=0, immr=2, imms=0x39, Rn=31)
            if (wk == (0xB202E7E0u | curReg)) {
                uint64_t const base = 0xCCCCCCCCCCCCCCCCULL;
                uint64_t       res  = val | (base & ~mask);
                if (addOne) res += 1u;
                return res == 0xCCCCCCCCCCCCCCCDULL;
            }
            if ((wk & 0xFF800000u) == 0xF2800000u && (wk & 0x1Fu) == curReg) { // movk Xd
                uint32_t const hw    = (wk >> 21) & 3u;
                uint64_t const chunk = static_cast<uint64_t>((wk >> 5) & 0xFFFFu);
                if (((mask >> (hw * 16u)) & 0xFFFFu) == 0u) {
                    val |= chunk << (hw * 16u);
                    mask |= 0xFFFFULL << (hw * 16u);
                }
                continue;
            }
            if ((wk & 0xFF800000u) == 0xD2800000u && (wk & 0x1Fu) == curReg) { // movz Xd
                uint32_t const hw   = (wk >> 21) & 3u;
                uint64_t const base = static_cast<uint64_t>((wk >> 5) & 0xFFFFu) << (hw * 16u);
                uint64_t       res  = val | (base & ~mask);
                if (addOne) res += 1u;
                return res == 0xCCCCCCCCCCCCCCCDULL;
            }
            if ((wk & 0xFF800000u) == 0x92800000u && (wk & 0x1Fu) == curReg) { // movn Xd
                uint32_t const hw   = (wk >> 21) & 3u;
                uint64_t const base = ~(static_cast<uint64_t>((wk >> 5) & 0xFFFFu) << (hw * 16u));
                uint64_t       res  = val | (base & ~mask);
                if (addOne) res += 1u;
                return res == 0xCCCCCCCCCCCCCCCDULL;
            }
            if (overwritesReg(wk, curReg)) break;
            if ((arm64decode::isBl(wk) || decBrBlr(wk)) && curReg < 19u) break;
        }
        return false;
    };
    auto const findMovImm = [](uint32_t const* code, size_t idx, uint8_t reg) -> int32_t {
        uint8_t curReg = reg;
        size_t const floorIdx = idx > 24u ? idx - 24u : 0u;
        for (size_t k = idx; k > floorIdx;) {
            --k;
            uint32_t const wk = code[k];
            if (auto const mv = decMovWReg(wk); mv && mv->dst == curReg && mv->src < 31u) {
                curReg = mv->src;
                continue;
            }
            if (auto const mv = decMovXReg(wk); mv && mv->dst == curReg && mv->src < 31u) {
                curReg = mv->src;
                continue;
            }
            if (auto const mz = decMovzW(wk); mz && mz->rd == curReg) {
                return static_cast<int32_t>(mz->imm16);
            }
            if ((wk & 0xFFE00000u) == 0xD2800000u && (wk & 0x1Fu) == curReg) {
                return static_cast<int32_t>((wk >> 5) & 0xFFFFu);
            }
            if (overwritesReg(wk, curReg)) break;
            if ((arm64decode::isBl(wk) || decBrBlr(wk)) && curReg < 19u) break;
        }
        return -1;
    };

    // Single batched lookup for both molang variable strings.
    constexpr std::string_view kStrFirstPerson = "variable.is_first_person";
    constexpr std::string_view kStrItemSlot    = "context.item_slot";
    auto const strCache = img.findRodataCstrExactBatch({kStrFirstPerson, kStrItemSlot});
    std::vector<uintptr_t> fpVas, itemSlotVas, allStrVas;
    if (auto it = strCache.find(kStrFirstPerson); it != strCache.end()) {
        fpVas = it->second;
        allStrVas.insert(allStrVas.end(), fpVas.begin(), fpVas.end());
    }
    if (auto it = strCache.find(kStrItemSlot); it != strCache.end()) {
        itemSlotVas = it->second;
        allStrVas.insert(allStrVas.end(), itemSlotVas.begin(), itemSlotVas.end());
    }
    auto const strRefs = allStrVas.empty()
                             ? std::unordered_map<uintptr_t, std::vector<uintptr_t>>{}
                             : img.findAdrpAddXrefsBatch(allStrVas);

    // 1) First-person render func: unique function with >= 4 refs to "variable.is_first_person".
    {
        std::unordered_map<uintptr_t, std::vector<uintptr_t>> fpFnRefs;
        for (auto va : fpVas) {
            auto it = strRefs.find(va);
            if (it == strRefs.end()) continue;
            for (auto pc : it->second) {
                uintptr_t const fn = img.funcBounds(pc).first;
                if (isCodeAddr(fn)) fpFnRefs[fn].push_back(pc);
            }
        }
        std::vector<uintptr_t> fpCands;
        for (auto const& [fn, pcs] : fpFnRefs) {
            if (pcs.size() >= 4u) fpCands.push_back(fn);
        }
        if (fpCands.size() == 1u) {
            uintptr_t const fpFn = fpCands.front();
            auto const [sz, code, cnt] = img.getFuncInsns(fpFn, 4096u);
            if (code && cnt > 0u) {
                size_t const scanStart = 0u;
                std::set<std::tuple<int32_t, uintptr_t, int32_t>> animMatches;
                std::set<uintptr_t>                               setFlagMatches;
                std::set<int32_t>                                 setFlagOffMatches;
                for (size_t c = scanStart; c < cnt; ++c) {
                    auto const br = decBrBlr(code[c]);
                    if (!br || !br->isBlr) continue;
                    // Walk back up to 6 insns for ldr xF, [xV, #slotOff] and ldr xV, [xR, #0].
                    int32_t slotOff   = -1;
                    uint8_t vtableReg = 31u;
                    uint8_t actorReg  = 31u;
                    size_t  vloadIdx  = c;
                    for (size_t j = c; j > 0u && c - j <= 6u;) {
                        --j;
                        auto const ld = decLdrXUimm(code[j]);
                        if (!ld) continue;
                        if (slotOff < 0 && ld->rt == br->rn && ld->off > 0 && ld->rn < 31u) {
                            slotOff   = ld->off;
                            vtableReg = ld->rn;
                        } else if (slotOff > 0 && ld->rt == vtableReg && ld->off == 0 && ld->rn < 31u) {
                            actorReg = ld->rn;
                            vloadIdx = j;
                            break;
                        }
                    }
                    if (slotOff <= 0 || actorReg >= 31u) continue;
                    // Verify x0 holds actorReg before blr xF (either already 0 or moved from actorReg).
                    bool selfInX0 = (actorReg == 0u);
                    if (!selfInX0) {
                        for (size_t j = c; j > 0u && c - j <= 6u;) {
                            --j;
                            if (auto const mv = decMovXReg(code[j]); mv && mv->dst == 0u) {
                                selfInX0 = (mv->src == actorReg);
                                break;
                            }
                            if (overwritesReg(code[j], 0u)) break;
                        }
                    }
                    if (!selfInX0) continue;

                    // Case A (out-of-line invalidate): immediate bl <invalidate> after blr.
                    uintptr_t invVa    = 0;
                    int32_t   stampOff = -1;
                    if (c + 1u < cnt) {
                        if (uintptr_t const tgt = resolveBl(code, fpFn, c + 1u)) {
                            int32_t const s = inspectAnimCompInvalidate(tgt);
                            if (s >= 0) {
                                invVa    = tgt;
                                stampOff = s;
                            }
                        }
                    }
                    // Case B (inlined invalidate): scan up to 24 insns after blr.
                    if (stampOff < 0 && c + 1u < cnt) {
                        stampOff = findStampOffFrom(code, cnt, c + 1u, 24u, false, 0u);
                    }
                    if (stampOff < 0) continue;

                    animMatches.emplace(slotOff, invVa, stampOff);

                    // Optional preceding: mov x0, xR; mov w1, #1/#0; bl <setFlag>.
                    bool foundSetFlagCall = false;
                    size_t const backFloor = vloadIdx > 12u ? vloadIdx - 12u : 0u;
                    for (size_t k = vloadIdx; k > backFloor;) {
                        --k;
                        uintptr_t const tgt = resolveBl(code, fpFn, k);
                        if (!tgt || !isSetFirstPersonFlagFn(tgt)) continue;
                        bool hasArg1 = false;
                        size_t const argFloor = k > 4u ? k - 4u : 0u;
                        for (size_t a = k; a > argFloor;) {
                            --a;
                            if (decMovWWzr(code[a]) == 1u || decMovWImm1(code[a]) == 1u
                                || (code[a] & 0xFFFFFC1Fu) == 0x12000001u) {
                                hasArg1 = true;
                                break;
                            }
                            if (overwritesReg(code[a], 1u)) break;
                        }
                        if (hasArg1) {
                            setFlagMatches.insert(tgt);
                            foundSetFlagCall = true;
                        }
                        break;
                    }
                    // Inlined fallback: strb wR, [xActor, #off] scheduled between backFloor and blr.
                    if (!foundSetFlagCall) {
                        for (size_t k = c; k > backFloor;) {
                            --k;
                            if (resolveBl(code, fpFn, k) != 0 || decBrBlr(code[k]) || code[k] == kInsnRet) break;
                            if (auto const st = decStrbUimm(code[k]);
                                st && st->rn == actorReg && st->off >= 0x200 && st->off <= 0x2000) {
                                setFlagOffMatches.insert(st->off);
                                break;
                            }
                        }
                    }
                }
                if (animMatches.size() == 1u) {
                    auto const [slotOff, invVa, stampOff] = *animMatches.begin();
                    out.actorGetAnimCompSlotOff = slotOff;
                    if (invVa != 0) out.animCompInvalidateVa = invVa;
                    out.animCompStampOff = stampOff;
                }
                if (setFlagMatches.size() == 1u) {
                    out.playerSetFirstPersonAnimFlagVa = *setFlagMatches.begin();
                } else if (setFlagMatches.empty() && setFlagOffMatches.size() == 1u) {
                    out.playerFirstPersonAnimFlagOff = *setFlagOffMatches.begin();
                }
            }
        }
    }

    // 2) setupAttachableNoChecks ("context.item_slot") -> tail-branch caller setupAttachable.
    {
        std::set<uintptr_t> noChecksFns;
        for (auto va : itemSlotVas) {
            auto it = strRefs.find(va);
            if (it == strRefs.end()) continue;
            for (auto pc : it->second) {
                uintptr_t const fn = img.funcBounds(pc).first;
                if (isCodeAddr(fn)) noChecksFns.insert(fn);
            }
        }
        if (!noChecksFns.empty()) {
            std::vector<uintptr_t> const ncVec(noChecksFns.begin(), noChecksFns.end());
            auto const                   callerMap = img.findBranchCallersBatch(ncVec);
            std::set<std::tuple<int32_t, int32_t, int32_t, uintptr_t>> attachCands;
            for (auto ncFn : noChecksFns) {
                auto it = callerMap.find(ncFn);
                if (it == callerMap.end()) continue;
                for (auto const& hit : it->second) {
                    if (hit.isBl) continue;
                    uintptr_t const callerFn = img.funcBounds(hit.pc).first;
                    if (!isCodeAddr(callerFn) || callerFn == ncFn) continue;
                    auto const [sz, code, cnt] = img.getFuncInsns(callerFn, 1024u);
                    (void)sz;
                    if (!code || cnt < 8u) continue;
                    for (size_t i = 0u; i + 2u < cnt; ++i) {
                        uint32_t const wSub = code[i];
                        // sub xA, xE, xB (64-bit register subtract, unshifted).
                        if ((wSub & 0xFFE0FC00u) != 0xCB000000u) continue;
                        uint8_t const subRd = static_cast<uint8_t>(wSub & 0x1Fu);
                        uint8_t const subRn = static_cast<uint8_t>((wSub >> 5) & 0x1Fu);
                        uint8_t const subRm = static_cast<uint8_t>((wSub >> 16) & 0x1Fu);
                        if (subRd >= 31u || subRn >= 31u || subRm >= 31u) continue;

                        size_t  asrIdx = 0u;
                        uint8_t asrRd  = 31u;
                        size_t const asrEnd = std::min(cnt, i + 5u);
                        for (size_t j = i + 1u; j < asrEnd; ++j) {
                            if ((code[j] & 0xFFFFFC00u) == 0x9344FC00u
                                && static_cast<uint8_t>((code[j] >> 5) & 0x1Fu) == subRd) {
                                asrIdx = j;
                                asrRd  = static_cast<uint8_t>(code[j] & 0x1Fu);
                                break;
                            }
                        }
                        if (asrRd >= 31u) continue;

                        size_t mulIdx = 0u;
                        size_t const mulEnd = std::min(cnt, asrIdx + 7u);
                        for (size_t j = asrIdx + 1u; j < mulEnd; ++j) {
                            if ((code[j] & 0xFFE0FC00u) != 0x9B007C00u) continue;
                            uint8_t const rn = static_cast<uint8_t>((code[j] >> 5) & 0x1Fu);
                            uint8_t const rm = static_cast<uint8_t>((code[j] >> 16) & 0x1Fu);
                            if (rn == asrRd && isMagicDiv5(code, j, rm)) {
                                mulIdx = j;
                                break;
                            }
                            if (rm == asrRd && isMagicDiv5(code, j, rn)) {
                                mulIdx = j;
                                break;
                            }
                        }
                        if (mulIdx == 0u) continue;

                        // Children vector offset immediately before sub.
                        int32_t childrenOff = -1;
                        size_t const preFloor = i > 16u ? i - 16u : 0u;
                        for (size_t k = i; k > preFloor;) {
                            --k;
                            // Case A (66.1): bl <getter> where getter is add x0, x0, #off; ret.
                            if (uintptr_t const g = resolveBl(code, callerFn, k)) {
                                auto const [gsz, gc, gcnt] = img.getFuncInsns(g, 4u);
                                if (gc && gsz == 8u && gcnt == 2u && gc[1] == kInsnRet) {
                                    if (auto const ad = decAddXUimm(gc[0]);
                                        ad && ad->rd == 0u && ad->rn == 0u && ad->imm > 0) {
                                        childrenOff = ad->imm;
                                        break;
                                    }
                                }
                            }
                            // Case B (10.4): ldr xH, [xB, #off+8]; ldr xL, [xB, #off] (or ldp).
                            if (auto const lp = decLdpXSigned(code[k]);
                                lp && lp->off > 0 && lp->rn < 31u
                                && ((lp->rt1 == subRm && lp->rt2 == subRn)
                                    || (lp->rt1 == subRn && lp->rt2 == subRm))) {
                                childrenOff = lp->off;
                                break;
                            }
                            if (k > preFloor) {
                                auto const l1 = decLdrXUimm(code[k]);
                                auto const l0 = decLdrXUimm(code[k - 1u]);
                                if (l0 && l1 && l0->rn == l1->rn && l0->rn < 31u) {
                                    if (l0->off == l1->off + 8 && l1->off > 0
                                        && ((l0->rt == subRn && l1->rt == subRm)
                                            || (l0->rt == subRm && l1->rt == subRn))) {
                                        childrenOff = l1->off;
                                        break;
                                    }
                                    if (l1->off == l0->off + 8 && l0->off > 0
                                        && ((l1->rt == subRn && l0->rt == subRm)
                                            || (l1->rt == subRm && l0->rt == subRn))) {
                                        childrenOff = l0->off;
                                        break;
                                    }
                                }
                            }
                        }
                        if (childrenOff <= 0) continue;

                        // Child stride from mov wS, #imm used in madd/smaddl/umaddl right after mul.
                        int32_t childStride = -1;
                        size_t  maddIdx     = 0u;
                        size_t const maddEnd = std::min(cnt, mulIdx + 24u);
                        for (size_t j = mulIdx + 1u; j < maddEnd; ++j) {
                            uint32_t const wj = code[j];
                            if ((wj & 0xFFE08000u) != 0x9B000000u && (wj & 0xFFE08000u) != 0x9B200000u
                                && (wj & 0xFFE08000u) != 0x9BA00000u) {
                                continue;
                            }
                            uint8_t const rn = static_cast<uint8_t>((wj >> 5) & 0x1Fu);
                            uint8_t const rm = static_cast<uint8_t>((wj >> 16) & 0x1Fu);
                            for (uint8_t reg : {rn, rm}) {
                                int32_t const imm = findMovImm(code, j, reg);
                                if (imm >= 16 && imm <= 0x1000 && (imm % 8) == 0) {
                                    childStride = imm;
                                    maddIdx     = j;
                                    break;
                                }
                            }
                            if (childStride > 0) break;
                        }
                        if (childStride <= 0) continue;

                        // bl <getOrCreateChild> after madd: first 24 insns contain pre-indexed ldr xN, [xM, #ptrOff]!.
                        int32_t   childPtrOff = -1;
                        uintptr_t invVa       = 0;
                        size_t const callEnd  = std::min(cnt, maddIdx + 24u);
                        for (size_t j = maddIdx + 1u; j < callEnd; ++j) {
                            uintptr_t const tgt = resolveBl(code, callerFn, j);
                            if (!tgt) continue;
                            auto const [tsz, tc, tcnt] = img.getFuncInsns(tgt, 24u);
                            (void)tsz;
                            if (!tc) continue;
                            for (size_t t = 0u; t < std::min<size_t>(tcnt, 24u); ++t) {
                                uint32_t const wt = tc[t];
                                if ((wt & 0xFFE00C00u) == 0xF8400C00u) {
                                    int32_t const off = static_cast<int32_t>(signExt((wt >> 12) & 0x1FFu, 9));
                                    if (off >= 0 && off + static_cast<int32_t>(sizeof(uintptr_t)) <= childStride) {
                                        childPtrOff = off;
                                        break;
                                    }
                                }
                            }
                            if (childPtrOff >= 0) {
                                if (out.animCompInvalidateVa == 0) {
                                    size_t const invEnd = std::min(cnt, j + 16u);
                                    for (size_t m = j + 1u; m < invEnd; ++m) {
                                        uintptr_t const itgt = resolveBl(code, callerFn, m);
                                        if (itgt && inspectAnimCompInvalidate(itgt) >= 0) {
                                            invVa = itgt;
                                            break;
                                        }
                                    }
                                }
                                break;
                            }
                        }
                        if (childPtrOff >= 0) {
                            attachCands.emplace(childrenOff, childStride, childPtrOff, invVa);
                            break;
                        }
                    }
                }
            }
            if (attachCands.size() == 1u) {
                auto const [childrenOff, childStride, childPtrOff, invVa] = *attachCands.begin();
                out.animCompChildrenOff = childrenOff;
                out.animCompChildStride = childStride;
                out.animCompChildPtrOff = childPtrOff;
                if (out.animCompInvalidateVa == 0 && invVa != 0) {
                    out.animCompInvalidateVa = invVa;
                }
            }
        }
    }

    // 3) RemotePlayer::normalTick item-use anchors.
    if (out.vtableRemotePlayer != 0 && out.vtablePlayer != 0) {
        auto const isMovW1_4 = [](uint32_t w) -> bool {
            if (auto const mz = decMovzW(w); mz && mz->rd == 1u && mz->imm16 == 4u) return true;
            return w == 0x321E03E1u; // orr w1, wzr, #4
        };
        auto const isStatusFlagFn = [&](uintptr_t fn) -> bool {
            if (!isCodeAddr(fn)) return false;
            if (out.entityGetStatusFlagVa != 0 && fn == out.entityGetStatusFlagVa) return true;
            auto const [sz, fc, fcnt] = img.getFuncInsns(fn, 256u);
            (void)sz;
            if (!fc || fcnt == 0u) return false;
            if (hasImm32Insn(fc, fcnt, 0xc67426f3u)) return true;
            if (out.entityGetStatusFlagVa != 0) {
                size_t const lim = std::min<size_t>(fcnt, 24u);
                for (size_t i = 0u; i < lim; ++i) {
                    auto const b = decBBl(fc[i], fn + i * 4u);
                    if (!b) continue;
                    if (img.resolveCallTarget(b->target) == out.entityGetStatusFlagVa) return true;
                }
            }
            return false;
        };
        auto const returnsBoolBit = [](uint32_t const* fc, size_t fcnt) -> bool {
            for (size_t i = 0u; i < fcnt; ++i) {
                uint32_t const w = fc[i];
                if (isEorWImm1(w)) return true;
                if ((w & 0xFFE0FC00u) == 0x0A200000u) return true; // bic wD, wN, wM
                if ((w & 0xFFC00000u) == 0x12000000u && ((w >> 10) & 0x3Fu) == 0u
                    && ((w >> 16) & 0x3Fu) == 0u) { // and wD, wN, #1
                    return true;
                }
                if ((w & 0xFFE00800u) == 0x1A800000u) return true; // csel / csinc / cset wD
            }
            return false;
        };
        auto const isPlayerIsUsingItemFn = [&](uintptr_t fn, uintptr_t flagFn) -> bool {
            if (!isCodeAddr(fn) || fn == flagFn || fn == out.entityGetStatusFlagVa
                || fn == out.playerGetSuppliesVa) {
                return false;
            }
            auto const [sz, fc, fcnt] = img.getFuncInsns(fn, 16u);
            if (!fc || fcnt < 2u || fcnt > 12u || sz != fcnt * 4u) return false;
            bool hasIsNullCall = false;
            for (size_t i = 0u; i < fcnt; ++i) {
                auto const b = decBBl(fc[i], fn + i * 4u);
                if (!b) continue;
                uintptr_t const tgt = img.resolveCallTarget(b->target);
                if (!isCodeAddr(tgt) || tgt == fn) continue;
                auto const [csz, cc, ccnt] = img.getFuncInsns(tgt, 80u);
                (void)csz;
                if (cc && ccnt > 0u && returnsBoolBit(cc, ccnt)) {
                    hasIsNullCall = true;
                    break;
                }
            }
            if (!hasIsNullCall) return false;
            return returnsBoolBit(fc, fcnt);
        };

        struct UseSyncCand {
            bool      matchesEntityFlag     = false;
            uintptr_t isUsingVa             = 0;
            uintptr_t itemStackIsNullVa     = 0;
            int32_t   itemInUseOff          = -1;
            uintptr_t getSuppliesVa         = 0;
            int32_t   suppliesOff           = -1;
            int32_t   suppliesGateOff       = -1;
            bool      suppliesGateSkipIfNZ  = false;
            int32_t   suppliesContainerOff  = -1;
            int32_t   suppliesSelectedOff   = -1;
            int32_t   containerGetItemOff   = -1;
            uintptr_t getSelectedItemVa     = 0;
            uintptr_t getMaxUseDurVa        = 0;
            int32_t   itemGetMaxUseDurOff   = -1;
            uintptr_t startUsingVa          = 0;
            uintptr_t stopUsingVa           = 0;
            bool      startHasSource        = false;
        };
        auto const decCbzOrCbnzW = [](uint32_t w, uintptr_t pc)
            -> std::optional<std::tuple<bool, uint8_t, uintptr_t>> {
            uint32_t const op = w & 0xFF000000u;
            if (op != 0x34000000u && op != 0x35000000u) return std::nullopt;
            int64_t const disp = signExt((w >> 5) & 0x7FFFFu, 19) * 4;
            return std::tuple<bool, uint8_t, uintptr_t>{
                op == 0x35000000u,
                static_cast<uint8_t>(w & 0x1Fu),
                static_cast<uintptr_t>(static_cast<int64_t>(pc) + disp),
            };
        };
        std::vector<UseSyncCand> cands;
        size_t const maxSlots = out.playerSlotCount > 0
                                    ? std::min<size_t>(40u, static_cast<size_t>(out.playerSlotCount))
                                    : 40u;
        for (size_t s = 0u; s < maxSlots; ++s) {
            uintptr_t const rpFn = readSlotFn(out.vtableRemotePlayer, s);
            uintptr_t const pFn  = readSlotFn(out.vtablePlayer, s);
            if (!isCodeAddr(rpFn) || !isCodeAddr(pFn) || rpFn == pFn) continue;
            auto const [sz, code, cnt] = img.getFuncInsns(rpFn, 1024u);
            (void)sz;
            if (!code || cnt < 8u) continue;

            // Collect (movIdx, blIdx, flagFn) sequences matching `mov w1, #4; bl <flagFn>`.
            struct FlagSeq {
                size_t    movIdx = 0;
                size_t    blIdx  = 0;
                uintptr_t fn     = 0;
            };
            std::vector<FlagSeq> seqs;
            for (size_t i = 0u; i + 1u < cnt; ++i) {
                if (!isMovW1_4(code[i])) continue;
                size_t const lim = std::min(cnt, i + 4u);
                for (size_t j = i + 1u; j < lim; ++j) {
                    if (uintptr_t const tgt = resolveBl(code, rpFn, j)) {
                        if (isStatusFlagFn(tgt)) seqs.push_back({i, j, tgt});
                        break;
                    }
                    if (overwritesReg(code[j], 1u) || decBrBlr(code[j]) || code[j] == kInsnRet) break;
                }
            }
            if (seqs.size() != 2u || seqs[0].fn != seqs[1].fn) continue;
            uintptr_t const flagFn = seqs[0].fn;

            // First sequence: start path.
            size_t tbz0 = 0u;
            for (size_t k = seqs[0].blIdx + 1u; k < std::min(cnt, seqs[0].blIdx + 5u); ++k) {
                if (isTbzOrTbnz(code[k])) {
                    tbz0 = k;
                    break;
                }
            }
            if (tbz0 == 0u) continue;

            UseSyncCand cand;
            cand.matchesEntityFlag = (out.entityGetStatusFlagVa != 0 && flagFn == out.entityGetStatusFlagVa);

            // Check backwards up to 8 insns for bl <playerIsUsingItem>.
            size_t const backFloor = seqs[0].movIdx > 8u ? seqs[0].movIdx - 8u : 0u;
            for (size_t k = seqs[0].movIdx; k > backFloor;) {
                --k;
                if (uintptr_t const tgt = resolveBl(code, rpFn, k)) {
                    if (isPlayerIsUsingItemFn(tgt, flagFn)) {
                        cand.isUsingVa = tgt;
                        break;
                    }
                }
            }
            // Inlined fallback: add x0, xSelf, #itemInUseOff; bl <ItemStackBase::isNull> before both flag checks.
            if (cand.isUsingVa == 0) {
                auto const findIsNullBefore = [&](size_t movIdx) -> std::pair<uintptr_t, int32_t> {
                    size_t const floor = movIdx > 8u ? movIdx - 8u : 0u;
                    for (size_t k = movIdx; k > floor;) {
                        --k;
                        uintptr_t const tgt = resolveBl(code, rpFn, k);
                        if (!tgt || tgt == flagFn) continue;
                        size_t const addFloor = k > 4u ? k - 4u : 0u;
                        for (size_t a = k; a > addFloor;) {
                            --a;
                            if (auto const ad = decAddXUimm(code[a]);
                                ad && ad->rd == 0u && ad->rn < 31u && ad->imm >= 0x100 && ad->imm <= 0x2000) {
                                return {tgt, ad->imm};
                            }
                            if (overwritesReg(code[a], 0u)) break;
                        }
                        break;
                    }
                    return {0, -1};
                };
                auto const [nullFn0, nullOff0] = findIsNullBefore(seqs[0].movIdx);
                auto const [nullFn1, nullOff1] = findIsNullBefore(seqs[1].movIdx);
                if (nullFn0 != 0 && nullOff0 >= 0 && nullFn0 == nullFn1 && nullOff0 == nullOff1) {
                    cand.itemStackIsNullVa = nullFn0;
                    cand.itemInUseOff      = nullOff0;
                }
            }

            // Scan forward from tbz0 up to ~48 insns for getSupplies -> getSelectedItem -> getMaxUseDuration -> startUsingItem.
            std::vector<std::pair<size_t, uintptr_t>> calls;
            size_t const startEnd = std::min({cnt, tbz0 + 49u, seqs[1].movIdx});
            for (size_t k = tbz0 + 1u; k < startEnd; ++k) {
                if (uintptr_t const tgt = resolveBl(code, rpFn, k)) {
                    calls.emplace_back(k, tgt);
                }
            }
            for (size_t c0 = 0u; c0 + 3u < calls.size(); ++c0) {
                uintptr_t const sup = calls[c0].second;
                bool const validSup = (out.playerGetSuppliesVa != 0)
                                          ? (sup == out.playerGetSuppliesVa)
                                          : (pointerGetter(img, sup) > 0);
                if (!validSup) continue;
                uintptr_t const sel   = calls[c0 + 1u].second;
                uintptr_t const dur   = calls[c0 + 2u].second;
                uintptr_t const start = calls[c0 + 3u].second;
                if (sup == sel || sel == dur || dur == start || sup == start) continue;
                if (sel == flagFn || dur == flagFn || start == flagFn) continue;
                bool hasSrc = false;
                size_t const startIdx = calls[c0 + 3u].first;
                size_t const durIdx   = calls[c0 + 2u].first;
                for (size_t m = startIdx; m > durIdx;) {
                    --m;
                    if (decMovWWzr(code[m]) == 3u) {
                        hasSrc = true;
                        break;
                    }
                    if (overwritesReg(code[m], 3u)) break;
                }
                cand.getSuppliesVa     = sup;
                cand.getSelectedItemVa = sel;
                cand.getMaxUseDurVa    = dur;
                cand.startUsingVa      = start;
                cand.startHasSource    = hasSrc;
                break;
            }
            // Second sequence: stop path.
            size_t tbz1 = 0u;
            for (size_t k = seqs[1].blIdx + 1u; k < std::min(cnt, seqs[1].blIdx + 5u); ++k) {
                if (isTbzOrTbnz(code[k])) {
                    tbz1 = k;
                    break;
                }
            }
            if (tbz1 == 0u) continue;
            size_t  stopBlIdx = 0u;
            uint8_t actorReg  = 31u;
            size_t const stopEnd = std::min(cnt, tbz1 + 9u);
            for (size_t k = tbz1 + 1u; k < stopEnd; ++k) {
                uintptr_t const tgt = resolveBl(code, rpFn, k);
                if (!tgt || tgt == flagFn || tgt == cand.startUsingVa || tgt == cand.isUsingVa) continue;
                uint8_t foundSrc = 31u;
                for (size_t m = k; m > tbz1;) {
                    --m;
                    if (auto const mv = decMovXReg(code[m]); mv && mv->dst == 0u && mv->src < 31u) {
                        foundSrc = mv->src;
                        break;
                    }
                    if (overwritesReg(code[m], 0u)) break;
                }
                if (foundSrc < 31u) {
                    cand.stopUsingVa = tgt;
                    stopBlIdx        = k;
                    actorReg         = foundSrc;
                    break;
                }
            }
            if (cand.stopUsingVa == 0) continue;

            // Cold-start fallback (e.g. 1.26.10.4): when the 4-call sequence left startUsingVa == 0,
            // scan [stopBlIdx + 1 .. std::min(cnt, stopBlIdx + 36u)) for a unique bl preceded by mov x0, xR; mov x1, xS.
            size_t startBlIdx = 0u;
            if (cand.startUsingVa == 0) {
                std::set<std::pair<uintptr_t, size_t>> startFb;
                size_t const fbEnd = std::min(cnt, stopBlIdx + 36u);
                for (size_t k = stopBlIdx + 1u; k < fbEnd; ++k) {
                    uintptr_t const tgt = resolveBl(code, rpFn, k);
                    if (!tgt || tgt == flagFn || tgt == cand.stopUsingVa || tgt == cand.isUsingVa
                        || tgt == cand.itemStackIsNullVa || tgt == out.playerGetSuppliesVa) {
                        continue;
                    }
                    bool hasMovX0 = false;
                    bool hasMovX1 = false;
                    bool deadX0   = false;
                    bool deadX1   = false;
                    size_t const lo = std::max(stopBlIdx + 1u, k > 6u ? k - 6u : 0u);
                    for (size_t m = k; m > lo;) {
                        --m;
                        if (resolveBl(code, rpFn, m) != 0 || decBrBlr(code[m]) || code[m] == kInsnRet) break;
                        if (auto const mv = decMovXReg(code[m]); mv && mv->src < 31u) {
                            if (!deadX0 && !hasMovX0 && mv->dst == 0u) {
                                hasMovX0 = true;
                                continue;
                            }
                            if (!deadX1 && !hasMovX1 && mv->dst == 1u) {
                                hasMovX1 = true;
                                continue;
                            }
                        }
                        if (!hasMovX0 && overwritesReg(code[m], 0u)) deadX0 = true;
                        if (!hasMovX1 && overwritesReg(code[m], 1u)) deadX1 = true;
                        if ((hasMovX0 || deadX0) && (hasMovX1 || deadX1)) break;
                    }
                    if (hasMovX0 && hasMovX1) {
                        startFb.emplace(tgt, k);
                    }
                }
                if (startFb.size() == 1u) {
                    cand.startUsingVa   = startFb.begin()->first;
                    startBlIdx          = startFb.begin()->second;
                    cand.startHasSource = false;
                }
            }
            if (cand.startUsingVa == 0) continue;

            // Inlined supplies / container->getItem fallback (e.g. 1.26.10.4–1.26.33.1).
            if (cand.getSelectedItemVa == 0 && actorReg < 31u) {
                auto const matchContainerGetItem = [&](size_t idx, uint8_t supReg)
                    -> std::optional<std::tuple<int32_t, int32_t, int32_t>> {
                    int32_t cOff    = -1;
                    int32_t selOff  = -1;
                    int32_t slotOff = -1;
                    uint8_t cReg    = 31u;
                    uint8_t vtReg   = 31u;
                    uint8_t fnReg   = 31u;
                    bool    cInX0   = false;
                    size_t const lim = std::min(cnt, idx + 8u);
                    for (size_t i = idx; i < lim; ++i) {
                        uint32_t const w = code[i];
                        if (auto const br = decBrBlr(w)) {
                            if (br->isBlr && cOff > 0 && selOff >= 0 && slotOff > 0
                                && br->rn == fnReg && (cInX0 || cReg == 0u)) {
                                return std::tuple<int32_t, int32_t, int32_t>{cOff, selOff, slotOff};
                            }
                            break;
                        }
                        if (resolveBl(code, rpFn, i) != 0 || w == kInsnRet) break;
                        if (cOff < 0) {
                            if (auto const ld = decLdrXUimm(w);
                                ld && ld->rn == supReg && ld->off > 0 && ld->off <= 0x400 && ld->rt < 31u) {
                                cOff  = ld->off;
                                cReg  = ld->rt;
                                cInX0 = (cReg == 0u);
                                continue;
                            }
                        }
                        if (selOff < 0) {
                            if (auto const ld = decLdrWUimm(w);
                                ld && ld->rn == supReg && ld->rt == 1u && ld->off >= 0 && ld->off <= 0x400) {
                                selOff = ld->off;
                                continue;
                            }
                        }
                        if (cReg < 31u && vtReg == 31u) {
                            if (auto const ld = decLdrXUimm(w);
                                ld && ld->rn == cReg && ld->off == 0 && ld->rt < 31u) {
                                vtReg = ld->rt;
                                continue;
                            }
                        }
                        if (cReg < 31u && !cInX0) {
                            if (auto const mv = decMovXReg(w); mv && mv->dst == 0u && mv->src == cReg) {
                                cInX0 = true;
                                continue;
                            }
                        }
                        if (vtReg < 31u && slotOff < 0) {
                            if (auto const ld = decLdrXUimm(w);
                                ld && ld->rn == vtReg && ld->off > 0 && ld->off <= 0x400 && ld->rt < 31u) {
                                slotOff = ld->off;
                                fnReg   = ld->rt;
                                continue;
                            }
                        }
                    }
                    return std::nullopt;
                };
                for (size_t k = tbz0 + 1u; k < seqs[1].movIdx; ++k) {
                    auto const supLd = decLdrXUimm(code[k]);
                    if (!supLd || supLd->rn != actorReg || supLd->rt >= 31u
                        || supLd->off < 0x100 || supLd->off > 0x2000) {
                        continue;
                    }
                    uint8_t const supReg = supLd->rt;
                    bool matched = false;
                    if (k + 1u < seqs[1].movIdx) {
                        if (auto const gateLd = decLdrbUimm(code[k + 1u]);
                            gateLd && gateLd->rn == supReg && gateLd->rt < 31u
                            && gateLd->off >= 0 && gateLd->off <= 0x400) {
                            size_t const brLim = std::min(seqs[1].movIdx, k + 4u);
                            for (size_t b = k + 2u; b < brLim; ++b) {
                                auto const cb = decCbzOrCbnzW(code[b], rpFn + b * 4u);
                                if (!cb) continue;
                                auto const [isCbnz, cbReg, cbTgt] = *cb;
                                if (cbReg != gateLd->rt) continue;
                                if (cbTgt >= rpFn && cbTgt < rpFn + cnt * 4u && ((cbTgt - rpFn) % 4u) == 0u) {
                                    size_t const tgtIdx = (cbTgt - rpFn) / 4u;
                                    if (auto const m = matchContainerGetItem(tgtIdx, supReg)) {
                                        cand.suppliesOff          = supLd->off;
                                        cand.suppliesGateOff      = gateLd->off;
                                        cand.suppliesGateSkipIfNZ = !isCbnz;
                                        std::tie(cand.suppliesContainerOff, cand.suppliesSelectedOff,
                                                 cand.containerGetItemOff) = *m;
                                        matched = true;
                                        break;
                                    }
                                }
                                if (auto const m = matchContainerGetItem(b + 1u, supReg)) {
                                    cand.suppliesOff          = supLd->off;
                                    cand.suppliesGateOff      = gateLd->off;
                                    cand.suppliesGateSkipIfNZ = isCbnz;
                                    std::tie(cand.suppliesContainerOff, cand.suppliesSelectedOff,
                                             cand.containerGetItemOff) = *m;
                                    matched = true;
                                    break;
                                }
                            }
                        }
                    }
                    if (!matched) {
                        if (auto const m = matchContainerGetItem(k + 1u, supReg)) {
                            cand.suppliesOff = supLd->off;
                            std::tie(cand.suppliesContainerOff, cand.suppliesSelectedOff,
                                     cand.containerGetItemOff) = *m;
                            matched = true;
                        }
                    }
                    if (matched) break;
                }
            }

            // Inlined Item::getMaxUseDuration vtable slot fallback (e.g. 1.26.10.4–1.26.33.1).
            if (cand.getMaxUseDurVa == 0 && startBlIdx > 0u) {
                size_t const durStart = (stopBlIdx < startBlIdx) ? (stopBlIdx + 1u) : (tbz0 + 1u);
                for (size_t k = durStart; k < startBlIdx; ++k) {
                    auto const br = decBrBlr(code[k]);
                    if (!br || !br->isBlr) continue;
                    int32_t durSlotOff = -1;
                    uint8_t vtReg      = 31u;
                    uint8_t itemReg    = 31u;
                    uint8_t ctrlReg    = 31u;
                    uint8_t stackReg   = 31u;
                    uint8_t arg1Reg    = 31u;
                    bool    itemInX0   = false;
                    size_t const scanLo = std::max(durStart, k > 10u ? k - 10u : 0u);
                    for (size_t m = k; m > scanLo;) {
                        --m;
                        uint32_t const w = code[m];
                        if (resolveBl(code, rpFn, m) != 0 || decBrBlr(w) || w == kInsnRet) break;
                        if (durSlotOff < 0) {
                            if (auto const ld = decLdrXUimm(w);
                                ld && ld->rt == br->rn && ld->off > 0 && ld->off <= 0x400 && ld->rn < 31u) {
                                durSlotOff = ld->off;
                                vtReg      = ld->rn;
                                continue;
                            }
                        }
                        if (arg1Reg == 31u) {
                            if (auto const mv = decMovXReg(w); mv && mv->dst == 1u && mv->src < 31u) {
                                arg1Reg = mv->src;
                                continue;
                            }
                        }
                        if (itemReg == 31u && vtReg < 31u) {
                            if (auto const ld = decLdrXUimm(w);
                                ld && ld->rt == vtReg && ld->off == 0 && ld->rn < 31u) {
                                itemReg  = ld->rn;
                                itemInX0 = (itemReg == 0u);
                                continue;
                            }
                        }
                        if (itemReg < 31u && ctrlReg == 31u) {
                            if (auto const ld = decLdrXUimm(w);
                                ld && ld->rt == itemReg && ld->off == 0 && ld->rn < 31u) {
                                ctrlReg = ld->rn;
                                continue;
                            }
                        }
                        if (ctrlReg < 31u && stackReg == 31u) {
                            if (auto const ld = decLdrXUimm(w);
                                ld && ld->rt == ctrlReg && ld->off == 8 && ld->rn < 31u) {
                                stackReg = ld->rn;
                                break;
                            }
                        }
                    }
                    if (durSlotOff > 0 && itemInX0 && stackReg < 31u && stackReg == arg1Reg) {
                        cand.itemGetMaxUseDurOff = durSlotOff;
                        break;
                    }
                }
            }
            cands.push_back(cand);
        }
        if (cands.size() > 1u) {
            std::vector<UseSyncCand> preferred;
            for (auto const& c : cands) {
                if (c.matchesEntityFlag) preferred.push_back(c);
            }
            if (!preferred.empty()) cands = std::move(preferred);
        }
        if (cands.size() == 1u) {
            auto const& c = cands.front();
            if (c.isUsingVa != 0) {
                out.playerIsUsingItemVa = c.isUsingVa;
            } else if (c.itemStackIsNullVa != 0 && c.itemInUseOff >= 0) {
                if (out.playerItemInUseOff < 0 || out.playerItemInUseOff == c.itemInUseOff) {
                    out.itemStackIsNullVa  = c.itemStackIsNullVa;
                    out.playerItemInUseOff = c.itemInUseOff;
                }
            }
            if (out.playerGetSuppliesVa == 0 && c.getSuppliesVa != 0 && pointerGetter(img, c.getSuppliesVa) > 0) {
                out.playerGetSuppliesVa = c.getSuppliesVa;
            } else if (out.playerGetSuppliesVa == 0 && c.suppliesOff >= 0 && out.playerSuppliesOff < 0) {
                out.playerSuppliesOff = c.suppliesOff;
            }
            if (c.getSelectedItemVa != 0) {
                out.playerInvGetSelectedItemVa = c.getSelectedItemVa;
            } else if (c.suppliesContainerOff >= 0 && c.suppliesSelectedOff >= 0 && c.containerGetItemOff >= 0) {
                out.suppliesGateOff           = c.suppliesGateOff;
                out.suppliesGateSkipIfNonZero = c.suppliesGateSkipIfNZ;
                out.suppliesContainerOff      = c.suppliesContainerOff;
                out.suppliesSelectedSlotOff   = c.suppliesSelectedOff;
                out.containerGetItemSlotOff   = c.containerGetItemOff;
            }
            if (c.getMaxUseDurVa != 0) {
                out.itemStackGetMaxUseDurationVa = c.getMaxUseDurVa;
            } else if (c.itemGetMaxUseDurOff >= 0) {
                out.itemGetMaxUseDurationSlotOff = c.itemGetMaxUseDurOff;
            }
            out.playerStartUsingItemVa        = c.startUsingVa;
            out.playerStopUsingItemVa         = c.stopUsingVa;
            out.playerStartUsingItemHasSource = c.startHasSource;
        }
    }
}

bool isMovkWHi16(uint32_t w, uint8_t rd, uint16_t imm16) noexcept {
    return (w & 0xFFE00000u) == 0x72A00000u && (w & 0x1Fu) == rd && ((w >> 5) & 0xFFFFu) == imm16;
}

bool isMovkWLo16(uint32_t w, uint8_t rd, uint16_t imm16) noexcept {
    return (w & 0xFFE00000u) == 0x72800000u && (w & 0x1Fu) == rd && ((w >> 5) & 0xFFFFu) == imm16;
}

bool isMovzWHi16(uint32_t w, uint16_t imm16, uint8_t* outRd) noexcept {
    if ((w & 0xFFE00000u) != 0x52A00000u || ((w >> 5) & 0xFFFFu) != imm16) return false;
    if (outRd) *outRd = static_cast<uint8_t>(w & 0x1Fu);
    return true;
}

bool isFmovSW(uint32_t w, uint8_t* outSd, uint8_t* outWn) noexcept {
    if ((w & 0xFFFFFC00u) != 0x1E270000u) return false;
    if (outSd) *outSd = static_cast<uint8_t>(w & 0x1Fu);
    if (outWn) *outWn = static_cast<uint8_t>((w >> 5) & 0x1Fu);
    return true;
}

bool isFcmpSReg(uint32_t w, uint8_t* outSn, uint8_t* outSm) noexcept {
    // Matches both fcmp sN, sM (opc2=0x00) and fcmpe sN, sM (opc2=0x10), excluding #0.0 form.
    if ((w & 0xFFE0FC0Fu) != 0x1E202000u) return false;
    if (outSn) *outSn = static_cast<uint8_t>((w >> 5) & 0x1Fu);
    if (outSm) *outSm = static_cast<uint8_t>((w >> 16) & 0x1Fu);
    return true;
}

bool isCbzW(uint32_t w, uint8_t reg) noexcept {
    return (w & 0xFF000000u) == 0x34000000u && (w & 0x1Fu) == reg;
}

bool isCbnzW(uint32_t w, uint8_t reg) noexcept {
    return (w & 0xFF000000u) == 0x35000000u && (w & 0x1Fu) == reg;
}

void updateTempFloatMask(uint32_t w, uint32_t& loMask, uint32_t& hiMask, uint32_t& tempMask) noexcept {
    constexpr uint16_t kTempLo = 0x999Au; // 0.15f (0x3E19999A)
    constexpr uint16_t kTempHi = 0x3E19u;
    if (arm64decode::isBl(w) || decBrBlr(w)) {
        // Caller-saved w0..w18 are clobbered across calls; w19..w28 survive.
        constexpr uint32_t kCallerSaved = 0x0007FFFFu;
        loMask &= ~kCallerSaved;
        hiMask &= ~kCallerSaved;
        tempMask &= ~kCallerSaved;
        return;
    }
    if (auto const mz = decMovzW(w); mz && mz->rd < 31u) {
        uint32_t const bit = 1u << mz->rd;
        tempMask &= ~bit;
        hiMask &= ~bit;
        if (mz->imm16 == kTempLo) loMask |= bit;
        else loMask &= ~bit;
        return;
    }
    uint8_t mzHiRd = 31u;
    if (isMovzWHi16(w, kTempHi, &mzHiRd) && mzHiRd < 31u) {
        uint32_t const bit = 1u << mzHiRd;
        tempMask &= ~bit;
        loMask &= ~bit;
        hiMask |= bit;
        return;
    }
    if ((w & 0xFFE00000u) == 0x72A00000u || (w & 0xFFE00000u) == 0x72800000u) {
        uint8_t const rd = static_cast<uint8_t>(w & 0x1Fu);
        if (rd < 31u) {
            uint32_t const bit = 1u << rd;
            if ((loMask & bit) != 0u && isMovkWHi16(w, rd, kTempHi)) {
                tempMask |= bit;
                loMask &= ~bit;
            } else if ((hiMask & bit) != 0u && isMovkWLo16(w, rd, kTempLo)) {
                tempMask |= bit;
                hiMask &= ~bit;
            } else {
                loMask &= ~bit;
                hiMask &= ~bit;
                tempMask &= ~bit;
            }
        }
        return;
    }
    uint32_t const active = loMask | hiMask | tempMask;
    if (active != 0u) {
        for (uint32_t reg = 0u; reg < 31u; ++reg) {
            uint32_t const bit = 1u << reg;
            if ((active & bit) != 0u && overwritesReg(w, reg)) {
                loMask &= ~bit;
                hiMask &= ~bit;
                tempMask &= ~bit;
            }
        }
    }
}

void scanBiomeTempPattern(
    RuntimeImage const&                        img,
    uintptr_t                                  fn,
    bool                                       requireCset,
    std::set<std::pair<uintptr_t, uintptr_t>>& hits
) {
    if (!img.isText(fn) || img.isPltStub(fn)) return;
    auto const [sz, code, cnt] = img.getFuncInsns(fn, 2048u);
    (void)sz;
    if (!code || cnt < 8u) return;

    uint32_t loMask   = 0u;
    uint32_t hiMask   = 0u;
    uint32_t tempMask = 0u;
    for (size_t i = 0u; i < cnt; ++i) {
        uint32_t const w = code[i];
        if (auto const br = decBBl(w, fn + i * 4u); br && br->isBl) {
            uintptr_t const getBiome = img.resolveVeneer(br->target);
            if (img.isText(getBiome) && !img.isPltStub(getBiome)) {
                size_t const ldEnd = std::min(cnt, i + 4u);
                for (size_t j = i + 1u; j < ldEnd; ++j) {
                    auto const ld = decLdrbUimm(code[j]);
                    if (!ld || ld->rn != 0u || ld->off != 0x40 || ld->rt >= 31u) continue;
                    size_t const cbzEnd = std::min(cnt, j + 5u);
                    for (size_t k = j + 1u; k < cbzEnd; ++k) {
                        if (!isCbzW(code[k], ld->rt)) continue;
                        size_t const blEnd = std::min(cnt, k + 9u);
                        for (size_t m = k + 1u; m < blEnd; ++m) {
                            auto const br2 = decBBl(code[m], fn + m * 4u);
                            if (!br2 || !br2->isBl) continue;
                            uintptr_t const getTemp = img.resolveVeneer(br2->target);
                            if (!img.isText(getTemp) || img.isPltStub(getTemp) || getTemp == getBiome) break;

                            uint32_t     locLo   = loMask;
                            uint32_t     locHi   = hiMask;
                            uint32_t     locTemp = tempMask;
                            uint32_t     sMask   = 0u;
                            bool         matched = false;
                            size_t const fEnd    = std::min(cnt, m + 13u);
                            for (size_t t = m + 1u; t < fEnd; ++t) {
                                uint32_t const wt = code[t];
                                if (arm64decode::isBl(wt) || decBrBlr(wt) || wt == kInsnRet) break;
                                uint8_t sd = 31u, wn = 31u;
                                if (isFmovSW(wt, &sd, &wn)) {
                                    if (sd < 31u) {
                                        if (wn < 31u && (locTemp & (1u << wn)) != 0u) sMask |= (1u << sd);
                                        else sMask &= ~(1u << sd);
                                    }
                                    continue;
                                }
                                uint8_t sn = 31u, sm = 31u;
                                if (isFcmpSReg(wt, &sn, &sm) && sn == 0u && sm < 31u && (sMask & (1u << sm)) != 0u) {
                                    if (!requireCset) {
                                        matched = true;
                                    } else if (t + 1u < cnt && (code[t + 1u] & 0x7FE00C00u) == 0x1A800400u) {
                                        matched = true;
                                    }
                                    break;
                                }
                                updateTempFloatMask(wt, locLo, locHi, locTemp);
                            }
                            if (matched) {
                                hits.emplace(getBiome, getTemp);
                            }
                            break;
                        }
                        break;
                    }
                    break;
                }
            }
        }
        updateTempFloatMask(w, loMask, hiMask, tempMask);
    }
}

void resolveWeatherBiomeTemperature(ResolveContext& ctx) {
    auto const& img = ctx.img;
    auto&       out = ctx.out;
    if (out.lrpTickRainVa == 0u) return;

    auto const [trSz, trCode, trCnt] = img.getFuncInsns(out.lrpTickRainVa, 64u);
    (void)trSz;
    if (!trCode || trCnt == 0u) return;

    uintptr_t calcRainVa = 0u;
    for (size_t i = 0u; i < trCnt; ++i) {
        auto const br = decBBl(trCode[i], out.lrpTickRainVa + i * 4u);
        if (!br || !br->isBl) continue;
        uintptr_t const tgt = img.resolveVeneer(br->target);
        if (img.isText(tgt) && !img.isPltStub(tgt)) {
            calcRainVa = tgt;
            break;
        }
    }
    if (calcRainVa == 0u) return;

    std::set<std::pair<uintptr_t, uintptr_t>> hits;

    // Primary: calcRainState -> 1st bl (WeatherRenderer::doRainUpdate), and calcRainState itself (inlined builds).
    auto const [crSz, crCode, crCnt] = img.getFuncInsns(calcRainVa, 512u);
    (void)crSz;
    if (crCode && crCnt > 0u) {
        uintptr_t doRainVa = 0u;
        for (size_t i = 0u; i < crCnt && i < 64u; ++i) {
            auto const br = decBBl(crCode[i], calcRainVa + i * 4u);
            if (!br || !br->isBl) continue;
            uintptr_t const tgt = img.resolveVeneer(br->target);
            if (img.isText(tgt) && !img.isPltStub(tgt)) {
                doRainVa = tgt;
                break;
            }
        }
        if (doRainVa != 0u) {
            scanBiomeTempPattern(img, doRainVa, false, hits);
        }
        if (hits.empty()) {
            scanBiomeTempPattern(img, calcRainVa, false, hits);
        }

        // Backup: inside calcRainState, after `ldrb w?, [x0, #0x40]; cbz`, follow bl into Weather::isRainingAt.
        if (hits.empty()) {
            for (size_t i = 0u; i + 2u < crCnt; ++i) {
                auto const ld = decLdrbUimm(crCode[i]);
                if (!ld || ld->rn != 0u || ld->off != 0x40 || ld->rt >= 31u) continue;
                bool sawCbz = false;
                for (size_t j = i + 1u; j < std::min(crCnt, i + 5u); ++j) {
                    if (isCbzW(crCode[j], ld->rt)) {
                        sawCbz = true;
                        break;
                    }
                }
                if (!sawCbz) continue;
                for (size_t j = i + 1u; j < std::min(crCnt, i + 16u); ++j) {
                    auto const br = decBBl(crCode[j], calcRainVa + j * 4u);
                    if (!br || !br->isBl) continue;
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (img.isText(tgt) && !img.isPltStub(tgt)) {
                        scanBiomeTempPattern(img, tgt, true, hits);
                    }
                }
            }
        }
    }

    if (hits.size() == 1u) {
        out.blockSourceGetBiomeVa = hits.begin()->first;
        out.biomeGetTemperatureVa = hits.begin()->second;
    } else {
        out.notes.push_back(
            "Biome::getTemperature: expected 1 (getBiome,getTemperature) pair, got " + std::to_string(hits.size())
        );
    }
}

void resolveLrpCameraUnderLiquid(ResolveContext& ctx) {
    auto const& img = ctx.img;
    auto&       out = ctx.out;
    if (out.lrpPreRenderUpdateVa == 0u) return;

    auto const [preSz, preCode, preCnt] = img.getFuncInsns(out.lrpPreRenderUpdateVa, 96u);
    (void)preSz;
    if (!preCode || preCnt == 0u) return;

    // Collect candidate LRC::preRenderUpdate callees (skip tiny static-init helpers).
    std::vector<uintptr_t> callees;
    for (size_t i = 0u; i < preCnt && callees.size() < 4u; ++i) {
        auto const br = decBBl(preCode[i], out.lrpPreRenderUpdateVa + i * 4u);
        if (!br || !br->isBl) continue;
        uintptr_t const tgt = img.resolveVeneer(br->target);
        if (!img.isText(tgt) || img.isPltStub(tgt)) continue;
        auto const [st, en] = img.funcBounds(tgt);
        if (en > st && (en - st) >= 0x200u) {
            callees.push_back(tgt);
        }
    }

    std::set<std::ptrdiff_t> cands;
    // Pattern A (1.26.40–1.26.66): mov w2,#5; bl fn -> strb [self,#offW]; ... mov w2,#6; bl fn -> strb [self,#offL]
    //                              -> orr -> tbz -> ldrb [self,#offP] -> strb [self,#offLiq]
    for (uintptr_t callee : callees) {
        auto const [sz, code, cnt] = img.getFuncInsns(callee, 2048u);
        (void)sz;
        if (!code || cnt < 16u) continue;
        for (size_t i = 0u; i + 12u < cnt; ++i) {
            auto const m5 = decMovzW(code[i]);
            if (!m5 || m5->rd != 2u || m5->imm16 != 5u) continue;
            uintptr_t fnCheck = 0u;
            size_t    bl5     = cnt;
            for (size_t j = i + 1u; j < std::min(cnt, i + 4u); ++j) {
                if (auto const br = decBBl(code[j], callee + j * 4u); br && br->isBl) {
                    fnCheck = img.resolveVeneer(br->target);
                    bl5     = j;
                    break;
                }
            }
            if (fnCheck == 0u || bl5 >= cnt) continue;
            std::optional<MemOp> stW;
            size_t               stWIdx = cnt;
            for (size_t j = bl5 + 1u; j < std::min(cnt, bl5 + 5u); ++j) {
                if (auto const s = decStrbUimm(code[j]); s && s->off >= 0x400 && s->off <= 0x1000 && s->rn < 31u) {
                    stW    = s;
                    stWIdx = j;
                    break;
                }
            }
            if (!stW || stWIdx >= cnt) continue;
            for (size_t j = stWIdx + 1u; j < std::min(cnt, stWIdx + 10u); ++j) {
                auto const m6 = decMovzW(code[j]);
                if (!m6 || m6->rd != 2u || m6->imm16 != 6u) continue;
                size_t bl6 = cnt;
                for (size_t k = j + 1u; k < std::min(cnt, j + 4u); ++k) {
                    if (auto const br = decBBl(code[k], callee + k * 4u); br && br->isBl) {
                        if (img.resolveVeneer(br->target) == fnCheck) bl6 = k;
                        break;
                    }
                }
                if (bl6 >= cnt) continue;
                bool         sawLdW  = false;
                bool         sawStL  = false;
                bool         sawOrr  = false;
                bool         sawTbz  = false;
                bool         sawLdP  = false;
                size_t const scanEnd = std::min(cnt, bl6 + 16u);
                for (size_t k = bl6 + 1u; k < scanEnd; ++k) {
                    uint32_t const wk = code[k];
                    if (auto const l = decLdrbUimm(wk); l && l->rn == stW->rn) {
                        if (l->off == stW->off) sawLdW = true;
                        else if (sawTbz && l->off == stW->off + 2) sawLdP = true;
                    } else if (auto const s = decStrbUimm(wk); s && s->rn == stW->rn) {
                        if (s->off == stW->off + 3) sawStL = true;
                        else if (sawLdW && sawStL && sawOrr && sawTbz && sawLdP && s->off == stW->off + 1) {
                            cands.insert(static_cast<std::ptrdiff_t>(s->off));
                            break;
                        }
                    } else if (isOrrWReg(wk)) {
                        sawOrr = true;
                    } else if (decTbzBit0W(wk, callee + k * 4u, false)) {
                        sawTbz = true;
                    }
                }
                break;
            }
        }
        if (!cands.empty()) break;
    }

    // Pattern B (1.26.10–1.26.33): inlined MaterialType::Lava (cmp w?,#6) -> strb [self,#offL]
    //                              -> ldrb [self,#offW] -> cbnz -> ldrb [self,#offP] -> strb [self,#offLiq]
    if (cands.empty()) {
        for (uintptr_t callee : callees) {
            auto const [sz, code, cnt] = img.getFuncInsns(callee, 2048u);
            (void)sz;
            if (!code || cnt < 16u) continue;
            for (size_t i = 0u; i + 16u < cnt; ++i) {
                if (!decCmpWImm(code[i], 6u)) continue;
                size_t const lEnd = std::min(cnt, i + 20u);
                for (size_t j = i + 1u; j < lEnd; ++j) {
                    auto const stL = decStrbUimm(code[j]);
                    if (!stL || stL->rn >= 31u || stL->off < 0x400 || stL->off > 0x1000) continue;
                    bool         sawLdW  = false;
                    uint8_t      ldWReg  = 31u;
                    bool         sawCbnz = false;
                    bool         sawLdP  = false;
                    size_t const scanEnd = std::min(cnt, j + 20u);
                    for (size_t k = j + 1u; k < scanEnd; ++k) {
                        uint32_t const wk = code[k];
                        if (auto const l = decLdrbUimm(wk); l && l->rn == stL->rn) {
                            if (l->off == stL->off - 3 && l->rt < 31u) {
                                sawLdW = true;
                                ldWReg = l->rt;
                            } else if (sawCbnz && l->off == stL->off - 1) {
                                sawLdP = true;
                            }
                        } else if (sawLdW && !sawCbnz && ldWReg < 31u && isCbnzW(wk, ldWReg)) {
                            sawCbnz = true;
                        } else if (auto const s = decStrbUimm(wk);
                                   sawLdW && sawCbnz && sawLdP && s && s->rn == stL->rn && s->off == stL->off - 2) {
                            cands.insert(static_cast<std::ptrdiff_t>(s->off));
                            break;
                        }
                    }
                    if (!cands.empty()) break;
                }
                if (!cands.empty()) break;
            }
            if (!cands.empty()) break;
        }
    }

    if (cands.size() == 1u) {
        out.lrpCameraUnderLiquidOff = *cands.begin();
    } else {
        out.notes.push_back(
            "LevelRendererPlayer::cameraUnderLiquid: expected 1 candidate, got " + std::to_string(cands.size())
        );
    }
}

void resolveBlockSourceDimensionAndLevel(ResolveContext& ctx) {
    auto const& img     = ctx.img;
    auto&       out     = ctx.out;
    auto const& bsSlots = ctx.getSlots("BlockSource");
    if (bsSlots.empty()) return;

    // 1) BlockSource::getDimensionId: ldr x0,[x0,#dimOff]; ldr x8,[x0]; ldr x1,[x8,#(dimGetIdSlot*8)]; br x1
    if (out.dimensionGetIdSlot >= 0) {
        int32_t const dimIdByteOff = out.dimensionGetIdSlot * 8;
        struct DimIdCand {
            int            slot   = -1;
            uintptr_t      fn     = 0;
            std::ptrdiff_t dimOff = -1;
        };
        std::vector<DimIdCand> dimCands;
        for (size_t s = 0u; s < bsSlots.size(); ++s) {
            uintptr_t const fn = bsSlots[s];
            if (!img.isText(fn) || img.isPltStub(fn)) continue;
            auto const [ins, cnt] = img.getInsns(fn, 4u);
            if (!ins || cnt != 4u) continue;
            auto const ldDim = decLdrXUimm(ins[0]);
            auto const ldVt  = decLdrXUimm(ins[1]);
            auto const ldFn  = decLdrXUimm(ins[2]);
            auto const brFn  = decBrBlr(ins[3]);
            if (!ldDim || !ldVt || !ldFn || !brFn || brFn->isBlr) continue;
            if (ldDim->rn != 0u || ldDim->rt != 0u || ldDim->off <= 0 || ldDim->off > 0x100) continue;
            if (ldVt->rn != ldDim->rt || ldVt->off != 0 || ldVt->rt >= 31u) continue;
            if (ldFn->rn != ldVt->rt || ldFn->off != dimIdByteOff || ldFn->rt >= 31u) continue;
            if (brFn->rn != ldFn->rt) continue;
            dimCands.push_back({static_cast<int>(s), fn, static_cast<std::ptrdiff_t>(ldDim->off)});
        }
        if (dimCands.size() == 1u) {
            out.blockSourceGetDimensionIdSlot = dimCands[0].slot;
            out.blockSourceGetDimensionIdVa   = dimCands[0].fn;
            out.blockSourceDimensionOff       = dimCands[0].dimOff;
        } else {
            out.notes.push_back(
                "BlockSource::getDimensionId: expected 1 candidate, got " + std::to_string(dimCands.size())
            );
        }
    }

    // 2) BlockSource::getLevel: `ldr x0,[x0,#lvlOff]; ret` (lvlOff != dimOff), confirmed by vcall in lrpTickRain.
    std::unordered_map<int, std::pair<uintptr_t, std::ptrdiff_t>> lvlGetters;
    for (size_t s = 0u; s < bsSlots.size(); ++s) {
        uintptr_t const fn = bsSlots[s];
        if (!img.isText(fn) || img.isPltStub(fn)) continue;
        auto const [ins, cnt] = img.getInsns(fn, 2u);
        if (!ins || cnt != 2u || ins[1] != kInsnRet) continue;
        auto const ld = decLdrXUimm(ins[0]);
        if (!ld || ld->rt != 0u || ld->rn != 0u || ld->off <= 0 || ld->off > 0x100) continue;
        if (out.blockSourceDimensionOff >= 0 && static_cast<std::ptrdiff_t>(ld->off) == out.blockSourceDimensionOff) {
            continue;
        }
        lvlGetters.emplace(static_cast<int>(s), std::make_pair(fn, static_cast<std::ptrdiff_t>(ld->off)));
    }

    if (!lvlGetters.empty() && out.lrpTickRainVa != 0u) {
        auto const [trSz, trCode, trCnt] = img.getFuncInsns(out.lrpTickRainVa, 128u);
        (void)trSz;
        std::set<int> matchedSlots;
        for (size_t i = 0u; trCode && i + 2u < trCnt; ++i) {
            auto const ldVt = decLdrXUimm(trCode[i]);
            if (!ldVt || ldVt->off != 0 || ldVt->rn >= 31u || ldVt->rt >= 31u) continue;
            uint8_t const objReg = ldVt->rn;
            uint8_t const vtReg  = ldVt->rt;
            for (size_t j = i + 1u; j < std::min(trCnt, i + 4u); ++j) {
                uint32_t const wj = trCode[j];
                if (arm64decode::isBl(wj) || decBrBlr(wj) || wj == kInsnRet) break;
                auto const ldFn = decLdrXUimm(wj);
                if (ldFn && ldFn->rn == vtReg && ldFn->off >= 0 && (ldFn->off % 8) == 0 && ldFn->rt < 31u) {
                    int const slot = ldFn->off / 8;
                    if (lvlGetters.find(slot) != lvlGetters.end()) {
                        bool sawSelf = false;
                        for (size_t k = i + 1u; k < std::min(trCnt, j + 4u); ++k) {
                            uint32_t const wk = trCode[k];
                            if (auto const mv = decMovXReg(wk); mv && mv->dst == 0u && mv->src == objReg) {
                                sawSelf = true;
                            }
                            if (auto const br = decBrBlr(wk); br && br->isBlr && br->rn == ldFn->rt) {
                                if (sawSelf) matchedSlots.insert(slot);
                                break;
                            }
                        }
                    }
                    break;
                }
                if (overwritesReg(wj, vtReg)) break;
            }
        }
        if (matchedSlots.size() == 1u) {
            int const slot              = *matchedSlots.begin();
            auto const [fn, off]        = lvlGetters[slot];
            out.blockSourceGetLevelSlot = slot;
            out.blockSourceGetLevelVa   = fn;
            out.blockSourceLevelOff     = off;
        } else {
            out.notes.push_back(
                "BlockSource::getLevel: expected 1 vcall-confirmed slot in tickRain, got "
                + std::to_string(matchedSlots.size())
            );
        }
    }
}

void resolveBlockSourceGetAndExtraBlock(ResolveContext& ctx) {
    auto const& img     = ctx.img;
    auto&       out     = ctx.out;
    auto const& bsSlots = ctx.getSlots("BlockSource");
    if (bsSlots.empty()) return;

    struct Cand {
        int32_t  baseSlot  = -1;
        uint64_t baseVa    = 0;
        int32_t  extraSlot = -1;
        uint64_t extraVa   = 0;
    };
    std::vector<Cand> cands;
    for (size_t s = 0u; s < bsSlots.size(); ++s) {
        uintptr_t const fn = bsSlots[s];
        if (!img.isText(fn) || img.isPltStub(fn)) continue;
        auto const [ins, cnt] = img.getInsns(fn, 9u);
        if (!ins || cnt != 9u) continue;
        // cmp w2, #1; b.eq -> vt[extra]; cbnz w2 -> air; vt[base] dispatch; vt[extra] dispatch
        auto const cmp = decCmpWImm(ins[0], 1u);
        if (!cmp || *cmp != 2u) continue;
        if ((ins[1] & 0xFF00001Fu) != 0x54000000u) continue;
        int64_t const eqOff = signExt((ins[1] >> 5) & 0x7FFFFu, 19);
        if (eqOff != 5) continue;
        if (!isCbnzW(ins[2], 2u)) continue;
        int64_t const nzOff = signExt((ins[2] >> 5) & 0x7FFFFu, 19);
        if (nzOff < 7) continue;

        auto const lvBase = decLdrXUimm(ins[3]);
        auto const lfBase = decLdrXUimm(ins[4]);
        auto const brBase = decBrBlr(ins[5]);
        auto const lvExt  = decLdrXUimm(ins[6]);
        auto const lfExt  = decLdrXUimm(ins[7]);
        auto const brExt  = decBrBlr(ins[8]);
        if (!lvBase || !lfBase || !brBase || brBase->isBlr) continue;
        if (!lvExt || !lfExt || !brExt || brExt->isBlr) continue;
        if (lvBase->rn != 0u || lvBase->off != 0 || lvBase->rt >= 31u) continue;
        if (lfBase->rn != lvBase->rt || lfBase->off < 0 || (lfBase->off % 8) != 0 || lfBase->rt >= 31u) continue;
        if (brBase->rn != lfBase->rt) continue;
        if (lvExt->rn != 0u || lvExt->off != 0 || lvExt->rt >= 31u) continue;
        if (lfExt->rn != lvExt->rt || lfExt->off < 0 || (lfExt->off % 8) != 0 || lfExt->rt >= 31u) continue;
        if (brExt->rn != lfExt->rt) continue;

        int32_t const baseSlot  = lfBase->off / 8;
        int32_t const extraSlot = lfExt->off / 8;
        if (baseSlot == extraSlot) continue;
        if (static_cast<size_t>(baseSlot) >= bsSlots.size() || static_cast<size_t>(extraSlot) >= bsSlots.size()) {
            continue;
        }
        uintptr_t const baseVa  = bsSlots[static_cast<size_t>(baseSlot)];
        uintptr_t const extraVa = bsSlots[static_cast<size_t>(extraSlot)];
        if (!img.isText(baseVa) || img.isPltStub(baseVa) || !img.isText(extraVa) || img.isPltStub(extraVa)) continue;
        cands.push_back({baseSlot, static_cast<uint64_t>(baseVa), extraSlot, static_cast<uint64_t>(extraVa)});
    }
    if (cands.size() == 1u) {
        out.blockSourceGetBlockSlot      = cands[0].baseSlot;
        out.blockSourceGetBlockVa        = cands[0].baseVa;
        out.blockSourceGetExtraBlockSlot = cands[0].extraSlot;
        out.blockSourceGetExtraBlockVa   = cands[0].extraVa;
    } else {
        out.notes.push_back(
            "BlockSource::getBlock/getExtraBlock: expected 1 candidate, got " + std::to_string(cands.size())
        );
    }
}

void resolveLevelId(ResolveContext& ctx) {
    auto const& img      = ctx.img;
    auto&       out      = ctx.out;
    auto const& lvSlots  = ctx.getSlots("Level");
    auto const& slvSlots = ctx.getSlots("ServerLevel");
    if (lvSlots.size() < 2u) return;

    struct Cand {
        int32_t  slot = -1;
        uint64_t fn   = 0;
        int32_t  off  = -1;
    };
    std::vector<Cand> cands;
    for (size_t s = 0u; s + 1u < lvSlots.size(); ++s) {
        uintptr_t const fn  = lvSlots[s];
        uintptr_t const fn1 = lvSlots[s + 1u];
        if (!img.isText(fn) || img.isPltStub(fn) || !img.isText(fn1) || img.isPltStub(fn1)) continue;
        if (!slvSlots.empty() && (s >= slvSlots.size() || slvSlots[s] != fn)) continue;

        auto const [ins, cnt]   = img.getInsns(fn, 10u);
        auto const [ins1, cnt1] = img.getInsns(fn1, 2u);
        if (!ins || cnt < 8u || !ins1 || cnt1 != 2u) continue;

        // libc++ SSO string copy into sret x8:
        // ldrb wTag,[x0,#off]; tbnz wTag,#0,long; add xPtr,x0,#off; ... str q0,[x8]; ... ret
        auto const ldTag = decLdrbUimm(ins[0]);
        if (!ldTag || ldTag->rn != 0u || ldTag->off <= 0 || ldTag->off > 0x800 || ldTag->rt >= 31u) continue;
        auto const tbnz = decTbzBit0W(ins[1], fn + 4u, true);
        if (!tbnz || tbnz->reg != ldTag->rt || tbnz->target <= fn + 4u || tbnz->target >= fn + cnt * 4u) continue;
        auto const addPtr = decAddXUimm(ins[2]);
        if (!addPtr || addPtr->rn != 0u || addPtr->imm != ldTag->off || addPtr->rd >= 31u) continue;

        bool sawStrQ = false;
        bool sawRet  = false;
        for (size_t i = 3u; i < cnt; ++i) {
            if (auto const sq = decStrQUimm(ins[i]); sq && sq->rt == 0u && sq->rn == 8u && sq->off == 0) {
                sawStrQ = true;
            }
            if (ins[i] == kInsnRet) {
                sawRet = true;
                break;
            }
        }
        if (!sawStrQ || !sawRet) continue;

        // Adjacent slot [s+1] (setLevelId): add x0, x0, #off; (cmp x0, x1 | b <helper>)
        auto const addDst = decAddXUimm(ins1[0]);
        if (!addDst || addDst->rd != 0u || addDst->rn != 0u || addDst->imm != ldTag->off) continue;
        bool const isCmp = (ins1[1] == 0xEB01001Fu);
        auto const br    = decBBl(ins1[1], fn1 + 4u);
        bool const isB   = (br && !br->isBl && img.isText(br->target));
        if (!isCmp && !isB) continue;

        cands.push_back({static_cast<int32_t>(s), static_cast<uint64_t>(fn), ldTag->off});
    }
    if (cands.size() == 1u) {
        out.levelGetLevelIdSlot = cands[0].slot;
        out.levelGetLevelIdVa   = cands[0].fn;
        out.levelIdOff          = cands[0].off;
    } else {
        out.notes.push_back("Level::getLevelId: expected 1 candidate, got " + std::to_string(cands.size()));
    }
}

std::optional<int32_t> decodeBiomeLookupVecOff(RuntimeImage const& img, uintptr_t fn) {
    if (!img.isText(fn) || img.isPltStub(fn)) return std::nullopt;
    auto const [ins, cnt] = img.getInsns(fn, 10u);
    if (!ins || cnt < 8u) return std::nullopt;
    auto const ld0 = decLdrXUimm(ins[0]);
    auto const ld1 = decLdrXUimm(ins[1]);
    if (!ld0 || !ld1 || ld0->rn != 0u || ld1->rn != 0u) return std::nullopt;
    if (ld0->off < 0x100 || ld1->off != ld0->off + 8 || ld0->rt == ld1->rt) return std::nullopt;
    bool sawSubs  = false;
    bool sawAsr3  = false;
    bool sawAnd16 = false;
    for (size_t i = 2u; i < cnt; ++i) {
        uint32_t const w = ins[i];
        if ((w & 0xFFE00000u) == 0xEB000000u) sawSubs = true;
        if ((w & 0xFFFFFC00u) == 0x9343FC00u) sawAsr3 = true;
        if ((w & 0xFFFFFC00u) == 0x12003C00u && ((w >> 5) & 0x1Fu) == 1u) sawAnd16 = true;
    }
    if (!sawSubs || !sawAsr3 || !sawAnd16) return std::nullopt;
    return ld0->off;
}

int32_t traceX0VcallSlot(uint32_t const* code, size_t blIdx) {
    uint8_t      tracked = 0u;
    size_t const stop    = (blIdx > 24u) ? (blIdx - 24u) : 0u;
    for (size_t k = blIdx; k-- > stop;) {
        uint32_t const wk = code[k];
        if (wk == kInsnRet) break;
        if (auto const mv = decMovXReg(wk); mv && mv->dst == tracked) {
            tracked = mv->src;
            continue;
        }
        if (tracked == 0u) {
            if (auto const br = decBrBlr(wk); br && br->isBlr) {
                size_t const ldStop = (k > 6u) ? (k - 6u) : 0u;
                for (size_t m = k; m-- > ldStop;) {
                    if (auto const ld = decLdrXUimm(code[m]);
                        ld && ld->rt == br->rn && ld->off >= 0 && (ld->off % 8) == 0) {
                        return ld->off / 8;
                    }
                    if (overwritesReg(code[m], br->rn)) break;
                }
                return -1;
            }
        }
        if (overwritesReg(wk, tracked)) return -1;
    }
    return -1;
}

bool isLevelBiomeRegistryGetter(ResolveContext const& ctx, int32_t slot) {
    auto const& img      = ctx.img;
    auto const& lvSlots  = ctx.getSlots("Level");
    auto const& slvSlots = ctx.getSlots("ServerLevel");
    if (slot < 0 || static_cast<size_t>(slot) >= lvSlots.size()) return false;
    uintptr_t const fn = lvSlots[static_cast<size_t>(slot)];
    if (!img.isText(fn) || img.isPltStub(fn)) return false;
    if (!slvSlots.empty() && (static_cast<size_t>(slot) >= slvSlots.size() || slvSlots[static_cast<size_t>(slot)] != fn)) {
        return false;
    }
    auto const [ins, cnt] = img.getInsns(fn, 3u);
    if (!ins || cnt < 2u) return false;
    // Form 1 (26.10-26.33): ldr xA,[x0,#imm]; ldr x0,[xA,#0]; ret
    if (cnt >= 3u && ins[2] == kInsnRet) {
        auto const l0 = decLdrXUimm(ins[0]);
        auto const l1 = decLdrXUimm(ins[1]);
        if (l0 && l1 && l0->rn == 0u && l0->off > 0 && l0->rt < 31u && l1->rt == 0u && l1->rn == l0->rt
            && l1->off == 0) {
            return true;
        }
    }
    // Form 2 (26.40-26.66): ldr x0,[x0,#imm]; b <NonOwnerPtr::get>
    auto const l0 = decLdrXUimm(ins[0]);
    auto const br = decBBl(ins[1], fn + 4u);
    return l0 && l0->rt == 0u && l0->rn == 0u && l0->off > 0 && br && !br->isBl && img.isText(br->target);
}

void resolveBiomeRegistryAnchors(ResolveContext& ctx) {
    auto const& img = ctx.img;
    auto&       out = ctx.out;
    if (out.lrpTickRainVa == 0u || out.blockSourceGetBiomeVa == 0u) return;

    auto const [trSz, trCode, trCnt] = img.getFuncInsns(out.lrpTickRainVa, 64u);
    (void)trSz;
    if (!trCode || trCnt == 0u) return;
    uintptr_t calcRainVa = 0u;
    for (size_t i = 0u; i < trCnt; ++i) {
        auto const br = decBBl(trCode[i], out.lrpTickRainVa + i * 4u);
        if (!br || !br->isBl) continue;
        uintptr_t const tgt = img.resolveVeneer(br->target);
        if (img.isText(tgt) && !img.isPltStub(tgt)) {
            calcRainVa = tgt;
            break;
        }
    }
    if (calcRainVa == 0u) return;

    auto const directVecOff = decodeBiomeLookupVecOff(img, out.blockSourceGetBiomeVa);

    std::set<std::tuple<int32_t, uint64_t, int32_t>> lookupCands;
    std::set<int32_t>                                rainOffCands;

    auto scanRainFn = [&](uintptr_t fn) {
        if (!img.isText(fn) || img.isPltStub(fn)) return;
        auto const [sz, code, cnt] = img.getFuncInsns(fn, 2048u);
        (void)sz;
        if (!code || cnt < 4u) return;
        for (size_t i = 0u; i < cnt; ++i) {
            auto const br = decBBl(code[i], fn + i * 4u);
            if (!br || !br->isBl) continue;
            if (img.resolveVeneer(br->target) != out.blockSourceGetBiomeVa) continue;
            size_t const ldEnd = std::min(cnt, i + 4u);
            for (size_t j = i + 1u; j < ldEnd; ++j) {
                auto const ld = decLdrbUimm(code[j]);
                if (!ld || ld->rn != 0u || ld->off < 0x10 || ld->off > 0x200 || ld->rt >= 31u) continue;
                size_t const cbzEnd = std::min(cnt, j + 5u);
                bool         sawCbz = false;
                for (size_t k = j + 1u; k < cbzEnd; ++k) {
                    if (isCbzW(code[k], ld->rt)) {
                        sawCbz = true;
                        break;
                    }
                }
                if (sawCbz) {
                    rainOffCands.insert(ld->off);
                    if (directVecOff) {
                        int32_t const slot = traceX0VcallSlot(code, i);
                        if (isLevelBiomeRegistryGetter(ctx, slot)) {
                            lookupCands.emplace(slot, static_cast<uint64_t>(out.blockSourceGetBiomeVa), *directVecOff);
                        }
                    }
                    break;
                }
            }
        }
    };

    auto const [crSz, crCode, crCnt] = img.getFuncInsns(calcRainVa, 512u);
    (void)crSz;
    if (crCode && crCnt > 0u) {
        uintptr_t doRainVa = 0u;
        for (size_t i = 0u; i < crCnt && i < 64u; ++i) {
            auto const br = decBBl(crCode[i], calcRainVa + i * 4u);
            if (!br || !br->isBl) continue;
            uintptr_t const tgt = img.resolveVeneer(br->target);
            if (img.isText(tgt) && !img.isPltStub(tgt)) {
                doRainVa = tgt;
                break;
            }
        }
        if (doRainVa != 0u) scanRainFn(doRainVa);
        if (rainOffCands.empty() || (directVecOff && lookupCands.empty())) scanRainFn(calcRainVa);
        if (rainOffCands.empty() || (directVecOff && lookupCands.empty())) {
            for (size_t i = 0u; i + 2u < crCnt; ++i) {
                auto const ld = decLdrbUimm(crCode[i]);
                if (!ld || ld->rn != 0u || ld->off != 0x40 || ld->rt >= 31u) continue;
                bool sawCbz = false;
                for (size_t j = i + 1u; j < std::min(crCnt, i + 5u); ++j) {
                    if (isCbzW(crCode[j], ld->rt)) {
                        sawCbz = true;
                        break;
                    }
                }
                if (!sawCbz) continue;
                for (size_t j = i + 1u; j < std::min(crCnt, i + 16u); ++j) {
                    auto const br = decBBl(crCode[j], calcRainVa + j * 4u);
                    if (!br || !br->isBl) continue;
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (img.isText(tgt) && !img.isPltStub(tgt)) scanRainFn(tgt);
                }
            }
        }
    }

    // Fallback path: prefer direct calls/tail-calls from BlockSource::getBiome over 1-hop
    // callees (e.g. LevelChunk::getBiome), which can target a separate identical copy of
    // BiomeRegistry::lookupById (const vs non-const overload).
    if (!directVecOff && lookupCands.empty()) {
        auto const [gbSz, gbCode, gbCnt] = img.getFuncInsns(out.blockSourceGetBiomeVa, 96u);
        (void)gbSz;
        std::set<std::tuple<int32_t, uint64_t, int32_t>> directCands;
        std::set<std::tuple<int32_t, uint64_t, int32_t>> indirectCands;
        std::set<uintptr_t>                              visited;
        for (size_t i = 0u; gbCode && i < gbCnt; ++i) {
            auto const br = decBBl(gbCode[i], out.blockSourceGetBiomeVa + i * 4u);
            if (!br) continue;
            uintptr_t const inner = img.resolveVeneer(br->target);
            if (!img.isText(inner) || img.isPltStub(inner) || !visited.insert(inner).second) continue;
            if (auto const vecOff = decodeBiomeLookupVecOff(img, inner)) {
                int32_t const slot = traceX0VcallSlot(gbCode, i);
                if (isLevelBiomeRegistryGetter(ctx, slot)) {
                    directCands.emplace(slot, static_cast<uint64_t>(inner), *vecOff);
                }
                continue;
            }
            auto const [inSz, inCode, inCnt] = img.getFuncInsns(inner, 128u);
            (void)inSz;
            for (size_t j = 0u; inCode && j < inCnt; ++j) {
                auto const br2 = decBBl(inCode[j], inner + j * 4u);
                if (!br2 || !br2->isBl) continue;
                uintptr_t const tgt    = img.resolveVeneer(br2->target);
                auto const      vecOff = decodeBiomeLookupVecOff(img, tgt);
                if (!vecOff) continue;
                int32_t const slot = traceX0VcallSlot(inCode, j);
                if (isLevelBiomeRegistryGetter(ctx, slot)) {
                    indirectCands.emplace(slot, static_cast<uint64_t>(tgt), *vecOff);
                }
            }
        }
        lookupCands = !directCands.empty() ? std::move(directCands) : std::move(indirectCands);
    }

    if (lookupCands.size() == 1u) {
        auto const [slot, lookupVa, vecOff] = *lookupCands.begin();
        out.levelGetBiomeRegistrySlot       = slot;
        out.biomeRegistryLookupByIdVa       = lookupVa;
        out.biomeRegistryVecOff             = vecOff;
    } else {
        out.notes.push_back(
            "BiomeRegistry::lookupById: expected 1 unique (slot,lookup,vecOff) tuple, got "
            + std::to_string(lookupCands.size())
        );
    }
    if (rainOffCands.size() == 1u) {
        out.biomeRainOff = *rainOffCands.begin();
    } else {
        out.notes.push_back("Biome::mRain: expected 1 candidate, got " + std::to_string(rainOffCands.size()));
    }
}

void resolveActorSetNameTag(ResolveContext& ctx) {
    auto const& img    = ctx.img;
    auto&       out    = ctx.out;
    auto const  strVas = img.findRodataCstrExact("LinksTag");
    if (strVas.empty()) {
        out.notes.emplace_back("Actor::setNameTag: string \"LinksTag\" not found");
        return;
    }

    std::set<uintptr_t> checked;
    std::set<uintptr_t> candidates;
    for (auto const& [va, pcs] : img.findAdrpAddXrefsBatch(strVas)) {
        (void)va;
        for (uintptr_t pc : pcs) {
            uintptr_t const xrefFn = img.funcBounds(pc).first;
            if (!ctx.concreteEntry(xrefFn)) continue;
            auto it = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), xrefFn);
            if (it == img.ehStarts.end() || *it != xrefFn) continue;
            for (int back = 0; back <= 12; ++back) {
                uintptr_t const fn = *it;
                if (checked.insert(fn).second && ctx.concreteEntry(fn)) {
                    auto const [size, code, count] = img.getFuncInsns(fn, 0x450u / 4u + 1u);
                    if (code != nullptr && size >= 0x100u && size <= 0x450u && count * 4u == size
                        && hasImm32Insn(code, count, 0x1779e2c7u)) {
                        bool callsLdrb30 = false;
                        bool callsAdd18  = false;

                        bool hasLdrb30 = false;
                        bool hasLdr20  = false;
                        bool hasLdr420 = false;
                        bool hasMov4   = false;
                        bool hasMov84  = false;
                        for (size_t i = 0u; i < count; ++i) {
                            uint32_t const w = code[i];
                            if (auto const ld = decLdrbUimm(w); ld && ld->off == 0x30) {
                                hasLdrb30 = true;
                            } else if (auto const target = renderCall(img, fn, code, i)) {
                                // 26.40+ outlines both name tag accesses into two-instruction leaves.
                                auto const [leaf, n] = img.getInsns(target, 2u);
                                if (n == 2u && leaf[1] == kInsnRet) {
                                    if (leaf[0] == 0x3940c000u) callsLdrb30 = true; // ldrb w0, [x0, #0x30]
                                    if (leaf[0] == 0x91006000u) callsAdd18 = true;  // add x0, x0, #0x18
                                }
                            }
                            if (auto const ld = decLdrXUimm(w); ld && ld->rt == 1u && ld->rn == 8u) {
                                if (ld->off == 0x20) hasLdr20 = true;
                                else if (ld->off == 0x420) hasLdr420 = true;
                            }
                            if (auto const mz = decMovzW(w); mz && mz->rd == 1u) {
                                if (mz->imm16 == 4u) hasMov4 = true;
                                else if (mz->imm16 == 0x84u) hasMov84 = true;
                            } else if (w == 0x321E03E1u) {
                                // orr w1, wzr, #4
                                hasMov4 = true;
                            }
                        }
                        if ((hasLdrb30 || (callsLdrb30 && callsAdd18))
                            && ((hasLdr20 && hasLdr420) || (hasMov4 && hasMov84))) {
                            candidates.insert(fn);
                        }
                    }
                }
                if (it == img.ehStarts.begin()) break;
                --it;
            }
        }
    }

    if (candidates.size() == 1u) {
        out.actorSetNameTagVa = *candidates.begin();
    } else {
        out.notes.push_back("Actor::setNameTag: expected 1 candidate, got " + std::to_string(candidates.size()));
    }
}

void resolvePlayerClientSubId(ResolveContext& ctx) {
    auto const& img = ctx.img;
    auto&       out = ctx.out;
    if (out.vtablePlayer == 0u) {
        out.notes.emplace_back("Player::mClientSubId: vtablePlayer not resolved");
        return;
    }

    // out.vtablePlayer already points to slot 0 (_ZTV6Player + 0x10).
    auto const xrefMap = img.findAdrpAddXrefsBatch({out.vtablePlayer});
    auto const xIt     = xrefMap.find(out.vtablePlayer);
    if (xIt == xrefMap.end() || xIt->second.empty()) {
        out.notes.emplace_back("Player::mClientSubId: no adrp+add refs to vtablePlayer");
        return;
    }

    std::set<uintptr_t> fns;
    for (uintptr_t pc : xIt->second) {
        uintptr_t const fn = img.funcBounds(pc).first;
        if (ctx.concreteEntry(fn)) fns.insert(fn);
    }

    uintptr_t ctorFn   = 0u;
    size_t    ctorSize = 0u;
    for (uintptr_t fn : fns) {
        size_t const sz = img.funcSize(fn);
        if (sz > ctorSize) {
            ctorSize = sz;
            ctorFn   = fn;
        }
    }
    if (ctorFn == 0u) {
        out.notes.emplace_back("Player::mClientSubId: no concrete function referencing vtablePlayer");
        return;
    }

    auto const [fnBytes, code, count] = img.getFuncInsns(ctorFn, 8192u);
    (void)fnBytes;
    if (!code || count == 0u) return;

    std::optional<int32_t> spillOff;
    size_t const           prologueEnd = std::min<size_t>(count, 40u);
    for (size_t i = 0u; i < prologueEnd; ++i) {
        uint32_t const w = code[i];
        if (auto const st = decStrWUimm(w); st && st->rt == 6u && st->rn == 31u) {
            spillOff = st->off;
            break;
        }
        if (auto const stp = decStpWSigned(w); stp && stp->rn == 31u) {
            if (stp->rt1 == 6u && stp->off >= 0) {
                spillOff = stp->off;
                break;
            }
            if (stp->rt2 == 6u && stp->off + 4 >= 0) {
                spillOff = stp->off + 4;
                break;
            }
        }
    }
    if (!spillOff) {
        out.notes.emplace_back("Player::mClientSubId: no w6 spill to [sp, #imm] in first 40 insns");
        return;
    }

    std::set<int32_t> hits;
    for (size_t i = 0u; i < count; ++i) {
        auto const ld = decLdrWUimm(code[i]);
        if (!ld || ld->rn != 31u || ld->off != *spillOff || ld->rt >= 31u) continue;
        size_t const winEnd = std::min(count, i + 26u);
        for (size_t j = i + 1u; j < winEnd; ++j) {
            uint32_t const wj = code[j];
            if (arm64decode::isBl(wj)) break;
            if (auto const sb = decStrbUimm(wj); sb && sb->rn == 19u && sb->rt == ld->rt) {
                hits.insert(sb->off);
            }
        }
    }

    if (hits.size() == 1u) {
        int32_t const off = *hits.begin();
        if (out.playerSkinOff < 0 || off == out.playerSkinOff + 0x50) {
            out.playerClientSubIdOff = off;
        } else {
            out.notes.emplace_back("Player::mClientSubId: offset mismatch against playerSkinOff + 0x50");
        }
    } else {
        out.notes.push_back("Player::mClientSubId: expected 1 hit, got " + std::to_string(hits.size()));
    }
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

        // Fallback: when add x0,x0,#8; b target thunks were inlined, harvest direct BL targets preceded
        // by add x0, xR, #8 inside ARD::render6 and Actor vtable/TU functions (and probe getter's end).
        if (!out.entityGetStatusFlagVa || !out.entitySetStatusFlagVa) {
            constexpr uint32_t kActorDataFlagComponent       = 0xc67426f3u;
            constexpr uint32_t kActorDataDirtyFlagsComponent = 0xc131f6a8u;
            std::set<uintptr_t> harvested;
            auto harvestAdd8Bl = [&](uintptr_t fn) {
                if (!img.isText(fn) || img.isPltStub(fn)) return;
                auto const [bytes, code, count] = img.getFuncInsns(fn, 1024u);
                (void)bytes;
                for (size_t i = 0; code && i < count; ++i) {
                    auto const ad = decAddXUimm(code[i]);
                    if (!ad || ad->rd != 0 || ad->rn >= 31 || ad->imm != 8) continue;
                    size_t const end = std::min(count, i + 5u);
                    for (size_t j = i + 1u; j < end; ++j) {
                        uint32_t const w = code[j];
                        if (auto const br = decBBl(w, fn + j * 4u); br && br->isBl) {
                            uintptr_t const tgt = img.resolveVeneer(br->target);
                            if (img.isText(tgt) && !img.isPltStub(tgt)) harvested.insert(tgt);
                            break;
                        }
                        if (w == kInsnRet || decBrBlr(w) || overwritesReg(w, 0)) break;
                    }
                }
            };
            auto classifyFlagFn = [&](uintptr_t fn, std::set<uintptr_t>& getters, std::set<uintptr_t>& setters) {
                if (!fn || !std::binary_search(img.ehStarts.begin(), img.ehStarts.end(), fn)) return;
                auto const [bytes, code, count] = img.getFuncInsns(fn, 512u);
                if (!code || count < 4u || bytes != count * 4u) return;
                if (!hasImm32Insn(code, count, kActorDataFlagComponent)) return;
                (hasImm32Insn(code, count, kActorDataDirtyFlagsComponent) ? setters : getters).insert(fn);
            };

            harvestAdd8Bl(out.actorRenderDispatcherRender6Va);
            uintptr_t acMin = UINTPTR_MAX;
            uintptr_t acMax = 0;
            for (uintptr_t fn : acSlots) {
                if (img.isText(fn) && !img.isPltStub(fn)) {
                    harvestAdd8Bl(fn);
                    acMin = std::min(acMin, fn);
                    acMax = std::max(acMax, fn);
                }
            }
            if (acMin <= acMax && (acMax - acMin) <= 0x200000u && !img.ehStarts.empty()) {
                uintptr_t const lo  = (acMin > 0x10000u) ? (acMin - 0x10000u) : img.textRange.start;
                uintptr_t const hi  = acMax + 0x10000u;
                auto const      it0 = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), lo);
                auto const      it1 = std::upper_bound(img.ehStarts.begin(), img.ehStarts.end(), hi);
                for (auto it = it0; it != it1; ++it) harvestAdd8Bl(*it);
            }

            std::set<uintptr_t> getters, setters;
            for (uintptr_t fn : harvested) classifyFlagFn(fn, getters, setters);

            if (!out.entityGetStatusFlagVa && getters.size() == 1u) {
                out.entityGetStatusFlagVa = *getters.begin();
                std::erase_if(out.notes, [](std::string const& note) {
                    return note.rfind("Entity getStatusFlag:", 0) == 0;
                });
            }
            if (!out.entitySetStatusFlagVa && out.entityGetStatusFlagVa != 0) {
                classifyFlagFn(img.funcBounds(out.entityGetStatusFlagVa).second, getters, setters);
            }
            if (!out.entitySetStatusFlagVa && setters.size() == 1u) {
                out.entitySetStatusFlagVa = *setters.begin();
                std::erase_if(out.notes, [](std::string const& note) {
                    return note.rfind("Entity setStatusFlag:", 0) == 0;
                });
            }
        }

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

        // Fallback: when actorGetRendererIdSlot path misses either HashedString assign helper,
        // locate FNV-1a 64-bit computeHash (0xcbf29ce484222325) in .text and match the adjacent
        // [copy, move] pair right after it.
        if (!out.hashedStringCopyAssignVa || !out.hashedStringMoveAssignVa) {
            constexpr uint64_t kFnv1a64Basis = 0xcbf29ce484222325ULL;
            constexpr std::array<uint16_t, 4> kChunks{
                static_cast<uint16_t>(kFnv1a64Basis & 0xFFFFu),
                static_cast<uint16_t>((kFnv1a64Basis >> 16) & 0xFFFFu),
                static_cast<uint16_t>((kFnv1a64Basis >> 32) & 0xFFFFu),
                static_cast<uint16_t>((kFnv1a64Basis >> 48) & 0xFFFFu),
            };
            auto isHashedStringCopy = [&](uintptr_t fn) {
                auto const [bytes, code, count] = img.getFuncInsns(fn, 0x180u / 4u);
                if (!code || bytes < 0x20u || bytes > 0x180u || bytes != count * 4u) return false;
                bool hasCmp = false;
                bool hasClr = false;
                for (size_t i = 0; i < count; ++i) {
                    if (code[i] == 0xEB01001Fu) hasCmp = true; // cmp x0, x1
                    if (auto const st = decStrXUimm(code[i]); st && st->rt == 31u && st->rn < 31u && st->off == 0x20) {
                        hasClr = true;
                    }
                    if (hasCmp && hasClr) return true;
                }
                return false;
            };
            auto isHashedStringMove = [&](uintptr_t fn) {
                auto const [bytes, code, count] = img.getFuncInsns(fn, 0x180u / 4u);
                if (!code || bytes < 0x20u || bytes > 0x180u || bytes != count * 4u) return false;
                bool hasStrh = false;
                bool hasClr  = false;
                for (size_t i = 0; i < count; ++i) {
                    uint32_t const w = code[i];
                    if ((w & 0xFFFFFC1Fu) == 0x7900101Fu && ((w >> 5) & 0x1Fu) < 31u) hasStrh = true; // strh wzr,[xR,#8]
                    if (auto const st = decStrXUimm(w); st && st->rt == 31u && st->rn < 31u && st->off == 0x20) {
                        hasClr = true;
                    }
                    if (hasStrh && hasClr) return true;
                }
                return false;
            };

            size_t const words =
                (img.textRange.start && img.textRange.start < img.textRange.end)
                    ? static_cast<size_t>((img.textRange.end - img.textRange.start) / 4u)
                    : 0u;
            auto const [tp, tn] = img.getInsns(img.textRange.start, words);
            std::set<uintptr_t>                       fnvFns;
            std::set<std::pair<uintptr_t, uintptr_t>> pairs;
            for (size_t i = 0; tp && i < tn; ++i) {
                uint32_t const w = tp[i];
                if ((w & 0xFF800000u) != 0xD2800000u) continue; // movz Xd, #imm16, lsl #(hw*16)
                uint32_t const hw = (w >> 21) & 3u;
                if (static_cast<uint16_t>((w >> 5) & 0xFFFFu) != kChunks[hw]) continue;
                uint8_t const rd   = static_cast<uint8_t>(w & 0x1Fu);
                uint8_t       seen = static_cast<uint8_t>(1u << hw);
                size_t const  end  = std::min(tn, i + 13u);
                for (size_t j = i + 1u; j < end && seen != 0xFu; ++j) {
                    uint32_t const wj = tp[j];
                    if ((wj & 0xFF800000u) == 0xF2800000u && (wj & 0x1Fu) == rd) { // movk Xd, #imm16, lsl #(hw2*16)
                        uint32_t const hw2 = (wj >> 21) & 3u;
                        if (static_cast<uint16_t>((wj >> 5) & 0xFFFFu) == kChunks[hw2]) {
                            seen = static_cast<uint8_t>(seen | (1u << hw2));
                            continue;
                        }
                        break;
                    }
                    if (arm64decode::isBl(wj) || decBrBlr(wj) || wj == kInsnRet || overwritesReg(wj, rd)) break;
                }
                if (seen != 0xFu) continue;
                uintptr_t const fn = img.funcBounds(img.textRange.start + i * 4u).first;
                if (!img.isText(fn) || img.isPltStub(fn) || !fnvFns.insert(fn).second) continue;
                auto const it0 = std::lower_bound(img.ehStarts.begin(), img.ehStarts.end(), fn);
                if (it0 == img.ehStarts.end() || *it0 != fn) continue;
                uintptr_t const winEnd = fn + 0x4000u;
                size_t          steps  = 0;
                for (auto it = std::next(it0); it != img.ehStarts.end() && *it < winEnd && steps < 32u;
                     ++it, ++steps) {
                    auto const nextIt = std::next(it);
                    if (nextIt == img.ehStarts.end()) break;
                    uintptr_t const copyFn = *it;
                    uintptr_t const moveFn = *nextIt;
                    if (img.funcBounds(copyFn).second != moveFn) continue;
                    if (!img.isText(copyFn) || img.isPltStub(copyFn) || !img.isText(moveFn) || img.isPltStub(moveFn)) {
                        continue;
                    }
                    if (out.hashedStringCopyAssignVa && copyFn != out.hashedStringCopyAssignVa) continue;
                    if (out.hashedStringMoveAssignVa && moveFn != out.hashedStringMoveAssignVa) continue;
                    if (isHashedStringCopy(copyFn) && isHashedStringMove(moveFn)) {
                        pairs.emplace(copyFn, moveFn);
                        break;
                    }
                }
            }
            if (pairs.size() == 1u) {
                auto const [copyFn, moveFn] = *pairs.begin();
                if (!out.hashedStringCopyAssignVa) {
                    out.hashedStringCopyAssignVa = copyFn;
                    std::erase_if(out.notes, [](std::string const& note) {
                        return note.rfind("hashedStringCopyAssignVa:", 0) == 0;
                    });
                }
                if (!out.hashedStringMoveAssignVa) {
                    out.hashedStringMoveAssignVa = moveFn;
                }
            }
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
    resolveAnimCompAndUseSync(ctx, out);
    resolveWeatherBiomeTemperature(ctx);
    resolveLrpCameraUnderLiquid(ctx);
    resolveBlockSourceDimensionAndLevel(ctx);
    resolveBlockSourceGetAndExtraBlock(ctx);
    resolveLevelId(ctx);
    resolveBiomeRegistryAnchors(ctx);
    resolveActorSetNameTag(ctx);
    resolvePlayerClientSubId(ctx);
}

} // namespace playback::platform::android::anchors_detail
