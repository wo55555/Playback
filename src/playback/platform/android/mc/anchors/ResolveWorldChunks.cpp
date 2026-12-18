#include "playback/platform/android/mc/anchors/ResolveInternal.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/anchors/Arm64Decode.h"

#include <algorithm>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::platform::android::anchors_detail {

void resolveWorldLaunchAnchors(ResolveContext& ctx) {
    auto&       img        = ctx.img;
    auto&       out        = ctx.out;
    auto const& mgSlots    = ctx.getSlots("MinecraftGame");
    auto const& llcSlots   = ctx.getSlots("LevelListCache");
    auto const& exactCache = ctx.exactCache;

    // -------------------------------------------------------------------------
    // 7. World-Launch, Main-Menu & LevelListCache Anchors
    // -------------------------------------------------------------------------

    // W1) mscScreenModelOff. Resolve derived ticks with ScreenController below.
    {
        auto const allMsc     = img.resolveAllVtables("25MinecraftScreenController", &exactCache);
        int64_t    bestNegOff = 0;
        for (auto const& c : allMsc) {
            if (c.offToTop < 0 && c.slots.size() <= 4u && (-c.offToTop) >= 0x400) {
                int64_t const absOff = -c.offToTop;
                if (bestNegOff == 0 || absOff < bestNegOff) {
                    bestNegOff = absOff;
                }
            }
        }
        if (bestNegOff > 0) {
            out.mscScreenModelOff = static_cast<int32_t>(bestNegOff + 0x28);
        } else {
            ctx.addErr("MinecraftScreenController::mMinecraftScreenModel offset not found");
        }
    }

    auto const  wSubstrBatch    = img.findRodataCstrSubstrBatch({
        {"LibraryDeeplinkListener12_launchWorld", 32u },
        {"13MinecraftGame16_initOreUISystem",     128u},
    });
    auto const& launchWorldHits = wSubstrBatch[0];
    auto const& oreUiHits       = wSubstrBatch[1];

    // W2) MinecraftScreenModel::startLocalServerAsync & LevelSettings ctor/dtor
    {
        uintptr_t launchLamFn = 0;
        for (auto const& [va, ztsStr] : launchWorldHits) {
            (void)va;
            if (ztsStr.find("__func") == std::string::npos) continue;
            for (auto const& cand : img.resolvePrimaryVtable(ztsStr)) {
                if (cand.slots.size() > 6u && img.isText(cand.slots[6])) {
                    launchLamFn = cand.slots[6];
                    break;
                }
            }
            if (launchLamFn != 0) break;
        }
        if (launchLamFn != 0) {
            auto const [lSz, lIns, lCnt] = img.getFuncInsns(launchLamFn, 512u);
            (void)lSz;
            size_t splitIdx = lCnt;
            for (size_t j = 0; j < lCnt; ++j) {
                if (lIns[j] == 0x910003E2u) { // add x2, sp, #0 / mov x2, sp
                    splitIdx = j;
                    break;
                }
            }
            if (splitIdx < lCnt) {
                // Last BL before 0x910003E2 whose resolved target is a real function with funcSize >= 0x300
                for (size_t j = splitIdx; j-- > 0;) {
                    auto const br = decBBl(lIns[j], launchLamFn + j * 4u);
                    if (br && br->isBl) {
                        uintptr_t const tgt = img.resolveVeneer(br->target);
                        if (!img.isPltStub(tgt) && (img.ehStarts.empty() || img.funcBounds(tgt).first == tgt)
                            && img.funcSize(tgt) >= 0x300u) {
                            out.levelSettingsFromLevelDataCtorVa = tgt;
                            break;
                        }
                    }
                }
                if (out.levelSettingsFromLevelDataCtorVa != 0) {
                    auto const [cSz, cIns, cCnt] = img.getFuncInsns(out.levelSettingsFromLevelDataCtorVa, 32u);
                    (void)cSz;
                    for (size_t j = 0; j < cCnt; ++j) {
                        auto const br = decBBl(cIns[j], out.levelSettingsFromLevelDataCtorVa + j * 4u);
                        if (br && br->isBl) {
                            uintptr_t const tgt = img.resolveVeneer(br->target);
                            if (!img.isPltStub(tgt) && (img.ehStarts.empty() || img.funcBounds(tgt).first == tgt)
                                && img.funcSize(tgt) >= 0x150u) {
                                out.levelSettingsDefaultCtorVa = tgt;
                                break;
                            }
                        }
                    }
                }
                if (out.levelSettingsDefaultCtorVa == 0) {
                    ctx.addErr("LevelSettings::LevelSettings() default ctor not found");
                }

                // First BL after 0x910003E2 -> MinecraftScreenModel::startLocalServerAsync
                size_t slsIdx = lCnt;
                for (size_t j = splitIdx + 1u; j < lCnt; ++j) {
                    auto const br = decBBl(lIns[j], launchLamFn + j * 4u);
                    if (br && br->isBl) {
                        out.msmStartLocalServerAsyncVa = img.resolveVeneer(br->target);
                        slsIdx                         = j;
                        break;
                    }
                }
                if (out.msmStartLocalServerAsyncVa == 0) {
                    ctx.addErr("MinecraftScreenModel::startLocalServerAsync not found");
                }

                // Track stack offset passed in x3 before startLocalServerAsync, then find ~LevelSettings()
                if (slsIdx < lCnt) {
                    std::optional<std::pair<uint8_t, int32_t>> x3StackArg;
                    size_t const                               x3Start = (slsIdx > 12u) ? (slsIdx - 12u) : 0u;
                    for (size_t j = slsIdx; j-- > x3Start;) {
                        if (auto const add = decAddXUimm(lIns[j]);
                            add && add->rd == 3 && (add->rn == 31 || add->rn == 29)) {
                            x3StackArg = {add->rn, add->imm};
                            break;
                        }
                    }

                    uintptr_t firstBigDtor  = 0;
                    uintptr_t matchedX0Dtor = 0;
                    for (size_t j = slsIdx + 1u; j < lCnt; ++j) {
                        auto const br = decBBl(lIns[j], launchLamFn + j * 4u);
                        if (!br || !br->isBl) continue;
                        uintptr_t const tgt = img.resolveVeneer(br->target);
                        size_t const    fsz = img.funcSize(tgt);
                        if (fsz < 0x180u || fsz > 0x2000u) continue;
                        if (firstBigDtor == 0) firstBigDtor = tgt;
                        if (x3StackArg) {
                            size_t const kStart = (j > 6u) ? (j - 6u) : (slsIdx + 1u);
                            for (size_t k = j; k-- > kStart;) {
                                if (auto const add = decAddXUimm(lIns[k]); add && add->rd == 0
                                                                           && add->rn == x3StackArg->first
                                                                           && add->imm == x3StackArg->second) {
                                    matchedX0Dtor = tgt;
                                    break;
                                }
                            }
                            if (matchedX0Dtor != 0) break;
                        } else {
                            break;
                        }
                    }
                    out.levelSettingsDtorVa = (matchedX0Dtor != 0) ? matchedX0Dtor : firstBigDtor;
                    if (out.levelSettingsDtorVa == 0) {
                        ctx.addErr("LevelSettings::~LevelSettings() dtor not found");
                    }
                }
            } else {
                ctx.addErr("LibraryDeeplinkListener::_launchWorld lambda: 0x910003E2 anchor not found");
            }
        } else {
            ctx.addErr("LibraryDeeplinkListener::_launchWorld lambda not found");
        }
    }

    // W3) IGameServerStartup secondary vtable on MinecraftGame
    {
        auto const mgZtis   = img.findZtisExact("14IMinecraftGame", &exactCache);
        auto const igssZtis = img.findZtisExact("18IGameServerStartup", &exactCache);
        int64_t    igssOff  = -1;
        for (uintptr_t mgZti : mgZtis) {
            if (mgZti + 0x18u > img.relroRange.end) continue;
            uint32_t const baseCount = img.readRelroU32(mgZti + 0x14u);
            if (baseCount == 0 || baseCount > 64u) continue;
            if (mgZti + 0x18u + static_cast<uintptr_t>(baseCount) * 16u > img.relroRange.end) continue;
            for (uint32_t i = 0; i < baseCount; ++i) {
                uintptr_t const baseZti  = mc::stripTag(img.readRelroU64(mgZti + 0x18u + i * 16u));
                int64_t const   offFlags = img.readRelroI64(mgZti + 0x20u + i * 16u);
                for (uintptr_t gZti : igssZtis) {
                    if (baseZti == gZti) {
                        igssOff = offFlags >> 8;
                        break;
                    }
                }
                if (igssOff >= 0) break;
            }
            if (igssOff >= 0) break;
        }
        if (igssOff >= 0) {
            auto const allMg = img.resolveAllVtables("13MinecraftGame", &exactCache);
            for (auto const& c : allMg) {
                if (c.offToTop == -igssOff && c.slots.size() >= 5u) {
                    out.mgGameServerStartupOff           = static_cast<int32_t>(igssOff);
                    out.vtableMinecraftGameServerStartup = c.vtable;
                    out.igssCanStartLocalServerVa        = c.slots[2];
                    out.igssStartLocalServerAsyncVa      = c.slots[3];
                    out.igssIsInServerVa                 = c.slots[4];
                    break;
                }
            }
            if (out.vtableMinecraftGameServerStartup == 0) {
                ctx.addErr("MinecraftGame: IGameServerStartup secondary vtable not found");
            }
        } else {
            ctx.addErr("IMinecraftGame -> IGameServerStartup base offset not found");
        }
    }

    // W4) MinecraftGame::getLevelListCache, getServerInstance, isInServer
    {
        auto decodeMgLambdaVcallSlot = [&](uintptr_t fn) -> int {
            auto const [ins4, cnt4] = img.getInsns(fn, 4u);
            if (cnt4 != 4u) return -1;
            auto const d0 = decLdrXUimm(ins4[0]);
            auto const d1 = decLdrXUimm(ins4[1]);
            auto const d2 = decLdrXUimm(ins4[2]);
            auto const b3 = decBrBlr(ins4[3]);
            if (d0 && d0->rn == 0 && d0->rt == 0 && d0->off == 8 && d1 && d1->rn == 0 && d1->off == 0 && d2
                && d2->rn == d1->rt && (d2->off % 8) == 0 && b3 && !b3->isBlr && b3->rn == d2->rt) {
                return d2->off / 8;
            }
            return -1;
        };

        auto decodeTwoInsnGetterOff = [&](uintptr_t fn) -> int32_t {
            auto const [ins2, cnt2] = img.getInsns(fn, 2u);
            if (cnt2 == 2u && ins2[1] == kInsnRet) {
                auto const d0 = decLdrXUimm(ins2[0]);
                if (d0 && d0->rt == 0 && d0->rn == 0) {
                    return d0->off;
                }
            }
            return -1;
        };

        auto endsWith = [](std::string_view s, std::string_view suf) noexcept {
            return s.size() >= suf.size() && s.substr(s.size() - suf.size()) == suf;
        };

        std::vector<std::string_view> oreUiZtsQueries;
        oreUiZtsQueries.reserve(oreUiHits.size());
        for (auto const& [va, zts] : oreUiHits) {
            (void)va;
            oreUiZtsQueries.push_back(zts);
        }
        RodataExactCache const oreUiExactCache = img.findRodataCstrExactBatch(oreUiZtsQueries);

        auto collectMgLambdaSlotsForSuffix = [&](std::string_view suffix, bool preferOreUi) {
            std::set<int> slots;
            auto          processHits = [&](std::vector<std::pair<uintptr_t, std::string>> const& hits,
                                   RodataExactCache const*                               cache) {
                for (auto const& [va, zts] : hits) {
                    (void)va;
                    if (zts.find("13MinecraftGame") == std::string::npos || !endsWith(zts, suffix)) continue;
                    for (auto const& cand : img.resolvePrimaryVtable(zts, cache)) {
                        if (cand.slots.size() > 6u && img.isText(cand.slots[6])) {
                            int const slot = decodeMgLambdaVcallSlot(cand.slots[6]);
                            if (slot >= 0 && static_cast<size_t>(slot) < mgSlots.size()) {
                                slots.insert(slot);
                            }
                        }
                    }
                }
            };
            if (preferOreUi) {
                processHits(oreUiHits, &oreUiExactCache);
            }
            if (slots.empty()) {
                processHits(img.findRodataCstrSubstr(suffix, 512u), nullptr);
            }
            return std::vector<int>(slots.begin(), slots.end());
        };

        auto const llcLamSlots = collectMgLambdaSlotsForSuffix("FR15ILevelListCachevEEE", true);
        if (llcLamSlots.size() == 1u) {
            out.mgGetLevelListCacheSlot = llcLamSlots[0];
            out.mgGetLevelListCacheVa   = mgSlots[static_cast<size_t>(llcLamSlots[0])];
            out.mgLevelListCacheOff     = decodeTwoInsnGetterOff(out.mgGetLevelListCacheVa);
        } else {
            ctx.addErr("MinecraftGame::getLevelListCache: expected 1 slot, got " + std::to_string(llcLamSlots.size()));
        }

        auto const siLamSlots = collectMgLambdaSlotsForSuffix("FP14ServerInstancevEEE", true);
        if (siLamSlots.size() == 1u) {
            out.mgGetServerInstanceSlot = siLamSlots[0];
            out.mgGetServerInstanceVa   = mgSlots[static_cast<size_t>(siLamSlots[0])];
            out.mgServerInstanceOff     = decodeTwoInsnGetterOff(out.mgGetServerInstanceVa);
        } else {
            ctx.addErr("MinecraftGame::getServerInstance: expected 1 slot, got " + std::to_string(siLamSlots.size()));
        }

        auto const boolLamSlots = collectMgLambdaSlotsForSuffix("EEFbvEEE", true);
        auto       extractX0Off = [&](uintptr_t fn) -> int32_t {
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 16u);
            (void)sz;
            if (!insns) return -1;
            for (size_t j = 0; j < std::min<size_t>(cnt, 8u); ++j) {
                if (auto const d = decLdrXUimm(insns[j]); d && d->rn == 0 && d->off >= 0x40) return d->off;
                if (auto const d = decLdrbUimm(insns[j]); d && d->rn == 0 && d->off >= 0x40) return d->off;
            }
            return -1;
        };

        std::vector<int> sameOffPairs;
        std::vector<int> allConsecPairs;
        for (size_t i = 0; i + 1u < boolLamSlots.size(); ++i) {
            int const s0 = boolLamSlots[i];
            int const s1 = boolLamSlots[i + 1u];
            if (s1 != s0 + 1) continue;
            allConsecPairs.push_back(s0);
            int32_t const o0 = extractX0Off(mgSlots[static_cast<size_t>(s0)]);
            int32_t const o1 = extractX0Off(mgSlots[static_cast<size_t>(s1)]);
            if (o0 >= 0 && o0 == o1) {
                sameOffPairs.push_back(s0);
            }
        }
        int chosenIsInServer = -1;
        if (sameOffPairs.size() == 1u) {
            chosenIsInServer = sameOffPairs[0];
        } else if (sameOffPairs.empty() && allConsecPairs.size() == 1u) {
            chosenIsInServer = allConsecPairs[0];
        }
        if (chosenIsInServer >= 0) {
            out.mgIsInServerSlot = chosenIsInServer;
            out.mgIsInServerVa   = mgSlots[static_cast<size_t>(chosenIsInServer)];
        } else {
            ctx.addErr(
                "MinecraftGame::isInServer: expected 1 consecutive pair (sameOff=" + std::to_string(sameOffPairs.size())
                + ", consec=" + std::to_string(allConsecPairs.size()) + ")"
            );
        }
    }

    // W5) LevelListCache vtable & slots
    if (!llcSlots.empty()) {
        // Find the unique short wrapper dispatching consecutive storage operations.
        // Its refresh companion must be a separate concrete forwarding implementation.
        for (size_t idx = 0; idx + 1u < llcSlots.size(); ++idx) {
            auto const del     = llcSlots[idx];
            auto const refresh = llcSlots[idx + 1u];
            if (!ctx.concreteEntry(del) || img.funcSize(del) > 0xa0u || del == refresh || !ctx.concreteEntry(refresh))
                continue;
            auto const voffs     = img.extractBlrVoffs(del, 64u);
            bool       hasConsec = false;
            for (size_t i = 0; i + 1u < voffs.size(); ++i) {
                if (voffs[i + 1u] == voffs[i] + 8) {
                    hasConsec = true;
                    break;
                }
            }
            if (!hasConsec) continue;
            auto const [size, words, count] = img.getFuncInsns(refresh);
            bool forwards                   = !img.extractBlrVoffs(refresh).empty();
            for (size_t j = 0; !forwards && j < count; ++j) {
                auto const call = decBBl(words[j], refresh + j * 4u);
                if (call && img.isText(call->target) && (call->target < refresh || call->target >= refresh + size)) {
                    forwards = true;
                    break;
                }
                if (auto br = decBrBlr(words[j]); br && j > 0) {
                    auto const load = decLdrXUimm(words[j - 1u]);
                    if (load && load->rt == br->rn) {
                        forwards = true;
                        break;
                    }
                }
            }
            if (!forwards) continue;
            if (out.llcDeleteLevelSlot >= 0) {
                out.llcDeleteLevelSlot = out.llcRefreshLevelSlot = -1;
                break;
            }
            out.llcDeleteLevelSlot  = static_cast<int>(idx);
            out.llcRefreshLevelSlot = static_cast<int>(idx + 1u);
        }
        if (out.llcDeleteLevelSlot < 0) {
            ctx.addErr("LevelListCache::deleteLevel / refreshLevel slot validation failed");
        }

        auto isLssThunk = [&](uintptr_t fn, uint8_t expectedReg) -> bool {
            if (!img.isText(fn)) return false;
            auto const [ins4, cnt4] = img.getInsns(fn, 4u);
            if (cnt4 != 4u) return false;
            auto const d0 = decLdrXUimm(ins4[0]);
            auto const d1 = decLdrXUimm(ins4[1]);
            auto const d2 = decLdrXUimm(ins4[2]);
            auto const b3 = decBrBlr(ins4[3]);
            return d0 && d0->rn == 0 && d0->rt == 0 && d0->off > 0 && d1 && d1->rn == 0 && d1->off == 0 && d2
                && d2->rn == d1->rt && d2->rt == expectedReg && (d2->off % 8) == 0 && b3 && !b3->isBlr
                && b3->rn == expectedReg;
        };

        size_t const maxHasIdx = std::min<size_t>(18u, llcSlots.size() - 1u);
        for (size_t idx = 8u; idx < maxHasIdx; ++idx) {
            if (isLssThunk(llcSlots[idx + 1u], 3u) && img.isText(llcSlots[idx])
                && img.funcSize(llcSlots[idx]) <= 0x100u) {
                out.llcHasLevelWithIdSlot = static_cast<int>(idx);
                break;
            }
        }
        if (out.llcHasLevelWithIdSlot < 0) {
            ctx.addErr("LevelListCache::hasLevelWithId slot not found");
        }

        size_t const minBpIdx = (llcSlots.size() > 5u) ? (llcSlots.size() - 5u) : 0u;
        for (size_t idx = llcSlots.size(); idx-- > minBpIdx;) {
            if (isLssThunk(llcSlots[idx], 1u)) {
                out.llcGetBasePathSlot = static_cast<int>(idx);
                break;
            }
        }
        if (out.llcGetBasePathSlot < 0) {
            ctx.addErr("LevelListCache::getBasePath slot not found");
        }
    }
}

void resolveSubChunkAndLevelChunkAnchors(ResolveContext& ctx) {
    auto& img = ctx.img;
    auto& out = ctx.out;

    // A5.4b) SubChunk reset & LevelChunk deserializers
    {
        if (out.subChunkStateGetVa != 0) {
            uintptr_t const memsetPlt = img.findPltStubBySymbol("memset");
            uintptr_t const scanLo =
                (out.subChunkStateGetVa > 0x20000u) ? (out.subChunkStateGetVa - 0x20000u) : img.textRange.start;
            uintptr_t const scanHi = std::min(img.textRange.end, out.subChunkStateGetVa + 0x20000u);

            std::unordered_map<uintptr_t, int> resetLightHits;
            if (scanLo + 16u < scanHi) {
                auto const*  words = reinterpret_cast<uint32_t const*>(scanLo);
                size_t const count = static_cast<size_t>((scanHi - scanLo) / 4u);
                for (size_t i = 0u; i + 4u < count; ++i) {
                    // mov w1, #0xff (0x52801fe1); mov w2, #0x800 (0x52810002)
                    if (words[i] != 0x52801FE1u || words[i + 1u] != 0x52810002u) continue;
                    bool callsMemset = false;
                    for (size_t k = 2u; k <= 4u && i + k < count; ++k) {
                        uintptr_t const bpc = scanLo + (i + k) * 4u;
                        auto const      br  = decBBl(words[i + k], bpc);
                        if (!br) continue;
                        uintptr_t const tgt = img.resolveVeneer(br->target);
                        if ((memsetPlt != 0 && tgt == memsetPlt) || (memsetPlt == 0 && img.isPltStub(tgt))) {
                            callsMemset = true;
                            break;
                        }
                    }
                    if (!callsMemset) continue;
                    uintptr_t const fn = img.funcBounds(scanLo + i * 4u).first;
                    if (img.isText(fn) && !img.isPltStub(fn)) {
                        ++resetLightHits[fn];
                    }
                }
            }

            std::vector<uintptr_t> rlCands;
            for (auto const& [fn, hitCnt] : resetLightHits) {
                if (hitCnt < 2) continue;
                auto const [fSz, fIns, fCnt] = img.getFuncInsns(fn, 128u);
                (void)fSz;
                bool hasLdr8  = false;
                bool hasLdr10 = false;
                for (size_t j = 0u; fIns && j < fCnt; ++j) {
                    if (fIns[j] == 0xF9400660u) hasLdr8 = true;  // ldr x0, [x19, #8]
                    if (fIns[j] == 0xF9400A60u) hasLdr10 = true; // ldr x0, [x19, #0x10]
                }
                if (hasLdr8 && hasLdr10) {
                    rlCands.push_back(fn);
                }
            }
            if (rlCands.size() == 1u) {
                out.subChunkResetLightsVa = rlCands[0];

                uintptr_t const rlLo = (out.subChunkResetLightsVa > 0x20000u) ? (out.subChunkResetLightsVa - 0x20000u)
                                                                              : img.textRange.start;
                uintptr_t const rlHi = std::min(img.textRange.end, out.subChunkResetLightsVa + 0x20000u);
                std::set<uintptr_t> callers;
                if (rlLo < rlHi) {
                    auto const*  words = reinterpret_cast<uint32_t const*>(rlLo);
                    size_t const count = static_cast<size_t>((rlHi - rlLo) / 4u);
                    for (size_t i = 0u; i < count; ++i) {
                        uintptr_t const pc = rlLo + i * 4u;
                        auto const      br = decBBl(words[i], pc);
                        if (!br) continue;
                        if (img.resolveVeneer(br->target) == out.subChunkResetLightsVa) {
                            uintptr_t const cfn = img.funcBounds(pc).first;
                            if (img.isText(cfn) && !img.isPltStub(cfn) && cfn != out.subChunkResetLightsVa) {
                                callers.insert(cfn);
                            }
                        }
                    }
                }
                std::set<uintptr_t> resetCands;
                std::set<uintptr_t> uniformCands;
                for (uintptr_t cfn : callers) {
                    auto const [cSz, cIns, cCnt] = img.getFuncInsns(cfn, 256u);
                    (void)cSz;
                    bool hasCbzX1     = false;
                    bool hasStrXzr38  = false;
                    bool hasLdrbOff64 = false;
                    for (size_t j = 0u; cIns && j < cCnt; ++j) {
                        if ((cIns[j] & 0xFF00001Fu) == 0xB4000001u) hasCbzX1 = true;
                        if (cIns[j] == 0xF9001E7Fu) hasStrXzr38 = true;
                        if (auto const lb = decLdrbUimm(cIns[j]); lb && lb->rn == 0u && lb->off == 0x64) {
                            hasLdrbOff64 = true;
                        }
                    }
                    if (hasCbzX1 && hasStrXzr38) {
                        resetCands.insert(cfn);
                    } else if (hasLdrbOff64) {
                        uniformCands.insert(cfn);
                    }
                }
                if (resetCands.size() == 1u) {
                    out.subChunkResetVa = *resetCands.begin();
                } else {
                    out.notes.push_back(
                        "SubChunk::reset: expected 1 candidate, got " + std::to_string(resetCands.size())
                    );
                }
                if (uniformCands.size() == 1u) {
                    out.subChunkSetBlocksToUniformVa = *uniformCands.begin();
                } else {
                    out.notes.push_back(
                        "SubChunk::setBlocksToUniform: expected 1 candidate, got " + std::to_string(uniformCands.size())
                    );
                }
            } else {
                out.notes.push_back(
                    "SubChunk::resetLights: expected 1 candidate, got " + std::to_string(rlCands.size())
                );
            }
        } else {
            out.notes.push_back("SubChunk::resetLights skipped: subChunkStateGetVa unresolved");
        }

        if (out.cnhHandleLevelChunkVa != 0) {
            auto const [lcSz, lcIns, lcCnt] = img.getFuncInsns(out.cnhHandleLevelChunkVa, 1024u);
            (void)lcSz;
            std::set<uintptr_t> visitedTables;
            uintptr_t           regVals[32]{};
            bool                regValid[32]{};
            for (size_t i = 0u; lcIns && i < lcCnt; ++i) {
                uintptr_t const pc = out.cnhHandleLevelChunkVa + i * 4u;
                if (auto const ad = decAdrp(lcIns[i], pc)) {
                    if (ad->rd < 31u) {
                        regVals[ad->rd]  = ad->page;
                        regValid[ad->rd] = true;
                    }
                    continue;
                }
                if (auto const add = decAddXUimm(lcIns[i]); add && add->rn < 31u && regValid[add->rn]) {
                    uintptr_t const addr = regVals[add->rn] + static_cast<uintptr_t>(add->imm);
                    if (add->rd < 31u) {
                        regVals[add->rd]  = addr;
                        regValid[add->rd] = true;
                    }
                    if ((addr & 7u) == 0u && addr >= img.relroRange.start && addr + 0x38u <= img.relroRange.end) {
                        visitedTables.insert(addr);
                    }
                }
            }

            std::set<uintptr_t>                     deserSubChunkCands;
            std::set<uintptr_t>                     deserBiomesCands;
            std::set<uintptr_t>                     deserBorderCands;
            std::set<std::pair<uintptr_t, int32_t>> getSubChunkCands;

            auto hasSmaddlOrUmaddl = [](uint32_t const* ins, size_t cnt, int32_t* outStride) -> bool {
                int32_t movzImm[32];
                std::fill(std::begin(movzImm), std::end(movzImm), -1);
                for (size_t i = 0u; ins && i < cnt; ++i) {
                    uint32_t const w = ins[i];
                    if (auto const mz = decMovzW(w); mz && mz->rd < 31u) {
                        movzImm[mz->rd] = static_cast<int32_t>(mz->imm16);
                    }
                    if ((w & 0xFF608000u) == 0x9B200000u && ((w >> 10) & 0x1Fu) != 31u) {
                        if (outStride) {
                            uint8_t const rn = static_cast<uint8_t>((w >> 5) & 0x1Fu);
                            uint8_t const rm = static_cast<uint8_t>((w >> 16) & 0x1Fu);
                            int32_t const s1 = (rn < 31u) ? movzImm[rn] : -1;
                            int32_t const s2 = (rm < 31u) ? movzImm[rm] : -1;
                            if (s2 >= 0x20 && s2 <= 0x400) {
                                *outStride = s2;
                            } else if (s1 >= 0x20 && s1 <= 0x400) {
                                *outStride = s1;
                            }
                        }
                        return true;
                    }
                }
                return false;
            };

            for (uintptr_t vtAddr : visitedTables) {
                uintptr_t const rawFn = mc::stripTag(img.readRelroU64(vtAddr + 0x30u));
                uintptr_t const slot6 = img.resolveVeneer(rawFn);
                if (!img.isText(slot6) || img.isPltStub(slot6)) continue;

                auto const [lSz, lIns, lCnt] = img.getFuncInsns(slot6, 1024u);
                (void)lSz;
                if (!lIns) continue;

                for (size_t j = 0u; j < lCnt; ++j) {
                    auto const br = decBBl(lIns[j], slot6 + j * 4u);
                    if (!br || !br->isBl) continue;
                    uintptr_t const tgt = img.resolveVeneer(br->target);
                    if (!img.isText(tgt) || img.isPltStub(tgt)) continue;

                    // 1) deserializeSubChunk: preceded by mov x3,xzr; mov x4,xzr; mov x5,xzr
                    if (j >= 3u) {
                        bool hasX3 = false;
                        bool hasX4 = false;
                        bool hasX5 = false;
                        for (size_t k = (j >= 5u ? j - 5u : 0u); k < j; ++k) {
                            if (lIns[k] == 0xAA1F03E3u) hasX3 = true;
                            if (lIns[k] == 0xAA1F03E4u) hasX4 = true;
                            if (lIns[k] == 0xAA1F03E5u) hasX5 = true;
                        }
                        if (hasX3 && hasX4 && hasX5) {
                            deserSubChunkCands.insert(tgt);
                            // 2) deserializeBiomes: next BL within 16 insns preceded by mov w2, #1
                            size_t const bEnd = std::min(lCnt, j + 16u);
                            for (size_t k = j + 1u; k < bEnd; ++k) {
                                auto const br2 = decBBl(lIns[k], slot6 + k * 4u);
                                if (!br2 || !br2->isBl) continue;
                                if (lIns[k - 1u] == 0x52800022u) {
                                    uintptr_t const bt = img.resolveVeneer(br2->target);
                                    if (img.isText(bt) && !img.isPltStub(bt)) {
                                        deserBiomesCands.insert(bt);
                                    }
                                }
                                break;
                            }
                        }
                    }

                    // 3) deserializeBorderBlocks: small function (0x40..0x100) with and #0xff + strb w, [x, x]
                    auto const [tSt, tEn] = img.funcBounds(tgt);
                    size_t const tLen     = (tEn > tSt) ? static_cast<size_t>(tEn - tSt) : 0u;
                    if (tSt == tgt && tLen >= 0x40u && tLen <= 0x100u) {
                        auto const [tIns, tCnt] = img.getInsns(tgt, tLen / 4u);
                        bool hasAndFf           = false;
                        bool hasStrbReg         = false;
                        for (size_t k = 0u; tIns && k < tCnt; ++k) {
                            if ((tIns[k] & 0xFFFFFC00u) == 0x92401C00u) hasAndFf = true;
                            if ((tIns[k] & 0xFFE0FC00u) == 0x38206800u) hasStrbReg = true;
                        }
                        if (hasAndFf && hasStrbReg) {
                            deserBorderCands.insert(tgt);
                        }
                    }

                    // 4) getSubChunks -> next FDE getSubChunk + subChunkStride
                    if (tSt == tgt && tLen >= 0x40u && tLen <= 0x200u) {
                        auto const [gIns, gCnt] = img.getInsns(tgt, tLen / 4u);
                        if (hasSmaddlOrUmaddl(gIns, gCnt, nullptr)) {
                            uintptr_t const nextFn = tEn;
                            if (img.isText(nextFn) && !img.isPltStub(nextFn)) {
                                auto const [nSz, nIns, nCnt] = img.getFuncInsns(nextFn, 128u);
                                (void)nSz;
                                int32_t stride = -1;
                                if (hasSmaddlOrUmaddl(nIns, nCnt, &stride) && stride > 0) {
                                    getSubChunkCands.emplace(nextFn, stride);
                                }
                            }
                        }
                    }
                }
            }

            if (deserSubChunkCands.size() == 1u) {
                out.levelChunkDeserializeSubChunkVa = *deserSubChunkCands.begin();
            } else {
                out.notes.push_back(
                    "LevelChunk::deserializeSubChunk: expected 1 candidate, got "
                    + std::to_string(deserSubChunkCands.size())
                );
            }
            if (deserBiomesCands.size() == 1u) {
                out.levelChunkDeserializeBiomesVa = *deserBiomesCands.begin();
            } else {
                out.notes.push_back(
                    "LevelChunk::deserializeBiomes: expected 1 candidate, got "
                    + std::to_string(deserBiomesCands.size())
                );
            }
            if (deserBorderCands.size() == 1u) {
                out.levelChunkDeserializeBorderBlocksVa = *deserBorderCands.begin();
            } else {
                out.notes.push_back(
                    "LevelChunk::deserializeBorderBlocks: expected 1 candidate, got "
                    + std::to_string(deserBorderCands.size())
                );
            }
            if (getSubChunkCands.size() == 1u) {
                out.levelChunkGetSubChunkVa = getSubChunkCands.begin()->first;
                out.subChunkStride          = getSubChunkCands.begin()->second;
            } else {
                out.notes.push_back(
                    "LevelChunk::getSubChunk: expected 1 candidate, got " + std::to_string(getSubChunkCands.size())
                );
            }
        } else {
            out.notes.push_back("LevelChunk deserializers skipped: cnhHandleLevelChunkVa unresolved");
        }
    }
}

} // namespace playback::platform::android::anchors_detail
