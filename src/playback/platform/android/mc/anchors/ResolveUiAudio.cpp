#include "playback/platform/android/mc/anchors/ResolveInternal.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/anchors/Arm64Decode.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::platform::android::anchors_detail {

static void resolveIdlePauseFocusEcoAnchors(RuntimeImage const& img, AndroidGameAnchors& out, ResolveContext& ctx) {
    constexpr std::string_view kIdleRouteStr         = "/idle-route";
    constexpr std::string_view kEcoModeOptStr        = "options.enableEcoMode";
    constexpr std::string_view kPauseLamLegacySub    = "13MinecraftGame13openPauseMenuEvE3$_0";
    constexpr std::string_view kPauseLamModernSub    = "20SceneStackNavigation13openPauseMenuER14IMinecraftGameE3$_0";
    constexpr std::string_view kEcoInitLamSub        = "18_initEcoModeSystemEvE3$_0";

    auto const exactHits = img.findRodataCstrExactBatch({kIdleRouteStr, kEcoModeOptStr});
    auto const getExact  = [&](std::string_view s) -> std::vector<uintptr_t> {
        if (auto it = exactHits.find(s); it != exactHits.end()) return it->second;
        return {};
    };
    auto const idleRouteStrs = getExact(kIdleRouteStr);
    auto const ecoOptStrs    = getExact(kEcoModeOptStr);

    auto const lamSubHits = img.findRodataCstrSubstrBatch({
        {kPauseLamLegacySub, 16u},
        {kPauseLamModernSub, 16u},
        {kEcoInitLamSub, 16u},
    });

    std::set<uintptr_t> ecoInitSlot6Fns;
    for (auto const& [va, ztsStr] : lamSubHits[2]) {
        (void)va;
        if (ztsStr.rfind("NSt", 0) != 0) continue;
        for (auto const& cand : img.resolvePrimaryVtable(ztsStr, nullptr, false)) {
            if (cand.slots.size() > 6u && img.isText(cand.slots[6])) {
                ecoInitSlot6Fns.insert(img.resolveVeneer(cand.slots[6]));
            }
        }
    }

    std::vector<uintptr_t> xrefTargets;
    xrefTargets.reserve(idleRouteStrs.size() + ecoOptStrs.size());
    xrefTargets.insert(xrefTargets.end(), idleRouteStrs.begin(), idleRouteStrs.end());
    xrefTargets.insert(xrefTargets.end(), ecoOptStrs.begin(), ecoOptStrs.end());
    auto const xrefMap = img.findAdrpAddXrefsBatch(xrefTargets);
    auto const getXrefs = [&](uintptr_t va) -> std::vector<uintptr_t> const* {
        auto it = xrefMap.find(va);
        return (it != xrefMap.end()) ? &it->second : nullptr;
    };

    // 1. oreUiRouterPushRouteVa via "/idle-route" inside a small caller (direct mov w2, wzr/#1; bl OR 2-insn thunk).
    {
        auto followBoolThunk = [&](uintptr_t target) -> std::optional<uintptr_t> {
            uintptr_t const thunk = img.resolveVeneer(target);
            if (!img.isText(thunk) || img.isPltStub(thunk)) return std::nullopt;
            auto const [ins, cnt] = img.getInsns(thunk, 2u);
            if (!ins || cnt != 2u) return std::nullopt;
            bool const setsW2 = (decMovWWzr(ins[0]) == 2u) || (decMovWImm1(ins[0]) == 2u);
            if (!setsW2) return std::nullopt;
            auto const br = decBBl(ins[1], thunk + 4u);
            if (!br || br->isBl) return std::nullopt;
            uintptr_t const impl = img.resolveVeneer(br->target);
            if (!img.isText(impl) || img.isPltStub(impl) || img.funcSize(impl) < 0x100u) return std::nullopt;
            return impl;
        };

        std::set<uintptr_t> allCands;
        std::set<uintptr_t> preferredCands;
        for (uintptr_t strVa : idleRouteStrs) {
            auto const* pcs = getXrefs(strVa);
            if (!pcs) continue;
            for (uintptr_t xpc : *pcs) {
                auto const [fnStart, fnEnd] = img.funcBounds(xpc);
                if (!img.isText(fnStart) || fnEnd <= fnStart) continue;
                size_t const fnSz = static_cast<size_t>(fnEnd - fnStart);
                if (fnSz > 0x280u) continue;
                size_t const maxInsns = std::min<size_t>(24u, static_cast<size_t>((fnEnd - xpc) / 4u));
                auto const [ins, cnt] = img.getInsns(xpc, maxInsns);
                if (!ins || cnt == 0u) continue;
                for (size_t i = 0u; i < cnt; ++i) {
                    if (ins[i] == kInsnRet) break;
                    auto const br = decBBl(ins[i], xpc + i * 4u);
                    if (!br || !br->isBl) continue;
                    std::optional<uintptr_t> impl = followBoolThunk(br->target);
                    if (!impl) {
                        bool hasW2Bool = false;
                        bool hasX1Addr = false;
                        for (size_t k = i; k > 0u && i - k < 4u;) {
                            uint32_t const prev = ins[--k];
                            if (prev == kInsnRet || decBBl(prev, xpc + k * 4u).has_value() || decBrBlr(prev)) break;
                            if (decMovWWzr(prev) == 2u || decMovWImm1(prev) == 2u) hasW2Bool = true;
                            if (auto const add = decAddXUimm(prev); add && add->rd == 1u && add->rn == 31u) {
                                hasX1Addr = true;
                            }
                            if (auto const sub = decSubXUimm(prev); sub && sub->rd == 1u && sub->rn == 29u) {
                                hasX1Addr = true;
                            }
                        }
                        if (hasW2Bool && hasX1Addr) {
                            uintptr_t const direct = img.resolveVeneer(br->target);
                            if (img.isText(direct) && !img.isPltStub(direct) && img.funcSize(direct) >= 0x100u) {
                                impl = direct;
                            }
                        }
                    }
                    if (impl) {
                        allCands.insert(*impl);
                        if (ecoInitSlot6Fns.count(img.resolveVeneer(fnStart)) != 0u) {
                            preferredCands.insert(*impl);
                        }
                        break;
                    }
                }
            }
        }
        auto const& chosen = (preferredCands.size() == 1u) ? preferredCands : allCands;
        if (chosen.size() == 1u) {
            out.oreUiRouterPushRouteVa = *chosen.begin();
        } else {
            out.notes.push_back(
                "OreUI Router::_pushRoute: expected 1 candidate, got " + std::to_string(allCands.size())
            );
        }
    }

    // 2. openPauseMenuVa via captureless std::function::__func::__invoke (slot[6]) of the openPauseMenu lambda.
    {
        std::set<uintptr_t> pauseCands;
        for (size_t idx : {size_t{0}, size_t{1}}) {
            for (auto const& [va, ztsStr] : lamSubHits[idx]) {
                (void)va;
                if (ztsStr.rfind("NSt", 0) != 0) continue;
                for (auto const& cand : img.resolvePrimaryVtable(ztsStr, nullptr, false)) {
                    if (cand.slots.size() < 8u || !img.isText(cand.slots[6])) continue;
                    uintptr_t const invokeFn = img.resolveVeneer(cand.slots[6]);
                    if (!img.isText(invokeFn)) continue;
                    size_t const invokeSz = img.funcSize(invokeFn);
                    if (invokeSz < 0x80u || invokeSz > 0x280u) continue;
                    // Stateless check: slot[4] (destroy) must be a bare ret (optional leading BTI c).
                    uintptr_t const destroyFn = img.resolveVeneer(cand.slots[4]);
                    if (!img.isText(destroyFn)) continue;
                    auto const [dIns, dCnt] = img.getInsns(destroyFn, 2u);
                    size_t const dIdx       = (dIns && dCnt >= 1u && dIns[0] == 0xD503245Fu) ? 1u : 0u;
                    if (!dIns || dCnt <= dIdx || dIns[dIdx] != kInsnRet) continue;
                    pauseCands.insert(invokeFn);
                }
            }
        }
        if (pauseCands.size() == 1u) {
            out.openPauseMenuVa = *pauseCands.begin();
        } else {
            out.notes.push_back("openPauseMenu: expected 1 candidate, got " + std::to_string(pauseCands.size()));
        }
    }

    // 3. AppPlatform::getFocusState slot/VA & focused enum value (direct and pimpl layouts, full vtable > 256).
    {
        auto [apName, apCand] =
            img.resolvePrimaryFromAlternates({"11AppPlatform", "19AppPlatform_android"}, &ctx.exactCache);
        (void)apName;
        if (!apCand || apCand->slots.size() < 2u) {
            out.notes.push_back("AppPlatform::getFocusState: primary vtable not found or too short");
        } else {
            auto const& apSlots      = apCand->slots;
            auto        makeFieldKey = [](int32_t pimplOff, int32_t focusOff) -> uint64_t {
                return (static_cast<uint64_t>(static_cast<uint32_t>(pimplOff)) << 32u)
                     | static_cast<uint64_t>(static_cast<uint32_t>(focusOff));
            };

            struct GetterCand {
                int       slot     = -1;
                uintptr_t va       = 0;
                int32_t   pimplOff = -1;
                int32_t   focusOff = -1;
            };
            std::vector<GetterCand> getters;
            std::vector<uint64_t>   getterKeys;
            for (size_t idx = 0u; idx < apSlots.size(); ++idx) {
                uintptr_t const fn = img.resolveVeneer(apSlots[idx]);
                if (!img.isText(fn) || img.isPltStub(fn)) continue;
                auto const [sz, ins, cnt] = img.getFuncInsns(fn, 4u);
                if (!ins || sz > 0x10u) continue;
                int32_t pimplOff = -1;
                int32_t focusOff = -1;
                if (cnt == 2u && ins[1] == kInsnRet) {
                    if (auto const ld = decLdrWUimm(ins[0]); ld && ld->rt == 0u && ld->rn == 0u && ld->off > 0) {
                        focusOff = ld->off;
                    }
                } else if (cnt == 3u && ins[2] == kInsnRet) {
                    auto const lp = decLdrXUimm(ins[0]);
                    auto const ld = decLdrWUimm(ins[1]);
                    if (lp && ld && lp->rn == 0u && lp->rt != 0u && lp->rt < 31u && lp->off >= 0 && ld->rt == 0u
                        && ld->rn == lp->rt && ld->off > 0) {
                        pimplOff = lp->off;
                        focusOff = ld->off;
                    }
                }
                if (focusOff <= 0) continue;
                getters.push_back({static_cast<int>(idx), fn, pimplOff, focusOff});
                getterKeys.push_back(makeFieldKey(pimplOff, focusOff));
            }
            std::sort(getterKeys.begin(), getterKeys.end());
            getterKeys.erase(std::unique(getterKeys.begin(), getterKeys.end()), getterKeys.end());

            using SlotStoreMap = std::unordered_map<uint64_t, std::set<int32_t>>;
            auto collectStores = [&](uintptr_t fn) -> SlotStoreMap {
                SlotStoreMap    vals;
                uintptr_t const entry = img.resolveVeneer(fn);
                if (!img.isText(entry) || img.isPltStub(entry)) return vals;
                auto const [sz, ins, cnt] = img.getFuncInsns(entry, 128u);
                if (!ins || cnt == 0u || sz > 0x200u) return vals;

                std::array<bool, 32>    regIsThis{};
                std::array<int32_t, 32> regPimpl{};
                std::array<int32_t, 32> regConstW{};
                regPimpl.fill(-1);
                regConstW.fill(-1);
                regIsThis[0]  = true;
                regConstW[31] = 0;

                auto clearReg = [&](uint8_t r) {
                    if (r >= 31u) return;
                    regIsThis[r] = false;
                    regPimpl[r]  = -1;
                    regConstW[r] = -1;
                };
                auto clearCallerSaved = [&]() {
                    for (uint8_t r = 0u; r < 19u; ++r) clearReg(r);
                };

                for (size_t i = 0u; i < cnt; ++i) {
                    uint32_t const w = ins[i];
                    if (auto const st = decStrWUimm(w)) {
                        if (st->rn < 31u && st->off > 0) {
                            int32_t pimplOff = -2;
                            if (regIsThis[st->rn]) {
                                pimplOff = -1;
                            } else if (regPimpl[st->rn] >= 0) {
                                pimplOff = regPimpl[st->rn];
                            }
                            if (pimplOff >= -1) {
                                uint64_t const key = makeFieldKey(pimplOff, st->off);
                                if (std::binary_search(getterKeys.begin(), getterKeys.end(), key)) {
                                    int32_t const val = (st->rt == 31u) ? 0 : regConstW[st->rt];
                                    if (val >= 0) vals[key].insert(val);
                                }
                            }
                        }
                        continue;
                    }
                    if (decBBl(w, entry + i * 4u) || decBrBlr(w)) {
                        if (auto const br = decBBl(w, entry + i * 4u); br && br->isBl) {
                            clearCallerSaved();
                        } else if (auto const rb = decBrBlr(w); rb && rb->isBlr) {
                            clearCallerSaved();
                        }
                        continue;
                    }
                    if (auto const mx = decMovXReg(w)) {
                        if (mx->dst < 31u) {
                            bool const    srcThis  = (mx->src < 31u) && regIsThis[mx->src];
                            int32_t const srcPimpl = (mx->src < 31u) ? regPimpl[mx->src] : -1;
                            clearReg(mx->dst);
                            regIsThis[mx->dst] = srcThis;
                            regPimpl[mx->dst]  = srcPimpl;
                        }
                        continue;
                    }
                    if (auto const lx = decLdrXUimm(w)) {
                        if (lx->rt < 31u) {
                            bool const srcThis = (lx->rn < 31u) && regIsThis[lx->rn];
                            clearReg(lx->rt);
                            if (srcThis && lx->off >= 0) regPimpl[lx->rt] = lx->off;
                        }
                        continue;
                    }
                    if (auto const mw = decMovWWzr(w)) {
                        if (*mw < 31u) {
                            clearReg(*mw);
                            regConstW[*mw] = 0;
                        }
                        continue;
                    }
                    if (auto const m1 = decMovWImm1(w)) {
                        if (*m1 < 31u) {
                            clearReg(*m1);
                            regConstW[*m1] = 1;
                        }
                        continue;
                    }
                    if (auto const mz = decMovzW(w)) {
                        if (mz->rd < 31u) {
                            clearReg(mz->rd);
                            regConstW[mz->rd] = (mz->imm16 <= 16u) ? static_cast<int32_t>(mz->imm16) : -1;
                        }
                        continue;
                    }
                    if (auto const mw = decMovWReg(w)) {
                        if (mw->dst < 31u) {
                            int32_t const val = (mw->src == 31u) ? 0 : regConstW[mw->src];
                            clearReg(mw->dst);
                            regConstW[mw->dst] = val;
                        }
                        continue;
                    }
                    if (auto const add = decAddXUimm(w)) {
                        clearReg(add->rd);
                        continue;
                    }
                    if (auto const sub = decSubXUimm(w)) {
                        clearReg(sub->rd);
                        continue;
                    }
                    if (auto const lw = decLdrWUimm(w)) {
                        clearReg(lw->rt);
                        continue;
                    }
                    if (auto const lb = decLdrbUimm(w)) {
                        clearReg(lb->rt);
                        continue;
                    }
                    if (auto const ldp = decLdpXSigned(w)) {
                        clearReg(ldp->rt1);
                        clearReg(ldp->rt2);
                        continue;
                    }
                    if (auto const ad = decAdrp(w, entry + i * 4u)) {
                        clearReg(ad->rd);
                        continue;
                    }
                }
                return vals;
            };

            struct FocusCand {
                int       slot       = -1;
                uintptr_t va         = 0;
                int32_t   focusedVal = -1;
            };
            std::vector<FocusCand> focusCands;
            if (!getters.empty()) {
                std::vector<SlotStoreMap> slotStores(apSlots.size());
                for (size_t k = 0u; k < apSlots.size(); ++k) {
                    slotStores[k] = collectStores(apSlots[k]);
                }
                for (auto const& g : getters) {
                    uint64_t const    key = makeFieldKey(g.pimplOff, g.focusOff);
                    std::set<int32_t> focusedVals;
                    for (size_t k = 0u; k + 1u < apSlots.size(); ++k) {
                        auto const itLost = slotStores[k].find(key);
                        if (itLost == slotStores[k].end() || itLost->second.size() != 1u) continue;
                        auto const itGained = slotStores[k + 1u].find(key);
                        if (itGained == slotStores[k + 1u].end() || itGained->second.size() != 1u) continue;
                        int32_t const lostVal   = *itLost->second.begin();
                        int32_t const gainedVal = *itGained->second.begin();
                        if (lostVal == gainedVal) continue;
                        if ((lostVal != 0 && lostVal != 1) || (gainedVal != 0 && gainedVal != 1)) continue;
                        focusedVals.insert(gainedVal);
                    }
                    if (focusedVals.size() == 1u) {
                        focusCands.push_back({g.slot, g.va, *focusedVals.begin()});
                    }
                }
            }
            if (focusCands.size() == 1u) {
                out.appPlatformGetFocusStateSlot = focusCands[0].slot;
                out.appPlatformGetFocusStateVa   = focusCands[0].va;
                out.appFocusStateFocusedVal      = focusCands[0].focusedVal;
                auto const slotIdx               = static_cast<size_t>(out.appPlatformGetFocusStateSlot);
                auto       resolveMatchingVtable = [&](std::string_view ztsName) -> uintptr_t {
                    auto cands = img.resolvePrimaryVtable(ztsName, &ctx.exactCache, false);
                    if (cands.empty()) {
                        cands = img.resolvePrimaryVtable(ztsName, &ctx.exactCache, true);
                    }
                    std::vector<uintptr_t> matches;
                    for (auto const& cand : cands) {
                        if (cand.slots.size() <= slotIdx) continue;
                        uintptr_t const slotFn = cand.slots[slotIdx];
                        if (slotFn == out.appPlatformGetFocusStateVa
                            || img.resolveVeneer(slotFn) == out.appPlatformGetFocusStateVa) {
                            matches.push_back(cand.vtable);
                        }
                    }
                    return (matches.size() == 1u) ? matches[0] : 0u;
                };
                out.vtableAppPlatform        = resolveMatchingVtable("11AppPlatform");
                out.vtableAppPlatformAndroid = resolveMatchingVtable("19AppPlatform_android");
                if (out.vtableAppPlatform == 0 && out.vtableAppPlatformAndroid == 0) {
                    out.notes.push_back(
                        "AppPlatform::getFocusState: neither primary vtable matched slot "
                        + std::to_string(out.appPlatformGetFocusStateSlot)
                    );
                }
            } else {
                out.notes.push_back(
                    "AppPlatform::getFocusState: expected 1 candidate, got " + std::to_string(focusCands.size())
                );
            }
        }
    }

    // 4. optionIdEcoMode & Options/OptionRegistry::{setEcoMode,getEcoMode} (full vtable > 256).
    {
        std::set<int32_t> foundEcoIds;
        for (uintptr_t strVa : ecoOptStrs) {
            auto const* pcs = getXrefs(strVa);
            if (!pcs) continue;
            for (uintptr_t xpc : *pcs) {
                auto const [fnStart, fnEnd] = img.funcBounds(xpc);
                if (!img.isText(fnStart) || fnEnd <= fnStart) continue;
                size_t const maxInsns = std::min<size_t>(32u, static_cast<size_t>((fnEnd - xpc) / 4u));
                auto const [ins, cnt] = img.getInsns(xpc, maxInsns);
                if (!ins || cnt == 0u) continue;
                int32_t lastW1 = -1;
                for (size_t i = 0u; i < cnt; ++i) {
                    uint32_t const w = ins[i];
                    if (w == kInsnRet) break;
                    if (auto const mz = decMovzW(w); mz && mz->rd == 1u) {
                        lastW1 = (mz->imm16 >= 0x200u && mz->imm16 < 0x500u) ? static_cast<int32_t>(mz->imm16) : -1;
                    } else if (decMovWWzr(w) == 1u) {
                        lastW1 = -1;
                    }
                    if (auto const br = decBBl(w, xpc + i * 4u); br && br->isBl && lastW1 >= 0) {
                        if (img.funcSize(img.resolveVeneer(br->target)) >= 0x40u) {
                            foundEcoIds.insert(lastW1);
                            break;
                        }
                    }
                }
            }
        }

        if (foundEcoIds.size() != 1u) {
            out.notes.push_back(
                "options.enableEcoMode OptionID: expected 1 id, got " + std::to_string(foundEcoIds.size())
            );
        } else {
            int32_t const          ecoId = *foundEcoIds.begin();
            std::vector<uintptr_t> optSlots = ctx.getSlots("Options");
            if (optSlots.empty()) {
                auto [optName, optCand] = img.resolvePrimaryFromAlternates(
                    {"14OptionRegistry", "18BaseOptionRegistry", "7Options"},
                    &ctx.exactCache
                );
                (void)optName;
                if (optCand) optSlots = std::move(optCand->slots);
            }

            auto hasVcallWithId = [&](uintptr_t fn, size_t maxSize, size_t scanLimit, int32_t minVoff, int32_t maxVoff) {
                auto const [sz, ins, cnt] = img.getFuncInsns(fn, scanLimit);
                if (!ins || sz > maxSize) return false;
                bool hasId    = false;
                bool hasVcall = false;
                for (size_t i = 0u; i < cnt; ++i) {
                    if (auto const mz = decMovzW(ins[i]);
                        mz && mz->rd == 1u && mz->imm16 == static_cast<uint16_t>(ecoId)) {
                        hasId = true;
                    }
                    if (auto const br = decBrBlr(ins[i]); br && br->isBlr) {
                        for (size_t k = i; k > 0u && i - k <= 6u;) {
                            uint32_t const prev = ins[--k];
                            if (prev == kInsnRet || decBrBlr(prev)) break;
                            if (auto const ld = decLdrXUimm(prev); ld && ld->rt == br->rn) {
                                if (ld->off >= minVoff && ld->off <= maxVoff) hasVcall = true;
                                break;
                            }
                        }
                    }
                }
                return hasId && hasVcall;
            };

            struct EcoPair {
                int       setSlot = -1;
                uintptr_t setVa   = 0;
                int       getSlot = -1;
                uintptr_t getVa   = 0;
            };
            std::vector<EcoPair> ecoCands;
            for (size_t idx = 0u; idx + 1u < optSlots.size(); ++idx) {
                uintptr_t const fn0 = img.resolveVeneer(optSlots[idx]);
                uintptr_t const fn1 = img.resolveVeneer(optSlots[idx + 1u]);
                if (!img.isText(fn0) || img.isPltStub(fn0) || !img.isText(fn1) || img.isPltStub(fn1)) continue;
                if (!hasVcallWithId(fn1, 0x60u, 16u, 0x10, 0x10)) continue;
                if (!hasVcallWithId(fn0, 0x120u, 24u, 0x40, 0x200)) continue;
                ecoCands.push_back({static_cast<int>(idx), fn0, static_cast<int>(idx + 1u), fn1});
            }
            if (ecoCands.size() == 1u) {
                out.optionIdEcoMode       = ecoId;
                out.optionsSetEcoModeSlot = ecoCands[0].setSlot;
                out.optionsSetEcoModeVa   = ecoCands[0].setVa;
                out.optionsGetEcoModeSlot = ecoCands[0].getSlot;
                out.optionsGetEcoModeVa   = ecoCands[0].getVa;
            } else {
                out.notes.push_back(
                    "Options::setEcoMode/getEcoMode: expected 1 pair, got " + std::to_string(ecoCands.size())
                );
            }
        }
    }
}

void resolveUiAndOfflineTimeAnchors(ResolveContext& ctx) {
    auto&       img          = ctx.img;
    auto&       out          = ctx.out;
    auto const& lrpSlots     = ctx.getSlots("LevelRendererPlayer");
    auto const& scSlots      = ctx.getSlots("ScreenController");
    auto const& mscSlots     = ctx.getSlots("MinecraftScreenController");
    auto const& smscSlots    = ctx.getSlots("StartMenuScreenController");
    auto const& hscSlots     = ctx.getSlots("HudScreenController");
    auto const& uiSceneSlots = ctx.getSlots("UIScene");
    auto const& msmSlots     = ctx.getSlots("MinecraftScreenModel");
    auto const& vtables      = ctx.vtables;

    // -------------------------------------------------------------------------
    // 8. Native Bedrock JSON UI Anchors (optional)
    // -------------------------------------------------------------------------
    if (!scSlots.empty() && !mscSlots.empty() && !hscSlots.empty()) {
        auto hasSelfVirtualCallAt =
            [&](uintptr_t fn, int32_t expectedVoff, bool& hasAnd0x30, bool& hasBl, bool& hasOrr) {
                hasAnd0x30                  = false;
                hasBl                       = false;
                hasOrr                      = false;
                bool hasSlotCall            = false;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 512u);
                (void)sz;
                if (!insns) return false;
                for (size_t j = 0; j < cnt; ++j) {
                    uint32_t const w = insns[j];
                    if (auto const br = decBrBlr(w); br && br->isBlr) {
                        for (size_t k = j; k > 0 && j - k < 6u;) {
                            auto const prev = insns[--k];
                            if (prev == kInsnRet || decBrBlr(prev)) break;
                            if (auto dl = decLdrXUimm(prev); dl && dl->rt == br->rn) {
                                if (dl->off == expectedVoff) hasSlotCall = true;
                                break;
                            }
                        }
                    }
                    if (auto const br = decBBl(w, fn + j * 4u); br && br->isBl) {
                        hasBl = true;
                    }
                    if (isAndW0x30(w)) hasAnd0x30 = true;
                    if (isOrrWReg(w)) hasOrr = true;
                }
                return hasSlotCall;
            };

        auto hasTailCallTo = [&](uintptr_t fn, uintptr_t baseFn) -> bool {
            if (!img.isText(fn) || img.isPltStub(fn)) return false;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 4096u);
            if (!insns) return false;
            uintptr_t const resolvedBase = img.resolveVeneer(baseFn);
            for (size_t j = 0; j < cnt; ++j) {
                auto const br = decBBl(insns[j], fn + j * 4u);
                if (!br || br->isBl) continue;
                if (br->target >= fn && br->target < fn + sz) continue;
                if (br->target == baseFn || img.resolveVeneer(br->target) == resolvedBase) {
                    return true;
                }
            }
            return false;
        };

        int bind4NoUaddlvSlot  = -1;
        int bind4NoUaddlvCount = 0;

        for (size_t i = 0; i < scSlots.size(); ++i) {
            uintptr_t const fn = scSlots[i];
            if (!img.isText(fn) || img.isPltStub(fn)) continue;
            size_t const  sz   = img.funcSize(fn);
            int32_t const voff = static_cast<int32_t>(i * 8u);

            bool       hasAnd0x30 = false;
            bool       hasBl      = false;
            bool       hasOrr     = false;
            bool const selfCall   = hasSelfVirtualCallAt(fn, voff, hasAnd0x30, hasBl, hasOrr);

            if (out.scHandleEventSlot < 0 && selfCall && hasAnd0x30 && hasBl && i < mscSlots.size()
                && mscSlots[i] == fn) {
                out.scHandleEventSlot = static_cast<int>(i);
                out.scHandleEventVa   = fn;
            }

            if (out.scTickSlot < 0 && selfCall && hasOrr && sz >= 0x40u && sz <= 0xc0u && i < mscSlots.size()
                && mscSlots[i] != fn && i < hscSlots.size() && hscSlots[i] != fn && img.isText(hscSlots[i])) {
                out.scTickSlot = static_cast<int>(i);
                out.hscTickVa  = hscSlots[i];
            }

            if (out.scBind4Slot < 0 && sz >= 0x100u && sz < 0x250u && i < mscSlots.size() && i < hscSlots.size()
                && hasTailCallTo(hscSlots[i], mscSlots[i]) && hasTailCallTo(mscSlots[i], fn)) {
                auto const [bSz, bIns, bCnt] = img.getFuncInsns(fn, 512u);
                (void)bSz;
                bool hasEorW   = false;
                bool hasUaddlv = false;
                for (size_t j = 0; j < bCnt; ++j) {
                    if (isEorWReg(bIns[j])) hasEorW = true;
                    if (isUaddlv(bIns[j])) hasUaddlv = true;
                }
                if (!hasEorW) {
                    if (hasUaddlv) {
                        out.scBind4Slot = static_cast<int>(i);
                        out.scBind4Va   = fn;
                    } else {
                        bind4NoUaddlvSlot = static_cast<int>(i);
                        ++bind4NoUaddlvCount;
                    }
                }
            }
        }

        if (out.scBind4Slot < 0 && bind4NoUaddlvCount == 1 && bind4NoUaddlvSlot >= 0) {
            out.scBind4Slot = bind4NoUaddlvSlot;
            out.scBind4Va   = scSlots[static_cast<size_t>(bind4NoUaddlvSlot)];
        }
    }

    // All primary overrides inherit the slot proven by ScreenController's
    // same-slot child dispatch, OR of tick results and independent HUD override.
    auto resolveScreenTick = [&](auto const& slots, int& slot, uintptr_t& va, char const* name) {
        auto const idx = static_cast<size_t>(out.scTickSlot);
        if (idx >= scSlots.size() || idx >= slots.size() || !ctx.concreteEntry(slots[idx])
            || img.funcSize(slots[idx]) < 0x80u || slots[idx] == scSlots[idx]) {
            ctx.addErr(std::string(name) + "::tick: no verified override");
            return;
        }
        slot = out.scTickSlot;
        va   = slots[idx];
    };
    resolveScreenTick(mscSlots, out.mscTickSlot, out.mscTickVa, "MinecraftScreenController");
    resolveScreenTick(smscSlots, out.smscTickSlot, out.smscTickVa, "StartMenuScreenController");

    if (out.scBind4Slot >= 0 && static_cast<size_t>(out.scBind4Slot) < mscSlots.size()
        && static_cast<size_t>(out.scBind4Slot) < hscSlots.size()) {
        std::unordered_map<uintptr_t, size_t> blCounts;
        auto                                  collectBls = [&](uintptr_t caller) {
            if (!img.isText(caller) || img.isPltStub(caller)) return;
            auto const [sz, insns, cnt] = img.getFuncInsns(caller, 4096u);
            (void)sz;
            if (!insns) return;
            for (size_t j = 0; j < cnt; ++j) {
                auto const br = decBBl(insns[j], caller + j * 4u);
                if (br && br->isBl) {
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    ++blCounts[tgt];
                }
            }
        };
        collectBls(mscSlots[static_cast<size_t>(out.scBind4Slot)]);
        collectBls(hscSlots[static_cast<size_t>(out.scBind4Slot)]);

        // First-person survival HUD anchors:
        // Inside HSC[scBind4Slot], match fnv1a32("#show_survival_ui") == 0x73b32181 via movz+movk+cmp+b.eq,
        // then follow the unique external bl (<= 0x80 bytes) to hscShowSurvivalUiVa.
        {
            constexpr uint32_t kHashShowSurvivalUi = 0x73b32181u;
            constexpr uint16_t kHashLo             = static_cast<uint16_t>(kHashShowSurvivalUi & 0xFFFFu);
            constexpr uint16_t kHashHi             = static_cast<uint16_t>(kHashShowSurvivalUi >> 16);

            auto decMovkW16 = [](uint32_t w) noexcept -> std::optional<MovzImm> {
                if ((w & 0xFFE00000u) == 0x72A00000u) {
                    return MovzImm{
                        static_cast<uint8_t>(w & 0x1Fu),
                        static_cast<uint16_t>((w >> 5) & 0xFFFFu),
                    };
                }
                return std::nullopt;
            };
            auto decCmpWReg = [](uint32_t w, uint8_t reg) noexcept -> bool {
                if ((w & 0xFFE0FC1Fu) != 0x6B00001Fu) return false;
                auto const rn = static_cast<uint8_t>((w >> 5) & 0x1Fu);
                auto const rm = static_cast<uint8_t>((w >> 16) & 0x1Fu);
                return rn == reg || rm == reg;
            };
            auto decBEq = [](uint32_t w, uintptr_t pc) noexcept -> std::optional<uintptr_t> {
                if ((w & 0xFF00001Fu) != 0x54000000u) return std::nullopt;
                int64_t const disp = signExt((w >> 5) & 0x7FFFFu, 19) * 4;
                return static_cast<uintptr_t>(static_cast<int64_t>(pc) + disp);
            };
            auto isCbzW0 = [](uint32_t w) noexcept -> bool { return (w & 0x7F00001Fu) == 0x34000000u; };

            uintptr_t const hscBind4Fn          = img.resolveVeneer(hscSlots[static_cast<size_t>(out.scBind4Slot)]);
            auto const [bindSz, bindIns, bindCnt] = img.getFuncInsns(hscBind4Fn, 8192u);
            if (bindIns && bindCnt > 0u) {
                std::set<uintptr_t> showSurvivalCands;
                std::array<size_t, 32> movzLoAt{};
                movzLoAt.fill(static_cast<size_t>(-1));
                for (size_t j = 0; j < bindCnt; ++j) {
                    uint32_t const w = bindIns[j];
                    if (auto const mz = decMovzW(w); mz && mz->rd < 31u) {
                        movzLoAt[mz->rd] = (mz->imm16 == kHashLo) ? j : static_cast<size_t>(-1);
                        continue;
                    }
                    auto const mk = decMovkW16(w);
                    if (!mk || mk->rd >= 31u) continue;
                    size_t const loIdx = movzLoAt[mk->rd];
                    movzLoAt[mk->rd]   = static_cast<size_t>(-1);
                    if (mk->imm16 != kHashHi || loIdx == static_cast<size_t>(-1) || j - loIdx > 8u) continue;

                    size_t const cmpEnd = std::min<size_t>(bindCnt, j + 7u);
                    for (size_t k = j + 1u; k < cmpEnd; ++k) {
                        if (!decCmpWReg(bindIns[k], mk->rd)) continue;
                        size_t const beqEnd = std::min<size_t>(bindCnt, k + 5u);
                        for (size_t m = k + 1u; m < beqEnd; ++m) {
                            auto const caseTgt = decBEq(bindIns[m], hscBind4Fn + m * 4u);
                            if (!caseTgt) continue;
                            if (*caseTgt < hscBind4Fn || *caseTgt >= hscBind4Fn + bindSz) continue;
                            size_t const caseIdx = (*caseTgt - hscBind4Fn) / 4u;
                            size_t const caseEnd = std::min<size_t>(bindCnt, caseIdx + 24u);
                            std::set<uintptr_t> caseBls;
                            for (size_t n = caseIdx; n < caseEnd; ++n) {
                                uint32_t const cw = bindIns[n];
                                if (cw == kInsnRet) break;
                                auto const br = decBBl(cw, hscBind4Fn + n * 4u);
                                if (!br) continue;
                                if (!br->isBl) break;
                                uintptr_t const tgt = img.resolveVeneer(br->target);
                                if (!img.isText(tgt) || img.isPltStub(tgt)) continue;
                                if (tgt >= hscBind4Fn && tgt < hscBind4Fn + bindSz) continue;
                                size_t const tsz = img.funcSize(tgt);
                                if (tsz > 0u && tsz <= 0x180u) {
                                    caseBls.insert(tgt);
                                }
                            }
                            if (caseBls.size() == 1u) {
                                showSurvivalCands.insert(*caseBls.begin());
                            }
                            break;
                        }
                        break;
                    }
                }
                if (showSurvivalCands.size() == 1u) {
                    out.hscShowSurvivalUiVa = static_cast<uint64_t>(*showSurvivalCands.begin());
                }
            }

            uintptr_t inlinedGameTypeCompVa = 0;
            if (out.hscShowSurvivalUiVa != 0) {
                auto const showFn                  = static_cast<uintptr_t>(out.hscShowSurvivalUiVa);
                auto const [sSz, sIns, sCnt]       = img.getFuncInsns(showFn, 128u);
                (void)sSz;
                if (sIns && sCnt > 0u) {
                    uint32_t            thisMask = 1u; // x0 on entry
                    std::set<int32_t>   creativeOffs;
                    std::set<uintptr_t> specBoolTested;
                    std::set<uintptr_t> gameTypeCompCands;
                    size_t              cbzX0At   = static_cast<size_t>(-1);
                    size_t              addX0_8At = static_cast<size_t>(-1);

                    for (size_t j = 0; j < sCnt; ++j) {
                        uint32_t const  w  = sIns[j];
                        uintptr_t const pc = showFn + j * 4u;
                        if (auto const mv = decMovXReg(w); mv && mv->dst < 29u) {
                            if (mv->src < 29u && (thisMask & (1u << mv->src))) {
                                thisMask |= (1u << mv->dst);
                            } else {
                                thisMask &= ~(1u << mv->dst);
                            }
                        } else if (auto const ld = decLdrbUimm(w)) {
                            if (ld->rn < 29u && (thisMask & (1u << ld->rn)) && ld->off > 0) {
                                creativeOffs.insert(ld->off);
                            }
                            if (ld->rt < 29u) thisMask &= ~(1u << ld->rt);
                        } else if (auto const lx = decLdrXUimm(w); lx && lx->rt < 29u) {
                            thisMask &= ~(1u << lx->rt);
                        }

                        if (auto const cbz = decCbzX(w, pc); cbz && cbz->reg == 0u) {
                            cbzX0At = j;
                        }
                        if (auto const ad = decAddXUimm(w); ad && ad->rd == 0u && ad->rn == 0u && ad->imm == 8) {
                            addX0_8At = j;
                        }
                        if (auto const br = decBBl(w, pc); br && br->isBl) {
                            uintptr_t const tgt = img.resolveVeneer(br->target);
                            if (img.isText(tgt) && !img.isPltStub(tgt)) {
                                bool const afterAdd8 = (addX0_8At != static_cast<size_t>(-1) && j == addX0_8At + 1u);
                                bool const afterCbz  = (cbzX0At != static_cast<size_t>(-1) && j > cbzX0At
                                                        && j - cbzX0At <= 4u);
                                bool       boolTest  = false;
                                size_t const tEnd    = std::min<size_t>(sCnt, j + 5u);
                                for (size_t k = j + 1u; k < tEnd; ++k) {
                                    uint32_t const tw = sIns[k];
                                    if (auto const eo = isEorWImm1(tw); eo && eo->src == 0u) {
                                        boolTest = true;
                                        break;
                                    }
                                    if (auto const tb = decTbzBit0W(tw, showFn + k * 4u, false); tb && tb->reg == 0u) {
                                        boolTest = true;
                                        break;
                                    }
                                    if (auto const tbn = decTbzBit0W(tw, showFn + k * 4u, true); tbn && tbn->reg == 0u) {
                                        boolTest = true;
                                        break;
                                    }
                                    if (isCbzW0(tw)) {
                                        boolTest = true;
                                        break;
                                    }
                                }
                                if (afterAdd8 && afterCbz && !boolTest) {
                                    gameTypeCompCands.insert(tgt);
                                } else if (afterCbz && !afterAdd8 && boolTest) {
                                    specBoolTested.insert(tgt);
                                }
                            }
                            thisMask &= ~((1u << 19u) - 1u); // clear caller-saved x0..x18
                            cbzX0At   = static_cast<size_t>(-1);
                            addX0_8At = static_cast<size_t>(-1);
                        }
                    }

                    if (creativeOffs.size() == 1u) {
                        out.hscIsCreativeOff = *creativeOffs.begin();
                    }
                    if (specBoolTested.size() == 1u) {
                        out.actorIsSpectatorVa = static_cast<uint64_t>(*specBoolTested.begin());
                    } else if (gameTypeCompCands.size() == 1u) {
                        inlinedGameTypeCompVa = *gameTypeCompCands.begin();
                    }
                }
            }

            if (out.hscTickVa != 0
                && (out.actorIsSpectatorVa != 0 || inlinedGameTypeCompVa != 0 || out.hscIsCreativeOff >= 0)) {
                uintptr_t const specFn = img.resolveVeneer(static_cast<uintptr_t>(out.actorIsSpectatorVa));
                uintptr_t const gtFn   = img.resolveVeneer(inlinedGameTypeCompVa);
                std::unordered_map<uintptr_t, bool> callsSpecCache;
                auto callsActorIsSpectator = [&](uintptr_t rawFn) -> bool {
                    uintptr_t const fn = img.resolveVeneer(rawFn);
                    if (specFn != 0 && fn == specFn) return true;
                    if (!img.isText(fn) || img.isPltStub(fn)) return false;
                    if (auto const it = callsSpecCache.find(fn); it != callsSpecCache.end()) return it->second;
                    bool         found = false;
                    size_t const fsz   = img.funcSize(fn);
                    if (specFn != 0 && fsz > 0u && fsz <= 0x100u) {
                        auto const [hSz, hIns, hCnt] = img.getFuncInsns(fn, 64u);
                        (void)hSz;
                        if (hIns) {
                            for (size_t k = 0; k < hCnt; ++k) {
                                auto const br = decBBl(hIns[k], fn + k * 4u);
                                if (!br) continue;
                                if (!br->isBl && br->target >= fn && br->target < fn + fsz) continue;
                                if (img.resolveVeneer(br->target) == specFn) {
                                    found = true;
                                    break;
                                }
                            }
                        }
                    }
                    callsSpecCache.emplace(fn, found);
                    return found;
                };
                auto isStandaloneSpectatorFn = [&](uintptr_t rawFn) -> uintptr_t {
                    uintptr_t const fn = img.resolveVeneer(rawFn);
                    if (!img.isText(fn) || img.isPltStub(fn)) return 0;
                    size_t const fsz = img.funcSize(fn);
                    if (fsz == 0u || fsz > 0x180u) return 0;
                    auto const [sSz, sIns, sCnt] = img.getFuncInsns(fn, 128u);
                    (void)sSz;
                    if (!sIns) return 0;
                    bool hasCmp5 = false;
                    bool hasCmp6 = false;
                    for (size_t k = 0; k < sCnt; ++k) {
                        if (decCmpWImm(sIns[k], 5u)) hasCmp5 = true;
                        if (decCmpWImm(sIns[k], 6u)) hasCmp6 = true;
                    }
                    return (hasCmp5 && hasCmp6) ? fn : 0;
                };

                uintptr_t const tickFn            = img.resolveVeneer(out.hscTickVa);
                auto const [tSz, tIns, tCnt]      = img.getFuncInsns(tickFn, 8192u);
                (void)tSz;
                if (tIns && tCnt > 0u) {
                    uint8_t thisReg = 0u;
                    size_t const proEnd = std::min<size_t>(tCnt, 32u);
                    for (size_t j = 0; j < proEnd; ++j) {
                        if (auto const mv = decMovXReg(tIns[j]); mv && mv->src == 0u && mv->dst >= 19u && mv->dst <= 28u) {
                            thisReg = mv->dst;
                            break;
                        }
                    }
                    if (thisReg != 0u) {
                        std::set<int32_t> strbOffs;
                        std::set<int32_t> specFieldCands;
                        for (size_t j = 0; j < tCnt; ++j) {
                            if (auto const st = decStrbUimm(tIns[j]); st && st->rn == thisReg && st->off > 0) {
                                strbOffs.insert(st->off);
                            }
                        }
                        if (specFn == 0 && out.hscIsCreativeOff >= 0) {
                            // 26.2x-26.3x: hscTick checks hscIsSpectatorOff right after storing hscIsCreativeOff,
                            // calling a NonOwnerPointer helper that tail-calls standalone actorIsSpectator.
                            std::set<uintptr_t> helperSpecCands;
                            std::set<int32_t>   helperOffCands;
                            for (size_t j = 0; j < tCnt; ++j) {
                                auto const st = decStrbUimm(tIns[j]);
                                if (!st || st->rn != thisReg || st->off != out.hscIsCreativeOff) continue;
                                size_t const ldEnd = std::min<size_t>(tCnt, j + 6u);
                                for (size_t k = j + 1u; k < ldEnd; ++k) {
                                    auto const ld = decLdrbUimm(tIns[k]);
                                    if (!ld || ld->rn != thisReg || ld->off <= 0 || ld->off == out.hscIsCreativeOff
                                        || strbOffs.count(ld->off) == 0u) {
                                        continue;
                                    }
                                    size_t const blEnd = std::min<size_t>(tCnt, k + 5u);
                                    for (size_t m = k + 1u; m < blEnd; ++m) {
                                        auto const br = decBBl(tIns[m], tickFn + m * 4u);
                                        if (!br || !br->isBl) continue;
                                        uintptr_t const hfn = img.resolveVeneer(br->target);
                                        size_t const    hfs = img.funcSize(hfn);
                                        if (!img.isText(hfn) || img.isPltStub(hfn) || hfs == 0u || hfs > 0x100u) break;
                                        auto const [hSz, hIns, hCnt] = img.getFuncInsns(hfn, 64u);
                                        (void)hSz;
                                        if (!hIns) break;
                                        for (size_t n = 0; n < hCnt; ++n) {
                                            auto const hbr = decBBl(hIns[n], hfn + n * 4u);
                                            if (!hbr || hbr->isBl) continue;
                                            if (hbr->target >= hfn && hbr->target < hfn + hfs) continue;
                                            if (auto const sfn = isStandaloneSpectatorFn(hbr->target); sfn != 0) {
                                                helperSpecCands.insert(sfn);
                                                helperOffCands.insert(ld->off);
                                                break;
                                            }
                                        }
                                        break;
                                    }
                                    break;
                                }
                            }
                            if (helperSpecCands.size() == 1u && helperOffCands.size() == 1u) {
                                out.actorIsSpectatorVa = static_cast<uint64_t>(*helperSpecCands.begin());
                                out.hscIsSpectatorOff  = *helperOffCands.begin();
                            }
                        }
                        if (out.hscIsSpectatorOff < 0) {
                            for (size_t j = 0; j < tCnt; ++j) {
                                auto const br = decBBl(tIns[j], tickFn + j * 4u);
                                if (!br || !br->isBl) continue;
                                if (specFn != 0 && callsActorIsSpectator(br->target)) {
                                    size_t const backStart = (j >= 4u) ? (j - 4u) : 0u;
                                    for (size_t k = j; k > backStart;) {
                                        auto const ld = decLdrbUimm(tIns[--k]);
                                        if (ld && ld->rn == thisReg && ld->off > 0 && ld->off != out.hscIsCreativeOff
                                            && strbOffs.count(ld->off) != 0u) {
                                            specFieldCands.insert(ld->off);
                                            break;
                                        }
                                    }
                                } else if (specFn == 0 && gtFn != 0 && img.resolveVeneer(br->target) == gtFn) {
                                    // Inlined actorIsSpectator (26.1x): check cmp w_, #6 after bl getGameTypeComp
                                    bool         hasCmp6 = false;
                                    size_t const fwdEnd  = std::min<size_t>(tCnt, j + 16u);
                                    for (size_t k = j + 1u; k < fwdEnd; ++k) {
                                        if (decCmpWImm(tIns[k], 6u)) {
                                            hasCmp6 = true;
                                            break;
                                        }
                                    }
                                    if (!hasCmp6) continue;
                                    size_t const backStart = (j >= 12u) ? (j - 12u) : 0u;
                                    for (size_t k = j; k > backStart;) {
                                        auto const ld = decLdrbUimm(tIns[--k]);
                                        if (ld && ld->rn == thisReg && ld->off > 0 && ld->off != out.hscIsCreativeOff
                                            && strbOffs.count(ld->off) != 0u) {
                                            specFieldCands.insert(ld->off);
                                            break;
                                        }
                                    }
                                }
                            }
                            if (specFieldCands.size() == 1u) {
                                out.hscIsSpectatorOff = *specFieldCands.begin();
                            }
                        }
                    }
                }
            }
        }

#ifndef PLAYBACK_OFFLINE_ELF_LOADER
        uintptr_t const isBoolVa   = img.jsonIsBoolVa;
        uintptr_t const ctorBoolVa = img.jsonCtorBoolVa;
        uintptr_t const isStrVa    = img.jsonIsStringVa;
        uintptr_t const asStrVa    = img.jsonAsStringVa;
#else
        auto resolveJsonSym = [&](char const* name) -> uintptr_t {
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
        };

        uintptr_t const isBoolVa   = resolveJsonSym("_ZNK4Json5Value6isBoolEv");
        uintptr_t const ctorBoolVa = resolveJsonSym("_ZN4Json5ValueC1Eb");
        uintptr_t const isStrVa    = resolveJsonSym("_ZNK4Json5Value8isStringEv");
        uintptr_t const asStrVa    = resolveJsonSym(
            "_ZNK4Json5Value8asStringERKNSt6__ndk112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE"
        );
#endif

        size_t bestBoolCount = 0;
        size_t bestStrCount  = 0;

        for (auto const& [fn, callCount] : blCounts) {
            if (!img.isText(fn) || img.isPltStub(fn)) continue;
            size_t const fnSz = img.funcSize(fn);
            if (fnSz < 0x80u || fnSz > 0x350u) continue;

            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 512u);
            (void)sz;
            if (!insns) continue;

            bool hasChangeVersionTouch = false;
            bool hasAdd8               = false;
            for (size_t j = 0; j < cnt; ++j) {
                uint32_t const w = insns[j];
                if (auto const dl = decLdrWUimm(w); dl && dl->rn != 31u && dl->off == 0x18) {
                    hasChangeVersionTouch = true;
                }
                if (auto const ds = decStrWUimm(w); ds && ds->rn != 31u && ds->off == 0x18) {
                    hasChangeVersionTouch = true;
                }
                if (auto const da = decAddXUimm(w); da && da->rn != 31u && da->rd != 31u && da->imm == 8) {
                    hasAdd8 = true;
                }
            }
            if (!hasChangeVersionTouch || !hasAdd8) continue;

            bool callsIsBool   = false;
            bool callsCtorBool = false;
            bool callsIsStr    = false;
            bool callsAsStr    = false;

            for (size_t j = 0; j < cnt; ++j) {
                auto const br = decBBl(insns[j], fn + j * 4u);
                if (!br) continue;
                if (!br->isBl && br->target >= fn && br->target < fn + fnSz) continue;
                uintptr_t const resolved = img.resolveCallTarget(br->target);
                if (isBoolVa != 0 && resolved == isBoolVa) callsIsBool = true;
                if (ctorBoolVa != 0 && resolved == ctorBoolVa) callsCtorBool = true;
                if (isStrVa != 0 && resolved == isStrVa) callsIsStr = true;
                if (asStrVa != 0 && resolved == asStrVa) callsAsStr = true;
            }

            if (callsIsBool && callsCtorBool && callCount > bestBoolCount) {
                bestBoolCount              = callCount;
                out.uiPropertyBagSetBoolVa = fn;
            }
            if (callsIsStr && callsAsStr && callCount >= 3u && callCount > bestStrCount) {
                bestStrCount                 = callCount;
                out.uiPropertyBagSetStringVa = fn;
            }
        }
    }

    if (msmSlots.size() >= 8u) {
        for (size_t i = 4u; i + 3u < msmSlots.size(); ++i) {
            uintptr_t const fn = msmSlots[i];
            if (!img.isText(fn) || img.isPltStub(fn) || img.funcSize(fn) < 0x200u) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 24u);
            (void)sz;
            if (!insns) continue;
            bool hasTbzW2 = false;
            for (size_t j = 0; j < cnt; ++j) {
                if (isTbzW2Bit0(insns[j])) {
                    hasTbzW2 = true;
                    break;
                }
            }
            if (!hasTbzW2) continue;

            bool threeShortGetters = true;
            for (size_t k = 1u; k <= 3u; ++k) {
                uintptr_t const gfn = msmSlots[i + k];
                size_t const    gsz = img.funcSize(gfn);
                if (!img.isText(gfn) || img.isPltStub(gfn) || gsz == 0u || gsz > 0x18u) {
                    threeShortGetters = false;
                    break;
                }
                auto const [gins, gcnt] = img.getInsns(gfn, 1u);
                if (gcnt != 1u || gins[0] != 0xF9401000u) {
                    threeShortGetters = false;
                    break;
                }
            }
            if (threeShortGetters) {
                out.msmLeaveScreenSlot = static_cast<int>(i);
                out.msmLeaveScreenVa   = fn;
                break;
            }
        }
    }

    // HUD name-tag: ActorRenderDispatcher::extractRenderTextObjects (optional).
    // Scan LevelRendererPlayer primary vtable slots for a `bl` preceded within 16 instructions by
    // `add x8, sp, #imm` (sret) and at least 6 single-precision `fmov sD, sN` register moves.
    if (!lrpSlots.empty()) {
        std::set<uintptr_t> hits;
        for (uintptr_t fn : lrpSlots) {
            if (!img.isText(fn) || img.isPltStub(fn)) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 4096u);
            (void)sz;
            if (!insns) continue;
            size_t pos = 0u;
            while (pos < cnt) {
                auto const idx = arm64decode::extractRenderTextObjectsCallIndex(insns, cnt, pos);
                if (!idx) break;
                if (auto const br = decBBl(insns[*idx], fn + (*idx) * 4u); br && br->isBl) {
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (img.isText(tgt) && !img.isPltStub(tgt)) {
                        hits.insert(tgt);
                    }
                }
                pos = *idx + 1u;
            }
        }
        if (hits.size() == 1u) {
            out.ardExtractRenderTextObjectsVa = *hits.begin();
        } else if (hits.empty()) {
            out.notes.push_back("ActorRenderDispatcher::extractRenderTextObjects not found");
        } else {
            out.notes.push_back("ActorRenderDispatcher::extractRenderTextObjects ambiguous");
        }
    }

    // Container keep-open: ContainerScreenController::_isStillValid slot + RTTI subclass VAs (optional).
    {
        auto const& cscSlots = ctx.getSlots("ContainerScreenController");
        if (out.scTickSlot >= 0 && !cscSlots.empty()) {
            size_t const tickIdx = static_cast<size_t>(out.scTickSlot);
            if (tickIdx < mscSlots.size()) {
                uintptr_t const mscTickFn = mscSlots[tickIdx];
                if (img.isText(mscTickFn) && !img.isPltStub(mscTickFn)) {
                    auto const [sz, insns, cnt] = img.getFuncInsns(mscTickFn, 1024u);
                    (void)sz;
                    if (auto const slot = arm64decode::firstSelfVirtualCallSlot(insns, cnt, 0u, cscSlots.size())) {
                        out.containerIsStillValidSlot = *slot;
                    }
                }
            }
            if (out.containerIsStillValidSlot < 0 && tickIdx < cscSlots.size()) {
                uintptr_t const cscTickFn = cscSlots[tickIdx];
                if (img.isText(cscTickFn) && !img.isPltStub(cscTickFn)) {
                    uintptr_t const mscTickResolved =
                        (tickIdx < mscSlots.size()) ? img.resolveVeneer(mscSlots[tickIdx]) : 0u;
                    uintptr_t const scTickResolved =
                        (tickIdx < scSlots.size()) ? img.resolveVeneer(scSlots[tickIdx]) : 0u;
                    auto const [sz, insns, cnt] = img.getFuncInsns(cscTickFn, 1024u);
                    (void)sz;
                    for (size_t j = 0u; insns && j < cnt; ++j) {
                        auto const br = decBBl(insns[j], cscTickFn + j * 4u);
                        if (!br || !br->isBl) continue;
                        uintptr_t const tgt = img.resolveVeneer(br->target);
                        if ((mscTickResolved != 0u && tgt == mscTickResolved)
                            || (scTickResolved != 0u && tgt == scTickResolved)) {
                            if (auto const slot =
                                    arm64decode::firstSelfVirtualCallSlot(insns, cnt, j + 1u, cscSlots.size())) {
                                out.containerIsStillValidSlot = *slot;
                            }
                            break;
                        }
                    }
                }
            }
            if (out.containerIsStillValidSlot < 0) {
                out.notes.push_back("ContainerScreenController::_isStillValid slot not found");
            }
        }

        if (out.containerIsStillValidSlot >= 0) {
            auto const cscIt = vtables.find("ContainerScreenController");
            if (cscIt != vtables.end() && cscIt->second.zti != 0u) {
                auto isPlausibleTiVptr = [&](uintptr_t vptr) noexcept {
                    return vptr != 0u && !img.isText(vptr) && !img.isRodata(vptr);
                };
                auto isValidZtsPtr = [&](uintptr_t ptr) noexcept {
                    if (!img.isRodata(ptr) || !img.isReadableAddr(ptr, 2u)) return false;
                    char const c = *reinterpret_cast<char const*>(ptr);
                    return (c >= '1' && c <= '9') || c == 'N';
                };

                size_t const           targetSlot = static_cast<size_t>(out.containerIsStillValidSlot);
                std::vector<uintptr_t> queue{cscIt->second.zti};
                std::set<uintptr_t>    visitedTi{cscIt->second.zti};
                std::set<uintptr_t>    uniqueVas;

                for (size_t qIdx = 0u; qIdx < queue.size(); ++qIdx) {
                    uintptr_t const curTi = queue[qIdx];
                    for (uintptr_t ref : img.findRelroRefs(curTi)) {
                        // Primary vtable for curTi: [offset_to_top == 0, curTi, slot0, ...]
                        if (ref >= img.relroRange.start + 8u && ref + 16u <= img.relroRange.end) {
                            int64_t const   offToTop = img.readRelroI64(ref - 8u);
                            uintptr_t const firstFn  = mc::stripTag(img.readRelroU64(ref + 8u));
                            if (offToTop == 0 && img.isVtableSlotStrict(firstFn)) {
                                uintptr_t const vtVa = ref + 8u;
                                if (vtVa + (targetSlot + 1u) * 8u <= img.relroRange.end) {
                                    bool validVt = true;
                                    for (size_t s = 0u; s <= targetSlot; ++s) {
                                        uintptr_t const slotFn = mc::stripTag(img.readRelroU64(vtVa + s * 8u));
                                        if (!img.isVtableSlotStrict(slotFn)) {
                                            validVt = false;
                                            break;
                                        }
                                    }
                                    if (validVt) {
                                        uintptr_t const fn = mc::stripTag(img.readRelroU64(vtVa + targetSlot * 8u));
                                        if (img.isText(fn) && !img.isPltStub(fn)) {
                                            uniqueVas.insert(fn);
                                        }
                                    }
                                }
                            }
                        }

                        // Derived __si_class_type_info: [vptr, name, base_type == curTi]
                        if (ref >= img.relroRange.start + 0x10u && ref + 8u <= img.relroRange.end) {
                            uintptr_t const ti      = ref - 0x10u;
                            uintptr_t const vptr    = mc::stripTag(img.readRelroU64(ti));
                            uintptr_t const namePtr = mc::stripTag(img.readRelroU64(ti + 8u));
                            if (isPlausibleTiVptr(vptr) && isValidZtsPtr(namePtr) && visitedTi.insert(ti).second) {
                                queue.push_back(ti);
                            }
                        }

                        // Derived __vmi_class_type_info: [vptr, name, flags, base_count, base_info[k].base_type ==
                        // curTi]
                        for (uint32_t k = 0u; k < 16u; ++k) {
                            size_t const off = 0x18u + static_cast<size_t>(k) * 0x10u;
                            if (ref < img.relroRange.start + off) break;
                            uintptr_t const ti = ref - off;
                            if (ti + 0x18u > img.relroRange.end) continue;
                            uint32_t const flags     = img.readRelroU32(ti + 0x10u);
                            uint32_t const baseCount = img.readRelroU32(ti + 0x14u);
                            if (flags > 0x3u || baseCount <= k || baseCount > 16u) continue;
                            if (ti + 0x18u + static_cast<size_t>(baseCount) * 0x10u > img.relroRange.end) continue;
                            uintptr_t const vptr    = mc::stripTag(img.readRelroU64(ti));
                            uintptr_t const namePtr = mc::stripTag(img.readRelroU64(ti + 8u));
                            if (!isPlausibleTiVptr(vptr) || !isValidZtsPtr(namePtr)) continue;
                            bool basesValid = true;
                            for (uint32_t b = 0u; b < baseCount; ++b) {
                                uintptr_t const bTi =
                                    mc::stripTag(img.readRelroU64(ti + 0x18u + static_cast<size_t>(b) * 0x10u));
                                if (bTi < img.relroRange.start || bTi + 0x10u > img.relroRange.end) {
                                    basesValid = false;
                                    break;
                                }
                            }
                            if (basesValid && visitedTi.insert(ti).second) {
                                queue.push_back(ti);
                            }
                        }
                    }
                }

                out.containerIsStillValidVas.assign(uniqueVas.begin(), uniqueVas.end());
                if (out.containerIsStillValidVas.empty()) {
                    out.notes.push_back("ContainerScreenController::_isStillValid VAs not found");
                }
            }
        }
    }

    // F) ScreenView::render & ParticleSystemEngine time anchors (optional; misses are notes).
    {
        out.steadyClockNowPltVa = img.findPltStubBySymbol("_ZNSt6__ndk16chrono12steady_clock3nowEv");
        if (out.steadyClockNowPltVa == 0) {
            out.notes.push_back("steady_clock::now PLT stub not found");
        }

        auto callsSteadyClockNow = [&](uintptr_t target) noexcept -> bool {
            if (out.steadyClockNowPltVa == 0 || !img.isText(target)) return false;
            if (target == out.steadyClockNowPltVa) return true;
            auto const [ins, cnt] = img.getInsns(target, 1u);
            if (cnt != 1u) return false;
            auto const hop = decBBl(ins[0], target);
            return hop.has_value() && !hop->isBl && hop->target == out.steadyClockNowPltVa;
        };

        // F1) UIScene::render -> ScreenView::render + ScreenView current-time offset.
        if (out.steadyClockNowPltVa != 0 && !uiSceneSlots.empty()) {
            struct ScreenViewRenderCand {
                int       slot = -1;
                uintptr_t va   = 0;
                int32_t   off  = -1;
            };
            std::vector<ScreenViewRenderCand> cands;
            for (size_t idx = 0; idx < uiSceneSlots.size(); ++idx) {
                uintptr_t const fn = uiSceneSlots[idx];
                if (!img.isText(fn) || img.isPltStub(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 512u);
                (void)sz;
                if (!insns || cnt < 3u) continue;
                bool matchedSlot = false;
                for (size_t i = 0; i < cnt && !matchedSlot; ++i) {
                    auto const ld0 = arm64decode::ldrX(insns[i]);
                    if (!ld0 || ld0->rt != 0u || ld0->rn == 31u || ld0->off <= 0) continue;
                    size_t const addEnd = std::min(cnt, i + 4u);
                    for (size_t j = i + 1u; j < addEnd && !matchedSlot; ++j) {
                        if (!arm64decode::isAddX1SpImm(insns[j])) continue;
                        size_t const blEnd = std::min(cnt, j + 4u);
                        for (size_t k = j + 1u; k < blEnd && !matchedSlot; ++k) {
                            auto const br = decBBl(insns[k], fn + k * 4u);
                            if (!br || !br->isBl || !img.isText(br->target)) continue;
                            uintptr_t const target = img.resolveVeneer(br->target);
                            if (!img.isText(target) || img.isPltStub(target)) continue;
                            auto const [tSz, tInsns, tCnt] = img.getFuncInsns(target, 4096u);
                            (void)tSz;
                            if (!tInsns || tCnt < 4u) continue;
                            for (size_t m = 2u; m < tCnt; ++m) {
                                auto const tBr = decBBl(tInsns[m], target + m * 4u);
                                if (!tBr || !tBr->isBl || !callsSteadyClockNow(tBr->target)) continue;
                                if (auto const off = arm64decode::screenViewCurrentTimeOffset(tInsns, tCnt, m)) {
                                    cands.push_back({static_cast<int>(idx), target, *off});
                                    matchedSlot = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            if (cands.size() == 1u) {
                out.uiSceneRenderSlot        = cands[0].slot;
                out.screenViewRenderVa       = cands[0].va;
                out.screenViewCurrentTimeOff = cands[0].off;
            } else {
                out.notes.push_back(
                    "UIScene::render / ScreenView::render: expected 1 candidate, got " + std::to_string(cands.size())
                );
            }
        }

        // F2) ParticleSystemEngine::tick mInitialized & mLastTickTime offsets.
        if (out.steadyClockNowPltVa != 0 && out.particleEngineTickVa != 0) {
            auto const [sz, insns, cnt] = img.getFuncInsns(out.particleEngineTickVa, 512u);
            (void)sz;
            bool resolved = false;
            if (insns && cnt > 0u) {
                for (size_t i = 0; i < cnt; ++i) {
                    auto const br = decBBl(insns[i], out.particleEngineTickVa + i * 4u);
                    if (!br || !br->isBl || !callsSteadyClockNow(br->target)) continue;
                    if (auto const offs = arm64decode::particleEngineTimeOffsets(insns, cnt, i)) {
                        out.particleEngineInitializedOff  = offs->initializedOff;
                        out.particleEngineLastTickTimeOff = offs->lastTickTimeOff;
                        resolved                          = true;
                        break;
                    }
                }
            }
            if (!resolved) {
                out.notes.push_back("ParticleSystemEngine::tick time offsets not found");
            }
        }
    }

    resolveIdlePauseFocusEcoAnchors(img, out, ctx);
}

void resolveFmodAnchors(ResolveContext& ctx) {
    auto&       img      = ctx.img;
    auto&       out      = ctx.out;
    auto const& ssfSlots = ctx.getSlots("SoundSystemFMOD");

    out.fmodChannelSet3DAttributesPltVa =
        img.findPltStubBySymbol("_ZN4FMOD14ChannelControl15set3DAttributesEPK11FMOD_VECTORS3_");
    out.fmodSoundSet3DMinMaxDistancePltVa = img.findPltStubBySymbol("_ZN4FMOD5Sound19set3DMinMaxDistanceEff");
    if (!out.fmodChannelSet3DAttributesPltVa) {
        out.notes.push_back("FMOD::ChannelControl::set3DAttributes PLT stub not found");
    }
    if (!out.fmodSoundSet3DMinMaxDistancePltVa) {
        out.notes.push_back("FMOD::Sound::set3DMinMaxDistance PLT stub not found");
    }

    // H3) SoundSystemFMOD NRT anchors: FMOD::System::update thunk, SoundSystemFMOD::update +
    // mEnabled, and stream-pause busy-wait slot.
    if (!ssfSlots.empty()) {
        uintptr_t const fmodUpdatePlt      = img.findPltStubBySymbol("_ZN4FMOD6System6updateEv");
        uintptr_t const fmodGetPositionPlt = img.findPltStubBySymbol("_ZN4FMOD7Channel11getPositionEPjj");

        auto branchesToPlt = [&](uintptr_t target, uintptr_t pltVa) noexcept -> bool {
            if (pltVa == 0 || !img.isText(target)) return false;
            if (target == pltVa) return true;
            auto const [ins, cnt] = img.getInsns(target, 1u);
            if (cnt != 1u) return false;
            auto const hop = decBBl(ins[0], target);
            return hop.has_value() && !hop->isBl && hop->target == pltVa;
        };

        auto systemImport = [&](std::string_view name) {
            return img.findPltStubBySymbol(
                "_ZN4FMOD6System" + std::to_string(name.size()) + std::string(name) + "E",
                true
            );
        };
        std::array const outputImports{
            systemImport("getNumDrivers"),
            systemImport("getDriverInfo"),
            systemImport("setDriver"),
            systemImport("setOutput")
        };
        std::array const mixerImports{systemImport("mixerSuspend"), systemImport("mixerResume")};
        uintptr_t const  createSound = systemImport("createSound");

        // The mode may be spilled for the optional raw-format callback, then reloaded into w2.
        auto passesOpenMemory = [](uint32_t const* ins, size_t call) {
            uint32_t reg = 2;
            for (size_t i = call; i-- > 0 && call - i <= 96u;) {
                uint32_t const w = ins[i];
                if ((w & 31u) != reg) continue;
                // Only the last write to the low halfword determines FMOD_OPENMEMORY.
                if ((w & 0xFFC00000u) == 0x72800000u && (w & 0x00200000u)) continue; // MOVK LSL #16
                if ((w & 0xFFE00000u) == 0x72800000u || (w & 0xFFC00000u) == 0x52800000u)
                    return !(w & 0x00200000u) && ((w >> 5u) & 0x800u) != 0;
                if (auto const mov = decMovWReg(w)) {
                    reg = mov->src;
                    if (reg == 31u) return false;
                    continue;
                }
                if ((w & 0xFFE00C00u) != 0xB8400000u && (w & 0xFFC00000u) != 0xB9400000u) continue;
                // LDUR/LDR: match STUR/STR with the same base and displacement.
                uint32_t const store = (w & ~0x1Fu) ^ 0x00400000u;
                reg = 31u;
                while (i > 0 && call - i < 96u) {
                    if ((ins[--i] & ~0x1Fu) == store) {
                        reg = ins[i] & 0x1Fu;
                        break;
                    }
                }
                if (reg == 31u) return false;
            }
            return false;
        };
        auto callsMemoryCreator = [&](uintptr_t helper) {
            auto const [sz, ins, count] = img.getFuncInsns(helper, 1024u);
            (void)sz;
            for (size_t i = 0; ins && i < count; ++i) {
                auto const br = decBBl(ins[i], helper + i * 4u);
                if (!br) continue;
                if (branchesToPlt(br->target, createSound) && passesOpenMemory(ins, i)) return true;
                if (!br->isBl) continue;
                uintptr_t const creator = img.resolveVeneer(br->target);
                if (!img.isText(creator) || img.isPltStub(creator)) continue;
                auto const [bytes, body, n] = img.getFuncInsns(creator, 1024u);
                (void)bytes;
                for (size_t j = 0; body && j < n; ++j) {
                    auto const call = decBBl(body[j], creator + j * 4u);
                    if (call && branchesToPlt(call->target, createSound) && passesOpenMemory(body, j)) return true;
                }
            }
            return false;
        };

        // SoundSystemFMOD::playAt either implements the 8-float/stack-arg body directly (older builds:
        // >= 3 stp dA, dB, [sp, #off] and >= 7 fmov sD, sN in the prologue) or is a small stack-forwarding
        // wrapper (newer builds: loads caller stack args via [x29, #off], passes 0x80, and calls _playAtImpl).
        auto isPlayAtBody = [&](uintptr_t fn) -> bool {
            fn = img.resolveVeneer(fn);
            if (!img.isText(fn) || img.isPltStub(fn)) return false;
            auto const [sz, ins, count] = img.getFuncInsns(fn, 48u);
            if (!ins || sz < 0x300u) return false;
            int stpD = 0, fmovS = 0;
            for (size_t i = 0; i < count && i < 36u; ++i) {
                uint32_t const w = ins[i];
                if ((w & 0xFFC00000u) == 0x6D000000u) ++stpD; // stp dA, dB, [sp, #off]
                if ((w & 0xFFFFFC00u) == 0x1E204000u) ++fmovS; // fmov sD, sN
            }
            return stpD >= 3 && fmovS >= 7;
        };
        auto isPlayAtSlot = [&](uintptr_t fn) -> bool {
            fn = img.resolveVeneer(fn);
            if (!img.isText(fn) || img.isPltStub(fn)) return false;
            if (isPlayAtBody(fn)) return true;
            auto const [sz, ins, count] = img.getFuncInsns(fn, 32u);
            if (!ins || sz > 0x60u) return false;
            bool readsFrameStack = false;
            bool has0x80 = false;
            for (size_t i = 0; i < count; ++i) {
                uint32_t const w = ins[i];
                if (w == kInsnRet || decBrBlr(w)) break;
                if (auto const ldp = decLdpXSigned(w); ldp && ldp->rn == 29u && ldp->off > 0) {
                    readsFrameStack = true;
                }
                if (auto const mv = decMovzW(w); mv && mv->imm16 == 0x80u) has0x80 = true;
                auto const br = decBBl(w, fn + i * 4u);
                if (!br) continue;
                if (readsFrameStack && has0x80 && isPlayAtBody(br->target)) return true;
                break;
            }
            return false;
        };

        using Candidates = std::vector<std::pair<int, uintptr_t>>;
        Candidates outputCands, enableCands, memoryCands, playAtCands;
        for (size_t idx = 0u; idx < ssfSlots.size(); ++idx) {
            uintptr_t const fn = img.resolveVeneer(ssfSlots[idx]);
            if (!img.isText(fn) || img.isPltStub(fn)) continue;
            if (isPlayAtSlot(fn)) playAtCands.emplace_back(static_cast<int>(idx), fn);
        }
        for (size_t idx = 0; idx < ssfSlots.size(); ++idx) {
            uintptr_t const fn = img.resolveVeneer(ssfSlots[idx]);
            if (!img.isText(fn) || img.isPltStub(fn)) continue;
            auto const [sz, ins, count] = img.getFuncInsns(fn, 2048u);
            (void)sz;
            std::array<bool, outputImports.size()> output{};
            std::array<bool, mixerImports.size()>  mixer{};
            bool checksData = false, zeroOnStack = false, stackArg = false, nullArg = false;
            bool rawFormat = false, firstCall = true;
            for (size_t i = 0; ins && i < count; ++i) {
                uint32_t const w = ins[i];
                if ((w & 0xFF00001Fu) == 0xB4000002u) checksData = true; // cbz x2
                // Raw loaders save the incoming channel count (w4) and sound format (w6).
                if ((w & 0xFFFFFFE0u) == 0x2A0403E0u || (w & 0xFFC003FFu) == 0xB90003E6u) rawFormat = true;
                if (auto const st = decStrXUimm(w); st && st->rn == 31u && st->rt == 31u) zeroOnStack = true;
                if (w == 0xAA1F03E4u) nullArg = true; // mov x4, xzr
                if (auto const add = decAddXUimm(w); add && add->rd == 4u) {
                    nullArg  = false;
                    stackArg = add->rn == 31u;
                }
                auto const br = decBBl(w, fn + i * 4u);
                if (!br) continue;
                for (size_t k = 0; k < output.size(); ++k)
                    output[k] = output[k] || branchesToPlt(br->target, outputImports[k]);
                for (size_t k = 0; k < mixer.size(); ++k)
                    mixer[k] = mixer[k] || branchesToPlt(br->target, mixerImports[k]);
                if (!firstCall || (!br->isBl && br->target >= fn && br->target - fn < sz)) continue;
                firstCall = false;
                // Both wrappers pass x0..x3 through. Only the non-raw overload passes an empty callable in x4.
                bool const emptyCallback = nullArg || (stackArg && zeroOnStack);
                if (!createSound || !checksData || rawFormat || !emptyCallback) continue;
                uintptr_t const helper = img.resolveVeneer(br->target);
                if (img.isText(helper) && !img.isPltStub(helper) && callsMemoryCreator(helper)) {
                    memoryCands.emplace_back(static_cast<int>(idx), fn);
                }
            }
            if (std::all_of(output.begin(), output.end(), [](bool hit) { return hit; }))
                outputCands.emplace_back(static_cast<int>(idx), fn);
            if (mixer[0] && mixer[1]) enableCands.emplace_back(static_cast<int>(idx), fn);
        }
        auto uniqueSlot = [&](Candidates const& matches, int& slot, uintptr_t& va, std::string const& name) {
            if (matches.size() == 1u) {
                slot = matches.front().first;
                va   = matches.front().second;
            } else {
                out.notes.push_back(
                    "SoundSystemFMOD::" + name + ": expected 1 candidate, got " + std::to_string(matches.size())
                );
            }
        };
        uniqueSlot(outputCands, out.ssfSetOutputDeviceSlot, out.ssfSetOutputDeviceVa, "setOutputDevice");
        uniqueSlot(enableCands, out.ssfEnableSlot, out.ssfEnableVa, "enable");
        uniqueSlot(memoryCands, out.ssfLoadFromMemorySlot, out.ssfLoadFromMemoryVa, "loadFromMemory");
        uniqueSlot(playAtCands, out.ssfPlayAtSlot, out.ssfPlayAtVa, "playAt");

        if (fmodUpdatePlt == 0) {
            out.notes.push_back("FMOD::System::update PLT stub not found");
        } else {
            struct ThunkCand {
                int       slot = -1;
                uintptr_t va   = 0;
                int32_t   off  = -1;
            };
            std::vector<ThunkCand> thunkCands;
            for (size_t idx = 0u; idx < ssfSlots.size(); ++idx) {
                uintptr_t const fn = img.resolveVeneer(ssfSlots[idx]);
                if (!img.isText(fn) || img.isPltStub(fn) || img.funcSize(fn) > 0x20u) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 8u);
                (void)sz;
                if (!insns || cnt < 3u) continue;
                auto const ld0 = decLdrXUimm(insns[0]);
                if (!ld0 || ld0->rt != 0u || ld0->rn != 0u || ld0->off <= 0) continue;
                for (size_t i = 1u; i < cnt; ++i) {
                    auto const br = decBBl(insns[i], fn + i * 4u);
                    if (br && branchesToPlt(br->target, fmodUpdatePlt)) {
                        thunkCands.push_back({static_cast<int>(idx), fn, ld0->off});
                        break;
                    }
                }
            }
            if (thunkCands.size() == 1u) {
                out.ssfUpdateThunkSlot = thunkCands[0].slot;
                out.ssfUpdateThunkVa   = thunkCands[0].va;
                out.ssfFmodSystemOff   = thunkCands[0].off;
            } else {
                out.notes.push_back(
                    "SoundSystemFMOD::updateThunk: expected 1 candidate, got " + std::to_string(thunkCands.size())
                );
            }
        }

        if (out.ssfUpdateThunkSlot >= 0 && out.ssfFmodSystemOff >= 0) {
            int32_t const thunkVoff = out.ssfUpdateThunkSlot * 8;
            struct UpdateCand {
                int       slot       = -1;
                uintptr_t va         = 0;
                int32_t   enabledOff = -1;
            };
            std::vector<UpdateCand> updCands;
            for (size_t idx = 0u; idx < ssfSlots.size(); ++idx) {
                uintptr_t const fn = img.resolveVeneer(ssfSlots[idx]);
                if (!img.isText(fn) || img.isPltStub(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 1024u);
                (void)sz;
                if (!insns) continue;
                bool callsThunk = false;
                for (size_t i = 0u; i < cnt && !callsThunk; ++i) {
                    auto const br = decBrBlr(insns[i]);
                    if (!br || !br->isBlr) continue;
                    size_t const winStart = (i > 4u) ? (i - 4u) : 0u;
                    for (size_t k = i; k-- > winStart;) {
                        if (decBBl(insns[k], fn + k * 4u) || decBrBlr(insns[k]) || insns[k] == kInsnRet) break;
                        auto const ld = decLdrXUimm(insns[k]);
                        if (ld && ld->rt == br->rn && ld->off == thunkVoff) {
                            callsThunk = true;
                            break;
                        }
                    }
                }
                if (!callsThunk) continue;

                // Double-guard prologue: `ldr xA, [x0, #ssfFmodSystemOff]; cbz xA; ldrb wB,
                // [x0, #mEnabled]; ... cbz wB`.
                int32_t      enabledOff  = -1;
                size_t const prologueEnd = std::min<size_t>(cnt, 32u);
                for (size_t p = 0u; p < prologueEnd && enabledOff < 0; ++p) {
                    auto const sysLd = decLdrXUimm(insns[p]);
                    if (!sysLd || sysLd->rn != 0u || sysLd->off != out.ssfFmodSystemOff) continue;
                    size_t const cbzEnd = std::min<size_t>(prologueEnd, p + 4u);
                    for (size_t q = p + 1u; q < cbzEnd && enabledOff < 0; ++q) {
                        if ((insns[q] & 0xFF000000u) != 0xB4000000u || (insns[q] & 0x1Fu) != sysLd->rt) continue;
                        size_t const enEnd = std::min<size_t>(prologueEnd, q + 6u);
                        for (size_t r = q + 1u; r < enEnd && enabledOff < 0; ++r) {
                            auto const enLd = decLdrbUimm(insns[r]);
                            if (!enLd || enLd->rn != 0u || enLd->off <= 0) continue;
                            size_t const cbzWEnd = std::min<size_t>(prologueEnd, r + 4u);
                            for (size_t s = r + 1u; s < cbzWEnd; ++s) {
                                if ((insns[s] & 0xFF000000u) == 0x34000000u && (insns[s] & 0x1Fu) == enLd->rt) {
                                    enabledOff = enLd->off;
                                    break;
                                }
                            }
                        }
                    }
                }
                if (enabledOff >= 0) {
                    updCands.push_back({static_cast<int>(idx), fn, enabledOff});
                }
            }
            if (updCands.size() == 1u) {
                out.ssfUpdateSlot = updCands[0].slot;
                out.ssfUpdateVa   = updCands[0].va;
                out.ssfEnabledOff = updCands[0].enabledOff;
            } else {
                out.notes.push_back(
                    "SoundSystemFMOD::update: expected 1 candidate, got " + std::to_string(updCands.size())
                );
            }
        }

        if (fmodGetPositionPlt == 0) {
            out.notes.push_back("FMOD::Channel::getPosition PLT stub not found");
        } else {
            std::vector<std::pair<int, uintptr_t>> pauseCands;
            for (size_t idx = 0u; idx < ssfSlots.size(); ++idx) {
                uintptr_t const fn = img.resolveVeneer(ssfSlots[idx]);
                if (!img.isText(fn) || img.isPltStub(fn)) continue;
                auto const [sz, insns, cnt] = img.getFuncInsns(fn, 1024u);
                (void)sz;
                if (!insns) continue;
                for (size_t i = 0u; i < cnt; ++i) {
                    auto const br = decBBl(insns[i], fn + i * 4u);
                    if (br && branchesToPlt(br->target, fmodGetPositionPlt)) {
                        pauseCands.emplace_back(static_cast<int>(idx), fn);
                        break;
                    }
                }
            }
            // Non-virtual streamPause still calls getPosition and accesses the FMOD system.
            if (pauseCands.empty()) {
                auto callers = img.findBranchCallersBatch({fmodGetPositionPlt});
                std::set<uintptr_t> seen;
                for (auto const& hit : callers[fmodGetPositionPlt]) {
                    if (!hit.isBl) continue;
                    auto const [fn, end] = img.funcBounds(hit.pc);
                    if (!img.isText(fn) || end <= fn || img.isPltStub(fn) || !seen.insert(fn).second) continue;
                    auto const [sz, insns, cnt] = img.getFuncInsns(fn, (end - fn) / 4u);
                    (void)sz;
                    if (!insns) continue;
                    for (size_t i = 0u; i < cnt; ++i) {
                        auto const ld = decLdrXUimm(insns[i]);
                        auto const br = decBBl(insns[i], fn + i * 4u);
                        if ((ld && ld->rn != 31u && out.ssfFmodSystemOff >= 0 && ld->off == out.ssfFmodSystemOff)
                            || (br && fmodUpdatePlt != 0 && branchesToPlt(br->target, fmodUpdatePlt))) {
                            pauseCands.emplace_back(-1, fn);
                            break;
                        }
                    }
                }
            }
            if (pauseCands.size() == 1u) {
                out.ssfStreamPauseSlot = pauseCands[0].first;
                out.ssfStreamPauseVa   = pauseCands[0].second;
            } else {
                out.notes.push_back(
                    "SoundSystemFMOD::streamPause: expected 1 candidate, got " + std::to_string(pauseCands.size())
                );
            }
        }
    }
}

} // namespace playback::platform::android::anchors_detail
