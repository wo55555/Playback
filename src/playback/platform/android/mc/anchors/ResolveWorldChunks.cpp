#include "playback/platform/android/mc/anchors/ResolveInternal.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/anchors/Arm64Decode.h"
#ifndef PLAYBACK_OFFLINE_ELF_LOADER
#include "playback/utils/Log.h"
#endif

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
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

namespace {

// Track copies of an incoming pointer, including callee-saved copies across BL/BLR.
struct ChunkAliases {
    std::array<bool, 32> regs{};

    explicit ChunkAliases(uint8_t reg) { regs[reg] = true; }

    void step(uint32_t w) {
        if (arm64decode::isBl(w) || arm64decode::blrReg(w)) {
            std::fill_n(regs.begin(), 19, false);
        } else if (auto mv = decMovXReg(w)) {
            regs[mv->dst] = regs[mv->src];
        } else if (auto pair = decLdpXSigned(w)) {
            regs[pair->rt1] = regs[pair->rt2] = false;
        } else if (decLdrXUimm(w) || decLdrWUimm(w) || decLdrbUimm(w) || decAddXUimm(w) || decMovzW(w)
                   || (w & 0x9F000000u) == 0x90000000u) {
            regs[w & 31u] = false;
        }
        regs[31] = false;
    }
};

bool chunkResultStores(RuntimeImage const& img, uintptr_t fn, unsigned bytes) {
    auto const [size, ins, count] = img.getFuncInsns(fn, 512u);
    if (!ins || size <= 8u) return false;
    ChunkAliases result(8);
    unsigned     mask   = 0;
    auto         record = [&](uint8_t base, int32_t off, unsigned slots) {
        if (result.regs[base] && off >= 0 && off <= 16 && off % 8 == 0) mask |= slots << (off / 8);
    };
    for (size_t i = 0; i < count; ++i) {
        if (auto st = decStrXUimm(ins[i])) record(st->rn, st->off, 1u);
        if (auto st = decStpXSigned(ins[i])) record(st->rn, st->off, 3u);
        if (auto st = decStrQUimm(ins[i])) record(st->rn, st->off, 3u);
        if (auto st = decSturQ(ins[i])) record(st->rn, st->off, 3u);
        result.step(ins[i]);
    }
    unsigned const required = (1u << (bytes / 8u)) - 1u;
    return (mask & required) == required;
}

uintptr_t resolveChunkSourceSlots(ResolveContext& ctx) {
    auto&                        out = ctx.out;
    auto const                   it  = ctx.vtables.find("NetworkChunkSource");
    std::vector<VtableCandidate> fallback;
    if (it == ctx.vtables.end() || ctx.getSlots("NetworkChunkSource").empty()) {
        fallback = ctx.img.resolvePrimaryVtable("18NetworkChunkSource");
        if (fallback.size() != 1u) return 0;
    }
    auto const& table = fallback.empty() ? it->second : fallback.front();
    auto const& slots = table.slots;
    if (slots.size() > 4u && ctx.concreteEntry(slots[4]) && chunkResultStores(ctx.img, slots[4], 16u)) {
        out.networkChunkSourceGetExistingChunkSlot = 4;
        out.networkChunkSourceGetExistingChunkVa   = slots[4];
    }
    std::set<std::pair<int, int32_t>> storage;
    std::set<int32_t>                 storageOffs;
    for (size_t i = 0; i < slots.size(); ++i) {
        auto const [ins, count] = ctx.img.getInsns(slots[i], 2u);
        if (count != 2u || ins[1] != kInsnRet) continue;
        auto const add = decAddXUimm(ins[0]);
        if (add && add->rd == 0 && add->rn == 0 && add->imm >= 0x40 && add->imm <= 0x100) {
            storage.emplace(static_cast<int>(i), add->imm);
            storageOffs.insert(add->imm);
        }
    }
    if (storageOffs.size() == 1u && !storage.empty()) {
        auto const [slot, off]               = *storage.begin();
        out.networkChunkSourceGetStorageSlot = slot;
        out.networkChunkSourceGetStorageVa   = slots[static_cast<size_t>(slot)];
        out.networkChunkSourceStorageOff     = off;
    }
    return table.vtable;
}

ResolveContext::Addresses mainChunkSourceCtors(RuntimeImage const& img) {
    auto const tables = img.resolvePrimaryVtable("15MainChunkSource");
    if (tables.size() != 1u) return {};
    auto const          mainVt = tables.front().vtable;
    auto                refs   = img.findAdrpAddXrefsBatch({mainVt});
    std::set<uintptr_t> ctors;
    for (auto pc : refs[mainVt]) {
        auto const fn                 = img.funcBounds(pc).first;
        auto const [size, ins, count] = img.getFuncInsns(fn, 0x240u / 4u);
        if (!ins || size > 0x240u || pc < fn || (pc - fn) / 4u >= count) continue;
        auto const at = (pc - fn) / 4u;
        auto const ad = decAdrp(ins[at], pc);
        if (!ad) continue;
        std::optional<ChunkAliases> table;
        for (size_t i = at + 1u; i < count; ++i) {
            auto const w = ins[i];
            if (table) {
                auto const st   = decStrXUimm(w);
                auto const pair = decStpXSigned(w);
                if ((st && !st->off && st->rn != 31 && table->regs[st->rt])
                    || (((w & 0xFFE00400u) == 0xF8000400u || (w & 0xFFFFFC00u) == 0xF8000000u)
                        && ((w >> 5) & 31u) != 31u && table->regs[w & 31u])
                    || (pair && !pair->off && pair->rn != 31 && table->regs[pair->rt1])) {
                    ctors.insert(fn);
                    break;
                }
                table->step(w);
            }
            if (auto add = decAddXUimm(w);
                add && i <= at + 16u && add->rn == ad->rd && ad->page + static_cast<uintptr_t>(add->imm) == mainVt)
                table.emplace(add->rd);
        }
    }
    return {ctors.begin(), ctors.end()};
}

void resolveDimensionSource(ResolveContext& ctx, uintptr_t vt, ResolveContext::Addresses const& refs) {
    std::set<int32_t> getters, stores, confirmed;
    for (auto fn : ctx.getSlots("Dimension")) {
        auto const [ins, count] = ctx.img.getInsns(fn, 2u);
        if (auto off = arm64decode::timeManagerLoad(ins, count)) getters.insert(*off);
    }
    auto const& img   = ctx.img;
    auto const  ctors = mainChunkSourceCtors(img);
    for (auto const& [ctor, hits] : img.findBranchCallersBatch(ctors)) {
        for (auto hit : hits) {
            if (!hit.isBl) continue;
            auto const fn                 = img.funcBounds(hit.pc).first;
            auto const [size, ins, count] = img.getFuncInsns(fn, 8192u);
            if (!ins || hit.pc < fn || (hit.pc - fn) / 4u >= count) continue;
            size_t const at = (hit.pc - fn) / 4u;
            ChunkAliases self(0), source(0);
            bool         allocated = false;
            for (size_t i = 0; i < at; ++i) {
                self.step(ins[i]);
                if (at - i > 32u) continue;
                if (auto mz = decMovzW(ins[i]); mz && !mz->rd && mz->imm16 == 0x98) allocated = true;
                if (arm64decode::isBl(ins[i]) || arm64decode::blrReg(ins[i])) {
                    source = ChunkAliases(0);
                } else if (auto mv = decMovXReg(ins[i]); mv && !mv->dst && mv->src != 31) {
                    source         = ChunkAliases(mv->src);
                    source.regs[0] = true;
                } else {
                    source.step(ins[i]);
                }
            }
            self.step(ins[at]);
            source.step(ins[at]);
            source.regs[0] = true; // Some constructors return this.
            for (size_t i = at + 1u; i < std::min(count, at + 49u); ++i) {
                if (auto st = decStrXUimm(ins[i]);
                    st && self.regs[st->rn] && source.regs[st->rt] && st->off >= 0x100 && st->off <= 0x300) {
                    stores.insert(st->off);
                    if (allocated || getters.count(st->off)) confirmed.insert(st->off);
                }
                self.step(ins[i]);
                source.step(ins[i]);
            }
        }
    }
    if (!stores.empty()) {
        auto const& hits = confirmed.empty() ? stores : confirmed;
        if (hits.size() == 1u) ctx.out.dimensionChunkSourceOff = *hits.begin();
        return;
    }
    for (auto pc : refs) {
        auto const fn                 = ctx.img.funcBounds(pc).first;
        auto const [size, ins, count] = ctx.img.getFuncInsns(fn, 8192u);
        if (!ins || pc < fn || (pc - fn) / 4u >= count) continue;
        size_t const at = (pc - fn) / 4u;
        auto const   ad = decAdrp(ins[at], pc);
        if (!ad) continue;
        ChunkAliases self(0);
        for (size_t i = 0; i < at; ++i) self.step(ins[i]);
        std::optional<ChunkAliases> table, source;
        bool                        jumped = false;
        for (size_t i = at; i < std::min(count, at + 320u); ++i) {
            auto const w = ins[i];
            if (auto const b = decBBl(w, fn + i * 4u);
                !jumped && i <= at + 16u && b && !b->isBl && b->target > fn + i * 4u && b->target < fn + count * 4u) {
                i      = static_cast<size_t>((b->target - fn) / 4u) - 1u;
                jumped = true;
                continue;
            }
            if (auto st = decStrXUimm(w)) {
                if (table && table->regs[st->rt] && !st->off && st->rn != 31 && !self.regs[st->rn])
                    source.emplace(st->rn);
                if (source && source->regs[st->rt] && st->off >= 0x100 && st->off <= 0x300 && st->rn != 31
                    && !source->regs[st->rn]) {
                    if (self.regs[st->rn]) stores.insert(st->off);
                    if (getters.count(st->off)) confirmed.insert(st->off);
                }
            }
            self.step(w);
            if (source) source->step(w);
            if (table) table->step(w);
            if (auto add = decAddXUimm(w);
                add && i <= at + 16u && add->rn == ad->rd && ad->page + static_cast<uintptr_t>(add->imm) == vt)
                table.emplace(add->rd);
        }
    }
    auto const& hits = confirmed.empty() ? stores : confirmed;
    if (hits.size() == 1u) ctx.out.dimensionChunkSourceOff = *hits.begin();
}

struct ChunkCall {
    uintptr_t pc;
    uintptr_t target;
};

std::vector<ChunkCall> chunkCalls(RuntimeImage const& img, uintptr_t fn) {
    std::vector<ChunkCall> calls;
    auto const [size, ins, count] = img.getFuncInsns(fn, 8192u);
    for (size_t i = 0; ins && i < count; ++i) {
        auto const pc = fn + i * 4u;
        auto const br = decBBl(ins[i], pc);
        if (!br || !br->isBl) continue;
        auto const target = img.resolveVeneer(br->target);
        if (img.isText(target) && !img.isPltStub(target)) calls.push_back({pc, target});
    }
    return calls;
}

std::set<int32_t> managerLoads(RuntimeImage const& img, uintptr_t fn, bool queue) {
    std::set<int32_t> offsets;
    auto const [size, ins, count] = img.getFuncInsns(fn, 512u);
    ChunkAliases self(0);
    for (size_t i = 0; ins && i < count; ++i) {
        auto const ld = decLdrXUimm(ins[i]);
        if (ld && self.regs[ld->rn] && ld->off >= 0x400 && ld->off <= 0xc00) {
            if (!queue) offsets.insert(ld->off);
            ChunkAliases manager(ld->rt);
            for (size_t j = i + 1u; queue && j < std::min(count, i + 32u); ++j) {
                auto const next        = decLdrXUimm(ins[j]);
                auto const add         = decAddXUimm(ins[j]);
                auto       queueMember = [](int32_t off) { return off >= 0x18 && off <= 0x60 && off % 8 == 0; };
                if ((next && manager.regs[next->rn] && queueMember(next->off))
                    || (add && manager.regs[add->rn] && queueMember(add->imm)))
                    offsets.insert(ld->off);
                manager.step(ins[j]);
            }
        }
        self.step(ins[i]);
    }
    return offsets;
}

std::set<int32_t> inlineManagerLoads(RuntimeImage const& img, std::set<uintptr_t> const& handlers) {
    std::set<int32_t> offsets;
    for (auto fn : handlers) {
        auto const [size, ins, count] = img.getFuncInsns(fn, 8192u);
        bool afterBlr = false;
        for (size_t i = 0; ins && i < count; ++i) {
            if (arm64decode::blrReg(ins[i])) afterBlr = true;
            if (!afterBlr) continue;
            auto const ld = decLdrXUimm(ins[i]);
            if (!ld || ld->rn == 31 || ld->rt == 31 || ld->off < 0x400 || ld->off > 0xc00 || ld->off % 8 != 0)
                continue;
            ChunkAliases manager(ld->rt);
            for (size_t j = i + 1u; j <= i + 32u && j + 1u < count; ++j) {
                auto const add = decAddXUimm(ins[j]);
                if (add && !add->rd && manager.regs[add->rn] && add->imm >= 0x18 && add->imm <= 0x60) {
                    for (size_t k = j + 1u; k < std::min(count, j + 5u); ++k) {
                        if (ins[k] == kInsnRet || arm64decode::blrReg(ins[k])) break;
                        if (auto const call = decBBl(ins[k], fn + k * 4u)) {
                            if (call->isBl) {
                                auto const target = img.resolveVeneer(call->target);
                                if (img.isText(target) && !img.isPltStub(target)) offsets.insert(ld->off);
                            }
                            break;
                        }
                        if (auto const ldx = decLdrXUimm(ins[k]); ldx && ldx->rt == 0u) break;
                        if (auto const mvx = decMovXReg(ins[k]); mvx && mvx->dst == 0u) break;
                        if (auto const adx = decAddXUimm(ins[k]); adx && adx->rd == 0u) break;
                    }
                }
                manager.step(ins[j]);
            }
        }
    }
    if (!offsets.empty()) return offsets;
    for (auto fn : handlers) {
        auto const [size, ins, count] = img.getFuncInsns(fn, 8192u);
        bool afterBlr                 = false;
        for (size_t i = 0; ins && i < count; ++i) {
            if (arm64decode::blrReg(ins[i])) afterBlr = true;
            if (!afterBlr) continue;
            auto const ld = decLdrXUimm(ins[i]);
            if (!ld || ld->rn == 31 || ld->rt == 31 || ld->off < 0x400 || ld->off > 0xc00 || ld->off % 8 != 0)
                continue;
            ChunkAliases manager(ld->rt);
            for (size_t j = i + 1u; j <= i + 32u && j < count; ++j) {
                auto const next = decLdrXUimm(ins[j]);
                auto const pair = decLdpXSigned(ins[j]);
                auto       inQueueRange = [](int32_t off) { return off >= 0x18 && off <= 0x60 && off % 8 == 0; };
                if ((next && manager.regs[next->rn] && inQueueRange(next->off))
                    || (pair && manager.regs[pair->rn] && inQueueRange(pair->off))) {
                    offsets.insert(ld->off);
                    break;
                }
                manager.step(ins[j]);
            }
        }
    }
    return offsets;
}

void resolveChunkManager(ResolveContext& ctx, std::set<uintptr_t> const& handlers) {
    auto&                                   out    = ctx.out;
    auto const&                             client = ctx.getSlots("ClientLevel");
    auto const&                             level  = ctx.getSlots("Level");
    std::set<std::pair<uintptr_t, int32_t>> queues;
    for (auto fn : handlers) {
        for (auto call : chunkCalls(ctx.img, fn)) {
            for (auto off : managerLoads(ctx.img, call.target, true)) queues.emplace(call.target, off);
        }
    }
    // 1.26.40–1.26.45 inline the queue operation, so there is no standalone queue VA.
    bool const inlined = queues.empty();
    if (inlined) {
        auto const offsets = inlineManagerLoads(ctx.img, handlers);
        if (offsets.size() != 1u) return;
        queues.emplace(0, *offsets.begin());
    }
    std::set<std::tuple<uintptr_t, int32_t, size_t>> matches;
    for (size_t i = 0; i < level.size() && i + 1u < client.size(); ++i) {
        if (client[i] == level[i] || !ctx.concreteEntry(client[i]) || !ctx.concreteEntry(level[i])
            || ctx.img.funcSize(client[i]) <= 8u || !chunkResultStores(ctx.img, client[i + 1u], 24u))
            continue;
        if (inlined) {
            auto const [size, ins, count] = ctx.img.getFuncInsns(level[i], 1u);
            if (size != 4u || !ins || count != 1u || ins[0] != kInsnRet) continue;
        }
        auto const body   = managerLoads(ctx.img, client[i], false);
        auto const getter = managerLoads(ctx.img, client[i + 1u], false);
        for (auto [fn, off] : queues) {
            if (body.count(off) && getter.count(off)) matches.emplace(fn, off, i);
        }
    }
    if (matches.size() == 1u) {
        auto const [fn, off, i]              = *matches.begin();
        out.clientLevelQueueSubChunkPacketVa = fn;
        out.clientLevelSubChunkManagerOff    = off;
        out.clientLevelOnSubChunkLoadedSlot  = static_cast<int>(i);
        out.clientLevelOnSubChunkLoadedVa    = client[i];
        out.levelOnSubChunkLoadedVa          = level[i];
    } else if (!inlined && queues.size() == 1u) {
        std::tie(out.clientLevelQueueSubChunkPacketVa, out.clientLevelSubChunkManagerOff) = *queues.begin();
    }
}

void resolveChunkLoadState(ResolveContext& ctx, std::set<uintptr_t> const& publishers) {
    auto const& img = ctx.img;
    std::set<std::tuple<uintptr_t, int32_t, uint8_t>> matches;
    for (auto fn : publishers) {
        if (!ctx.concreteEntry(fn)) continue;
        auto const [size, p, n] = img.getFuncInsns(fn, 60);
        for (size_t i = 0; i + 2 < n && p[i] != kInsnRet; ++i) {
            auto const call = decBBl(p[i], fn + i * 4);
            if (!call || !call->isBl) continue;
            size_t j = i + 1;
            unsigned reg = 0;
            if ((p[j] & 0xffffffe0u) == 0x12001c00u) reg = p[j++] & 31u; // and Wd,w0,#255
            if (reg == 31 || j + 1 >= n) continue;
            auto const imm = static_cast<uint16_t>((p[j] >> 10) & 0xfffu);
            if (imm < 6 || imm > 15 || (p[j] & 0xffc003ffu) != (0x7100001fu | (reg << 5))) continue;
            auto const branch = p[j + 1] & 0xff00001fu;
            if (branch != 0x54000001u && branch != 0x54000003u && branch != 0x5400000bu) continue;
            auto const dest = static_cast<int64_t>(j + 1) + signExt((p[j + 1] >> 5) & 0x7ffffu, 19);
            if (dest < 0 || static_cast<size_t>(dest) >= size / 4) continue;

            auto const getter = img.resolveVeneer(call->target);
            if (!img.isText(getter)) continue;
            auto const [leaf, count] = img.getInsns(getter, 4);
            size_t k = count && leaf[0] == 0xd503245fu ? 1 : 0; // optional BTI c
            if (k + 1 >= count) continue;
            auto const add = decAddXUimm(leaf[k]);
            if (add && (add->rn || add->rd == 31)) continue;
            if (add) ++k;
            unsigned const base = add ? add->rd : 0;
            if (k + 1 >= count || leaf[k] != (0x08dffc00u | (base << 5)) || leaf[k + 1] != kInsnRet) continue;
            matches.emplace(getter, add ? add->imm : 0, static_cast<uint8_t>(imm));
        }
    }
    if (matches.empty()) {
        for (auto fn : publishers) {
            if (!ctx.concreteEntry(fn)) continue;
            auto const [size, p, n] = img.getFuncInsns(fn, 60);
            for (size_t i = 0; i + 3 < n && p[i] != kInsnRet; ++i) {
                auto const add = decAddXUimm(p[i]);
                if (!add || add->rn == 29 || add->rn == 31 || add->rd == 31 || add->imm <= 0 || add->imm >= 0x400)
                    continue;
                if ((p[i + 1] & 0xfffffc00u) != 0x08dffc00u || ((p[i + 1] >> 5) & 31u) != add->rd) continue;
                unsigned const valReg = p[i + 1] & 31u;
                size_t j = i + 2;
                unsigned reg = valReg;
                if ((p[j] & 0xfffffc00u) == (0x12001c00u | (valReg << 5))) reg = p[j++] & 31u; // and Wd,wVal,#255
                if (reg == 31 || j + 1 >= n) continue;
                auto const imm = static_cast<uint16_t>((p[j] >> 10) & 0xfffu);
                if (imm < 6 || imm > 15 || (p[j] & 0xffc003ffu) != (0x7100001fu | (reg << 5))) continue;
                auto const branch = p[j + 1] & 0xff00001fu;
                if (branch != 0x54000001u && branch != 0x54000003u && branch != 0x5400000bu) continue;
                auto const dest = static_cast<int64_t>(j + 1) + signExt((p[j + 1] >> 5) & 0x7ffffu, 19);
                if (dest < 0 || static_cast<size_t>(dest) >= size / 4) continue;
                matches.emplace(fn, add->imm, static_cast<uint8_t>(imm));
            }
        }
    }
    if (matches.size() == 1)
        std::tie(std::ignore, ctx.out.levelChunkLoadStateOff, ctx.out.levelChunkStateLoadedVal) = *matches.begin();
}

void resolveEmptyClientChunk(ResolveContext& ctx, size_t stringCount, std::set<uintptr_t> const& refs) {
    auto const& img  = ctx.img;
    auto const  warn = [&](std::string reason) {
        ctx.out.notes.push_back("LevelChunk::mIsEmptyClientChunk (StructurePostProcess): " + reason);
#ifndef PLAYBACK_OFFLINE_ELF_LOADER
        playback::log::warn(game::activeContext(), ctx.out.notes.back());
#endif
    };
    if (stringCount != 1 || refs.size() != 2) {
        warn("expected 1 string and 2 xrefs, got " + std::to_string(stringCount) + " and "
             + std::to_string(refs.size()));
        return;
    }

    // Only one of the two users tests the chunk flags near entry, before the profiling scope.
    uintptr_t fn = 0, xref = 0;
    for (auto pc : refs) {
        auto const start = img.funcBounds(pc).first;
        if (pc - start >= 0x100) continue;
        if (xref) {
            warn("ambiguous near-entry xrefs");
            return;
        }
        fn   = start;
        xref = pc;
    }
    if (!xref) {
        warn("missing near-entry xref");
        return;
    }

    auto const [ins, n] = img.getInsns(fn, (xref - fn) / 4);
    std::vector<int32_t> matches;
    for (size_t i = 0; i + 1 < n; ++i) {
        auto const pc   = fn + i * 4;
        auto const call = decBBl(ins[i], pc);
        if (!call || !call->isBl) continue;

        // 26.4x+: BL getter; TBNZ w0, #0, skip. The getter reads a plain byte at [x0, x8].
        if (auto skip = decTbzBit0W(ins[i + 1], pc + 4, true); skip && skip->reg == 0 && skip->target > pc + 4) {
            auto const [leaf, count] = img.getInsns(img.resolveVeneer(call->target), 3);
            if (count != 3 || leaf[1] != 0x38686800u || leaf[2] != kInsnRet) continue; // ldrb w0, [x0, x8]; ret
            auto const mov = decMovzW(leaf[0]);
            if (mov && mov->rd == 8 && mov->imm16 >= 0x1000 && mov->imm16 <= 0x2000) matches.push_back(mov->imm16);
            continue;
        }

        // 26.1x-26.3x: store mIsClientGenerated in TLS, then test the flag two bytes later.
        if (i < 2 || i + 3 >= n) continue;
        auto const base      = decAddXUimmLsl12(ins[i - 2]);
        auto const generated = decLdrbUimm(ins[i - 1]);
        auto const store     = decStrbUimm(ins[i + 1]);
        auto const empty     = decLdrbUimm(ins[i + 2]);
        if (!base || base->imm != 1 || base->rn == 31 || base->rd == 31 || !generated || generated->rn != base->rd
            || generated->rt == 31 || generated->rt == base->rd || !store || store->rt != generated->rt
            || store->rn != 0 || store->off != 0 || !empty || empty->rn != base->rd || empty->rt == 31
            || empty->off != generated->off + 2)
            continue;
        auto const skip = ins[i + 3]; // cbnz wEmpty, skip
        if ((skip & 0xff00001fu) == (0x35000000u | empty->rt) && signExt((skip >> 5) & 0x7ffffu, 19) > 0)
            matches.push_back(0x1000 + empty->off);
    }
    if (matches.size() != 1) {
        warn("expected 1 flag read, got " + std::to_string(matches.size()));
        return;
    }
    ctx.out.levelChunkIsEmptyClientChunkOff = matches.front();
}

std::set<uintptr_t> resolveChunkReferences(ResolveContext& ctx) {
    auto const vt      = resolveChunkSourceSlots(ctx);
    auto       strings = ctx.img.findRodataCstrExactBatch({"deserialize SubChunkPacket", "StructurePostProcess"});
    ResolveContext::Addresses targets;
    std::set<uintptr_t> publishers;
    for (auto const& [va, name] : ctx.img.findRodataCstrSubstr("_sendQueuedChunk", 128)) {
        if (name.find("NetworkChunkPublisher") == std::string::npos) continue;
        RodataExactCache const cache{{name, {va}}};
        auto const tables = ctx.img.resolvePrimaryVtable(name, &cache, false);
        if (tables.size() != 1) continue;
        auto const& table = tables.front();
        targets.push_back(table.vtable);
        if (name.find("__func") != std::string::npos && table.slots.size() > 6) publishers.insert(table.slots[6]);
    }
    auto const lambdaCount = targets.size();
    if (vt) targets.push_back(vt);
    for (auto const& [key, vas] : strings) targets.insert(targets.end(), vas.begin(), vas.end());
    auto refs       = ctx.img.findAdrpAddXrefsBatch(targets);
    auto references = [&](std::string_view key) {
        std::set<uintptr_t> hits;
        for (auto va : strings[key]) {
            hits.insert(refs[va].begin(), refs[va].end());
        }
        return hits;
    };
    resolveDimensionSource(ctx, vt, refs[vt]);
    resolveEmptyClientChunk(ctx, strings["StructurePostProcess"].size(), references("StructurePostProcess"));
    std::set<uintptr_t> handlers;
    for (auto pc : references("deserialize SubChunkPacket")) handlers.insert(ctx.img.funcBounds(pc).first);
    resolveChunkManager(ctx, handlers);
    for (size_t i = 0; i < lambdaCount; ++i)
        for (auto pc : refs[targets[i]]) publishers.insert(ctx.img.funcBounds(pc).first);
    return publishers;
}

void resolveSubChunkLayout(ResolveContext& ctx) {
    auto& out             = ctx.out;
    auto const [words, n] = ctx.img.getInsns(out.subChunkStateGetVa, 2u);
    if (n == 2u && words[1] == kInsnRet) {
        if (auto ld = decLdrWUimm(words[0]); ld && !ld->rn && !ld->rt) out.subChunkStateOff = ld->off;
    }
    for (auto fn : {out.levelChunkDeserializeSubChunkVa, out.levelChunkGetSubChunkVa}) {
        if (!fn) continue;
        auto const [size, ins, count] = ctx.img.getFuncInsns(fn);
        ChunkAliases            self(0);
        std::array<int32_t, 32> fields{};
        std::array<bool, 32>    stride{};
        for (size_t i = 0; ins && i < count; ++i) {
            auto const w = ins[i];
            if (auto mz = decMovzW(w & 0x7FFFFFFFu))
                stride[mz->rd] = mz->imm16 == 0x68 || mz->imm16 == out.subChunkStride;
            if (auto ld = decLdrXUimm(w)) fields[ld->rt] = self.regs[ld->rn] ? ld->off : 0;
            if (auto ld = decLdpXSigned(w)) fields[ld->rt1] = self.regs[ld->rn] ? ld->off : 0;
            if (auto mv = decMovXReg(w)) {
                fields[mv->dst] = fields[mv->src];
                stride[mv->dst] = stride[mv->src];
            }
            if (arm64decode::isBl(w) || arm64decode::blrReg(w)) {
                std::fill_n(fields.begin(), 19, 0);
                std::fill_n(stride.begin(), 19, false);
            }
            // SMADDL/UMADDL or MADD: the vector begin pointer is the accumulator.
            if (((w & 0xFF608000u) == 0x9B200000u || (w & 0xFFE08000u) == 0x9B000000u)
                && (stride[(w >> 5) & 31u] || stride[(w >> 16) & 31u])) {
                auto const off = fields[(w >> 10) & 31u];
                if (off >= 0x100 && off <= 0x300) {
                    out.levelChunkSubChunksOff = off;
                    return;
                }
            }
            self.step(w);
        }
    }
    if (out.levelChunkSubChunksOff < 0 && out.subChunkStride <= 0 && out.levelChunkDeserializeSubChunkVa != 0) {
        auto const [size, ins, count] = ctx.img.getFuncInsns(out.levelChunkDeserializeSubChunkVa);
        (void)size;
        ChunkAliases                            self(0);
        std::array<int32_t, 32>                 fields{};
        std::array<int32_t, 32>                 strides{};
        std::set<std::pair<int32_t, int32_t>>   pairs;
        for (size_t i = 0; ins && i < count; ++i) {
            auto const w = ins[i];
            if (auto mz = decMovzW(w & 0x7FFFFFFFu); mz && mz->rd < 31u) {
                strides[mz->rd] = (mz->imm16 >= 0x38 && mz->imm16 <= 0x90 && (mz->imm16 % 8) == 0)
                                    ? static_cast<int32_t>(mz->imm16)
                                    : 0;
            }
            if (auto ld = decLdrXUimm(w)) fields[ld->rt] = self.regs[ld->rn] ? ld->off : 0;
            if (auto ld = decLdpXSigned(w)) fields[ld->rt1] = self.regs[ld->rn] ? ld->off : 0;
            if (auto mv = decMovXReg(w)) {
                fields[mv->dst]  = fields[mv->src];
                strides[mv->dst] = strides[mv->src];
            }
            if (arm64decode::isBl(w) || arm64decode::blrReg(w)) {
                std::fill_n(fields.begin(), 19, 0);
                std::fill_n(strides.begin(), 19, 0);
            }
            if ((w & 0xFF608000u) == 0x9B200000u || (w & 0xFFE08000u) == 0x9B000000u) {
                int32_t const s1  = strides[(w >> 5) & 31u];
                int32_t const s2  = strides[(w >> 16) & 31u];
                int32_t const st  = s2 > 0 ? s2 : s1;
                auto const    off = fields[(w >> 10) & 31u];
                if (st > 0 && off >= 0x100 && off <= 0x300) pairs.emplace(off, st);
            }
            self.step(w);
        }
        if (pairs.size() == 1u) {
            std::tie(out.levelChunkSubChunksOff, out.subChunkStride) = *pairs.begin();
        }
    }
}

struct ChunkFeatures {
    size_t            size = 0;
    std::set<int32_t> pointers, byteReads, byteWrites, calls, listHeads;
    bool              version9     = false;
    bool              biomeSize    = false;
    bool              limit256     = false;
    bool              limit255     = false;
    bool              heightOutput = false;
    bool              heightPlane512 = false;
    bool              neonSmax = false, neonSmin = false;
};

ChunkFeatures inspectChunkFunction(RuntimeImage const& img, uintptr_t fn) {
    ChunkFeatures f;
    auto const [size, ins, count] = img.getFuncInsns(fn, 4096u);
    f.size                        = size;
    ChunkAliases            self(0), output(2);
    std::set<std::pair<uint8_t, int32_t>> spills;
    std::array<int32_t, 32> fields{};
    auto                    heightAccess = [&](uint8_t base, int32_t off) {
        if (output.regs[base] && off >= 0x28 && off <= 0x128) f.heightOutput = true;
    };
    for (size_t i = 0; ins && i < count; ++i) {
        auto const w = ins[i];
        constexpr uint32_t loadBit = 1u << 22;
        auto mem = decStrXUimm(w & ~loadBit);
        if (!mem) mem = decSturX(w & ~loadBit);
        bool handledSelfSpill = false;
        if (mem && (mem->rn == 29 || mem->rn == 31)) {
            auto const slot = std::pair{mem->rn, mem->off};
            if (w & loadBit) {
                if (mem->rt != 31) self.regs[mem->rt] = spills.contains(slot);
                handledSelfSpill = true;
            } else if (self.regs[mem->rt]) {
                spills.insert(slot);
            } else {
                spills.erase(slot);
            }
        }
        if (auto ld = decLdrXUimm(w)) {
            if (self.regs[ld->rn]) f.pointers.insert(ld->off);
            if (!ld->off && fields[ld->rn] >= 0x1000 && fields[ld->rn] <= 0x1800) f.listHeads.insert(fields[ld->rn]);
            fields[ld->rt] = self.regs[ld->rn] ? ld->off : 0;
        }
        if (auto ld = decLdpXSigned(w); ld && self.regs[ld->rn]) {
            f.pointers.insert(ld->off);
            f.pointers.insert(ld->off + 8);
            fields[ld->rt1] = ld->off;
            fields[ld->rt2] = ld->off + 8;
        }
        if (auto mv = decMovXReg(w)) fields[mv->dst] = fields[mv->src];
        if (arm64decode::isBl(w) || arm64decode::blrReg(w)) {
            std::fill_n(fields.begin(), 19, 0);
        }
        if (auto ld = decLdrbUimm(w); ld && self.regs[ld->rn]) f.byteReads.insert(ld->off);
        if (auto st = decStrbUimm(w)) {
            if (self.regs[st->rn]) f.byteWrites.insert(st->off);
            if (st->off == 0x100) f.limit256 = true;
            heightAccess(st->rn, st->off);
        }
        if (auto add = decAddXUimm(w)) {
            heightAccess(add->rn, add->imm);
            if (self.regs[add->rn] && add->imm > 0 && add->imm < 0x2000) f.pointers.insert(add->imm);
        }
        if ((w & 0xFFE00C00u) == 0x3C800C00u) // STR Q, pre-index writeback preserves the output alias
            heightAccess((w >> 5) & 31u, static_cast<int32_t>(signExt((w >> 12) & 0x1ffu, 9)));
        // The 16x16 loop reads the second plane with LDRH at 256 * sizeof(uint16_t).
        if ((w & 0xFFC00000u) == 0x79400000u && ((w >> 10) & 0xfffu) * 2u == 0x200u)
            f.heightPlane512 = true;
        if ((w & 0xFFC00000u) == 0x79000000u) // STRH, scaled unsigned offset
            heightAccess((w >> 5) & 31u, ((w >> 10) & 0xfffu) * 2u);
        if ((w & 0xFFF00C00u) == 0x38000000u) // STURB, nonnegative signed offset
            heightAccess((w >> 5) & 31u, (w >> 12) & 0xffu);
        if (auto mz = decMovzW(w & 0x7FFFFFFFu)) {
            if (mz->rd == 1 && mz->imm16 == 9 && !(w >> 31)) f.version9 = true;
            if (mz->rd == 2 && mz->imm16 == 0x200) f.biomeSize = true;
            if (mz->imm16 == 0x100) f.limit256 = true;
            if (mz->imm16 == 0xff) f.limit255 = true;
        }
        if ((w & 0x7FFFFC1Fu) == 0x7104001Fu) f.limit256 = true; // cmp Wn/Xn, #256
        if ((w & 0x7FFFFC1Fu) == 0x7103FC1Fu) f.limit255 = true;
        if (auto slot = virtualSlot(ins, i); slot >= 0) f.calls.insert(slot * 8);
        auto const op = w & 0xFFE0FC00u;
        if (op == 0x4E606400u) f.neonSmax = true;
        if (op == 0x4E606C00u) f.neonSmin = true;
        if (!handledSelfSpill) self.step(w);
        output.step(w);
    }
    if (f.listHeads.empty() && f.calls.count(0x18)) {
        for (auto off : f.pointers) {
            if (off >= 0x1000 && off <= 0x1800) f.listHeads.insert(off);
        }
    }
    return f;
}

void resolveInlinedSubChunkState(ResolveContext& ctx) {
    auto& out = ctx.out;
    if (out.subChunkStateOff >= 0) return;
    for (auto fn : {out.levelChunkDeserializeSubChunkVa, out.subChunkDeserializeVa}) {
        if (!fn) continue;
        auto const [size, ins, count] = ctx.img.getFuncInsns(fn, 4096u);
        (void)size;
        ChunkAliases                          self(0);
        std::set<std::pair<uint8_t, int32_t>> spills;
        std::set<int32_t>                     states;
        for (size_t i = 0; ins && i < count; ++i) {
            auto const w = ins[i];
            if (auto ld = decLdrWUimm(w); ld && self.regs[ld->rn] && ld->rt != 31 && ld->off > 0 && ld->off < 0x80) {
                // SUBS WZR, Wt, #4 (CMP Wt, #4).
                auto const cmp = 0x7100101Fu | (static_cast<uint32_t>(ld->rt) << 5);
                for (size_t j = i + 1; j < count && j <= i + 4; ++j) {
                    if (ins[j] == cmp) {
                        states.insert(ld->off);
                        break;
                    }
                    if (arm64decode::isBl(ins[j]) || arm64decode::blrReg(ins[j]) || (ins[j] & 31u) == ld->rt) break;
                }
            }

            // LDR/LDUR share STR/STUR's addressing modes and differ by the load bit.
            constexpr uint32_t loadBit = 1u << 22;
            auto mem = decStrXUimm(w & ~loadBit);
            if (!mem) mem = decSturX(w & ~loadBit);
            if (mem && (mem->rn == 29 || mem->rn == 31)) {
                auto const slot = std::pair{mem->rn, mem->off};
                if (w & loadBit) {
                    if (mem->rt != 31) self.regs[mem->rt] = spills.contains(slot);
                } else if (self.regs[mem->rt]) {
                    spills.insert(slot);
                } else {
                    spills.erase(slot);
                }
            } else if (mem && (w & loadBit)) {
                self.regs[mem->rt] = false;
            } else if (auto mv = decMovWReg(w)) {
                self.regs[mv->dst] = false;
            } else {
                self.step(w);
            }
        }
        if (states.size() == 1u) {
            out.subChunkStateOff = *states.begin();
            return;
        }
    }
}

std::optional<std::pair<uint8_t, uintptr_t>> decAdr(uint32_t w, uintptr_t pc) noexcept {
    if ((w & 0x9F000000u) != 0x10000000u) return std::nullopt;
    uint32_t const immlo = (w >> 29) & 3u;
    uint32_t const immhi = (w >> 5) & 0x7FFFFu;
    int64_t const  imm   = signExt((immhi << 2) | immlo, 21);
    return std::pair{static_cast<uint8_t>(w & 31u), static_cast<uintptr_t>(static_cast<int64_t>(pc) + imm)};
}

void collectSubChunkNetworkBlockWriteCbs(RuntimeImage const& img, uintptr_t fn, std::set<uintptr_t>& outCbs) {
    auto const [size, ins, count] = img.getFuncInsns(fn, 2048u);
    (void)size;
    if (!ins) return;
    std::array<uintptr_t, 32> page{};
    std::array<bool, 32>      hasPage{};
    std::array<uintptr_t, 32> addr{};
    std::array<bool, 32>      hasAddr{};
    for (size_t i = 0; i < count; ++i) {
        uint32_t const  w  = ins[i];
        uintptr_t const pc = fn + i * 4u;
        if (auto ad = decAdr(w, pc); ad && ad->first < 31u) {
            addr[ad->first]    = ad->second;
            hasAddr[ad->first] = true;
            hasPage[ad->first] = false;
            continue;
        }
        if (auto ap = decAdrp(w, pc); ap && ap->rd < 31u) {
            page[ap->rd]    = ap->page;
            hasPage[ap->rd] = true;
            hasAddr[ap->rd] = false;
            continue;
        }
        if (auto add = decAddXUimm(w); add && add->rd < 31u) {
            if (add->rn < 31u && hasPage[add->rn]) {
                addr[add->rd]    = page[add->rn] + static_cast<uintptr_t>(add->imm);
                hasAddr[add->rd] = true;
            } else {
                hasAddr[add->rd] = false;
            }
            hasPage[add->rd] = false;
            continue;
        }
        if (auto mv = decMovXReg(w); mv && mv->dst < 31u) {
            addr[mv->dst]    = addr[mv->src];
            hasAddr[mv->dst] = hasAddr[mv->src];
            page[mv->dst]    = page[mv->src];
            hasPage[mv->dst] = hasPage[mv->src];
            continue;
        }
        if (arm64decode::isBl(w) || arm64decode::blrReg(w)) {
            std::fill_n(hasPage.begin(), 19, false);
            std::fill_n(hasAddr.begin(), 19, false);
            continue;
        }
        // orr w1, wRn, w0, lsl #1 (network storage header: (bitsPerBlock << 1) | 1)
        if ((w & 0xFFFFFC1Fu) == 0x2A000401u) {
            bool hasWriteCall = false;
            for (size_t k = i + 1u; k < count && k <= i + 16u; ++k) {
                int const slot = virtualSlot(ins, k);
                if (slot >= 0 && (slot * 8 == 0x80 || slot * 8 == 0x88)) {
                    hasWriteCall = true;
                    break;
                }
            }
            if (hasWriteCall) {
                size_t const lo = i > 16u ? i - 16u : 0u;
                for (size_t k = i; k-- > lo;) {
                    uint32_t const wk = ins[k];
                    uint8_t        rt = 31u;
                    if ((wk & 0xFFC003E0u) == 0xA90003E0u) { // stp Xt1, Xt2, [sp, #imm]
                        rt = static_cast<uint8_t>(wk & 31u);
                    } else if (auto st = decStrXUimm(wk); st && st->rn == 31u) {
                        rt = st->rt;
                    }
                    if (rt < 31u && hasAddr[rt]) {
                        uintptr_t const cb = img.resolveVeneer(addr[rt]);
                        if (img.isText(cb) && !img.isPltStub(cb)) {
                            outCbs.insert(cb);
                            break;
                        }
                    }
                }
            }
        }
        if (decLdrXUimm(w) || decLdrWUimm(w) || decLdrbUimm(w) || decMovzW(w)) {
            uint8_t const rd = static_cast<uint8_t>(w & 31u);
            if (rd < 31u) hasPage[rd] = hasAddr[rd] = false;
        } else if (auto ldp = decLdpXSigned(w)) {
            if (ldp->rt1 < 31u) hasPage[ldp->rt1] = hasAddr[ldp->rt1] = false;
            if (ldp->rt2 < 31u) hasPage[ldp->rt2] = hasAddr[ldp->rt2] = false;
        }
    }
}

void resolveInlinedPlaceholderBlock(ResolveContext& ctx) {
    auto&       out = ctx.out;
    auto const& img = ctx.img;
    if (out.subChunkIsPlaceHolderVa != 0 || !out.levelChunkDeserializeSubChunkVa) return;
    auto const [size, ins, count] = img.getFuncInsns(out.levelChunkDeserializeSubChunkVa, 1024u);
    (void)size;
    if (!ins) return;

    std::set<std::tuple<uintptr_t, uintptr_t, uintptr_t, int32_t>> cands;
    std::array<uintptr_t, 32>                                      page{};
    std::array<bool, 32>                                           hasPage{};
    std::array<uintptr_t, 32>                                      addr{};
    std::array<bool, 32>                                           hasAddr{};
    bool                                                           w2IsOne = false;

    for (size_t i = 0; i < count; ++i) {
        uint32_t const  w  = ins[i];
        uintptr_t const pc = out.levelChunkDeserializeSubChunkVa + i * 4u;
        if (auto ap = decAdrp(w, pc); ap && ap->rd < 31u) {
            page[ap->rd]    = ap->page;
            hasPage[ap->rd] = true;
            hasAddr[ap->rd] = false;
            if (ap->rd == 2u) w2IsOne = false;
            continue;
        }
        if (auto add = decAddXUimm(w); add && add->rd < 31u) {
            if (add->rn < 31u && hasPage[add->rn]) {
                addr[add->rd]    = page[add->rn] + static_cast<uintptr_t>(add->imm);
                hasAddr[add->rd] = true;
            } else {
                hasAddr[add->rd] = false;
            }
            hasPage[add->rd] = false;
            if (add->rd == 2u) w2IsOne = false;
            continue;
        }
        if (w == 0x52800022u) { // mov w2, #1
            w2IsOne    = true;
            hasPage[2] = hasAddr[2] = false;
            continue;
        }
        if (auto br = decBBl(w, pc); br && br->isBl) {
            uintptr_t const target = img.resolveVeneer(br->target);
            if (w2IsOne && hasAddr[0] && hasAddr[1] && ctx.concreteEntry(target)
                && img.isReadableAddr(addr[0], sizeof(uintptr_t)) && !img.isText(addr[0])
                && img.isReadableAddr(addr[1], sizeof(uintptr_t)) && !img.isText(addr[1])) {
                std::array<int32_t, 32> layerOff{};
                std::set<int32_t>       layerOffs;
                int                     vt10Calls = 0;
                for (size_t k = i + 1u; k < count && k <= i + 24u && vt10Calls < 2; ++k) {
                    uint32_t const wk = ins[k];
                    if (arm64decode::isBl(wk) || wk == kInsnRet) break;
                    if (auto mv = decMovXReg(wk); mv && mv->dst < 31u) {
                        layerOff[mv->dst] = layerOff[mv->src];
                        continue;
                    }
                    if (auto ld = decLdrXUimm(wk); ld && ld->rt < 31u) {
                        int32_t const objOff = ld->rn < 31u ? layerOff[ld->rn] : 0;
                        if (ld->off == 0 && objOff > 0) {
                            // Verify ldr Xfn, [Xvt, #0x10] followed by blr Xfn.
                            bool matchedVt10 = false;
                            for (size_t m = k + 1u; m < count && m <= k + 4u; ++m) {
                                auto const ldFn = decLdrXUimm(ins[m]);
                                if (!ldFn || ldFn->rn != ld->rt || ldFn->off != 0x10) continue;
                                for (size_t n = m + 1u; n < count && n <= m + 2u; ++n) {
                                    auto const call = decBrBlr(ins[n]);
                                    if (call && call->isBlr && call->rn == ldFn->rt) {
                                        matchedVt10 = true;
                                        break;
                                    }
                                }
                                if (matchedVt10) break;
                            }
                            if (matchedVt10) {
                                layerOffs.insert(objOff);
                                ++vt10Calls;
                            }
                        }
                        if (ld->rn != 29u && ld->rn != 31u && ld->off >= 0x20 && ld->off <= 0x58) {
                            layerOff[ld->rt] = ld->off;
                        } else {
                            layerOff[ld->rt] = 0;
                        }
                        continue;
                    }
                    if (arm64decode::blrReg(wk)) {
                        std::fill_n(layerOff.begin(), 19, 0);
                    }
                }
                if (vt10Calls == 2 && layerOffs.size() == 2u) {
                    int32_t const lo = *layerOffs.begin();
                    int32_t const hi = *std::next(layerOffs.begin());
                    if (hi == lo + 8) cands.emplace(target, addr[0], addr[1], lo);
                }
            }
            std::fill_n(hasPage.begin(), 19, false);
            std::fill_n(hasAddr.begin(), 19, false);
            w2IsOne = false;
            continue;
        }
        if (arm64decode::blrReg(w)) {
            std::fill_n(hasPage.begin(), 19, false);
            std::fill_n(hasAddr.begin(), 19, false);
            w2IsOne = false;
        } else if (auto mv = decMovXReg(w); mv && mv->dst < 31u) {
            addr[mv->dst]    = addr[mv->src];
            hasAddr[mv->dst] = hasAddr[mv->src];
            page[mv->dst]    = page[mv->src];
            hasPage[mv->dst] = hasPage[mv->src];
            if (mv->dst == 2u) w2IsOne = false;
        } else if (decLdrXUimm(w) || decLdrWUimm(w) || decLdrbUimm(w) || decMovzW(w)) {
            uint8_t const rd = static_cast<uint8_t>(w & 31u);
            if (rd < 31u) {
                hasPage[rd] = hasAddr[rd] = false;
                if (rd == 2u) w2IsOne = false;
            }
        }
    }
    if (cands.size() == 1u) {
        int32_t blocksOff = -1;
        std::tie(out.placeholderBlockLookupVa, out.placeholderBlockRegVa, out.placeholderBlockNameVa, blocksOff) =
            *cands.begin();
        if (out.subChunkBlocksOff < 0) out.subChunkBlocksOff = blocksOff;
    }
}

void resolveSubChunkCodec(ResolveContext& ctx) {
    auto&       out = ctx.out;
    auto const& img = ctx.img;
    if (auto const tables = img.resolvePrimaryVtable("16VarIntDataOutput"); tables.size() == 1u) {
        out.vtableVarIntDataOutput = tables.front().vtable;
    }
    if (!out.levelChunkDeserializeSubChunkVa) return;
    std::set<std::pair<uintptr_t, int32_t>>             placeholders, readers;
    std::set<std::tuple<uintptr_t, uintptr_t, int32_t>> codecs;
    for (auto call : chunkCalls(img, out.levelChunkDeserializeSubChunkVa)) {
        auto const fn = call.target;
        if (!ctx.concreteEntry(fn)) continue;
        auto const f = inspectChunkFunction(img, fn);
        if (f.size <= 0x100u && f.calls.count(0x10)) {
            for (auto off : f.pointers) {
                if (off >= 0x20 && off <= 0x50 && f.pointers.count(off + 8)) placeholders.emplace(fn, off);
            }
        }
        if (f.size < 0x400u) continue;
        for (auto off : f.byteWrites) {
            if (off >= 0x50 && off <= 0x67) readers.emplace(fn, off);
        }
    }
    if (placeholders.size() == 1u) {
        std::tie(out.subChunkIsPlaceHolderVa, out.subChunkBlocksOff) = *placeholders.begin();
        auto const next = img.funcBounds(out.subChunkIsPlaceHolderVa).second;
        if (ctx.concreteEntry(next)) {
            auto const f = inspectChunkFunction(img, next);
            if (f.size <= 0xc0u && f.calls.count(0x10) && f.pointers.count(out.subChunkBlocksOff))
                out.subChunkIsUniformVa = next;
        }
    } else {
        resolveInlinedPlaceholderBlock(ctx);
    }
    for (auto [reader, off] : readers) {
        for (auto end = reader; end >= img.textRange.start + 4u;) {
            auto const prev = img.funcBounds(end - 4u).first;
            if (prev >= end || (end != reader && reader - prev > 0x400u) || !img.isText(prev)) break;
            auto const f = inspectChunkFunction(img, prev);
            if (f.version9 && f.byteReads.count(off)
                && (f.calls.count(0x80) || f.calls.count(0x88) || f.calls.count(0x90))) {
                if (out.subChunkBlocksOff >= 0) {
                    if (f.pointers.count(out.subChunkBlocksOff) || f.pointers.count(out.subChunkBlocksOff + 8))
                        codecs.emplace(prev, reader, off);
                } else {
                    for (auto p : f.pointers) {
                        if (p >= 0x20 && p <= 0x50 && f.pointers.count(p + 8)) {
                            codecs.emplace(prev, reader, off);
                            break;
                        }
                    }
                }
            }
            end = prev;
        }
    }
    if (codecs.size() == 1u) {
        std::tie(out.subChunkSerializeVa, out.subChunkDeserializeVa, out.subChunkAbsoluteIndexOff) = *codecs.begin();
        if (out.subChunkBlocksOff < 0) {
            auto const f = inspectChunkFunction(img, out.subChunkSerializeVa);
            std::set<int32_t> blockOffs;
            for (auto p : f.pointers) {
                if (p >= 0x20 && p <= 0x50 && f.pointers.count(p + 8)) blockOffs.insert(p);
            }
            if (blockOffs.size() == 1u) out.subChunkBlocksOff = *blockOffs.begin();
        }
    } else if (readers.size() == 1u) {
        std::tie(out.subChunkDeserializeVa, out.subChunkAbsoluteIndexOff) = *readers.begin();
    }
    if (out.subChunkSerializeVa != 0) {
        std::set<uintptr_t> netCbs;
        collectSubChunkNetworkBlockWriteCbs(img, out.subChunkSerializeVa, netCbs);
        if (netCbs.size() == 1u) out.subChunkNetworkBlockWriteCbVa = *netCbs.begin();
    }
}

void resolveChunkPacketCalls(ResolveContext& ctx, std::set<uintptr_t> publishers) {
    auto&       out     = ctx.out;
    auto const& img     = ctx.img;
    auto const  callers = img.findBranchCallersBatch(
        {out.levelChunkDeserializeSubChunkVa, out.levelChunkDeserializeBiomesVa, out.subChunkSerializeVa}
    );
    std::set<uintptr_t> handlers, builders, recompute, populate, partial;
    for (auto const& [target, hits] : callers) {
        auto& functions = target == out.subChunkSerializeVa ? builders : handlers;
        for (auto hit : hits) {
            if (hit.isBl) functions.insert(img.funcBounds(hit.pc).first);
        }
    }
    std::unordered_map<uintptr_t, ChunkFeatures> cache;
    auto                                         features = [&](uintptr_t fn) -> ChunkFeatures const& {
        auto [it, inserted] = cache.try_emplace(fn);
        if (inserted) it->second = inspectChunkFunction(img, fn);
        return it->second;
    };
    for (auto fn : handlers) {
        for (auto call : chunkCalls(img, fn)) {
            if (img.funcSize(call.target) < 0x400u) continue;
            auto const& f = features(call.target);
            if (f.neonSmax || f.neonSmin) recompute.insert(call.target);
        }
    }
    auto const anchor =
        out.levelChunkDeserializeSubChunkVa ? out.levelChunkDeserializeSubChunkVa : out.levelChunkDeserializeBiomesVa;
    if (recompute.size() != 1u && img.isText(anchor)) {
        recompute.clear();
        auto const lo = anchor - std::min<uintptr_t>(anchor - img.textRange.start, 0x30000u);
        auto const hi = std::min(img.textRange.end, anchor + 0x30000u);
        for (auto pc = lo; pc <= hi && pc < img.textRange.end;) {
            auto const [fn, end] = img.funcBounds(pc);
            if (end <= pc) {
                pc += 4u;
                continue;
            }
            if (fn >= lo && fn <= hi && img.funcSize(fn) >= 0x400u) {
                auto const& f = features(fn);
                if (f.neonSmax && f.neonSmin) recompute.insert(fn);
            }
            pc = end;
        }
    }
    if (recompute.size() == 1u) out.levelChunkRecomputeHeightMapVa = *recompute.begin();

    std::set<std::tuple<uintptr_t, uintptr_t, uintptr_t, int32_t>> sequences;
    std::set<uintptr_t>                                            otherCalls;
    auto collectSequences = [&](std::set<uintptr_t> const& fns, bool requireSerialize) {
        for (auto fn : fns) {
            auto const calls       = chunkCalls(img, fn);
            uintptr_t  serializePc = 0;
            bool       wholeChunk  = false;
            for (size_t i = 0; i + 2u < calls.size(); ++i) {
                if (requireSerialize) {
                    if (calls[i].target == out.subChunkSerializeVa) {
                        serializePc = calls[i].pc;
                        continue;
                    }
                    if (!serializePc || calls[i].pc - serializePc > 0x240u) continue;
                }
                auto const& biomes = features(calls[i].target);
                if (!biomes.calls.count(0x30)) continue;
                if (!(biomes.biomeSize || biomes.limit255)
                    && (!biomes.calls.count(0x88) || biomes.byteReads.lower_bound(0x800) == biomes.byteReads.end()))
                    continue;
                uintptr_t const basePc = requireSerialize ? serializePc : calls[i].pc;
                for (size_t j = i + 1u; j <= i + 4u && j + 1u < calls.size(); ++j) {
                    if (calls[j].pc - basePc > 0x240u) break;
                    auto const& border = features(calls[j].target);
                    if (!border.calls.count(0x30)) continue;
                    if (!border.limit256 && img.funcBounds(calls[i].target).second != calls[j].target) continue;
                    auto const [ins, count] = img.getInsns(calls[j].pc + 4u, 3u);
                    bool testsResult        = false;
                    for (size_t n = 0; n < count; ++n) {
                        if ((ins[n] & 0x7EF8001Fu) == 0x36000000u || (ins[n] & 0x7E00001Fu) == 0x34000000u)
                            testsResult = true;
                    }
                    if (!testsResult) continue;
                    for (size_t k = j + 1u; k <= j + 4u && k < calls.size(); ++k) {
                        if (calls[k].pc - basePc > 0x240u) break;
                        auto const& entities = features(calls[k].target);
                        if (!entities.calls.count(0x18)) continue;
                        for (auto head : entities.listHeads) {
                            sequences.emplace(calls[i].target, calls[j].target, calls[k].target, head);
                            wholeChunk = true;
                        }
                    }
                }
            }
            if (wholeChunk) {
                publishers.insert(fn);
            } else if (requireSerialize) {
                for (auto call : calls) otherCalls.insert(call.target);
            }
        }
    };
    collectSequences(builders, true);
    if (sequences.empty()) collectSequences(publishers, false);
    resolveChunkLoadState(ctx, publishers);
    int32_t listHead = -1;
    if (sequences.size() == 1u) {
        std::tie(
            out.levelChunkSerializeBiomesVa,
            out.levelChunkSerializeBorderBlocksVa,
            out.levelChunkSerializeBlockEntitiesVa,
            listHead
        )                              = *sequences.begin();
        out.levelChunkBlockEntitiesOff = listHead - 0x18;
        auto const next                = img.funcBounds(out.levelChunkSerializeBlockEntitiesVa).second;
        if (ctx.concreteEntry(next) && features(next).calls.count(0x18)) otherCalls.insert(next);
    } else if (sequences.empty()) {
        // Pre-1.26.40 builds inline LevelChunk::serializeBiomes into the NetworkChunkPublisher lambda
        // closure ($_1) and call serializeBorderBlocks -> serializeBlockEntities directly in _sendQueuedChunk.
        std::set<uintptr_t>                                   biomesClosures;
        std::set<std::tuple<uintptr_t, uintptr_t, int32_t>>   borderEntityPairs;
        for (auto fn : publishers) {
            if (!ctx.concreteEntry(fn)) continue;
            auto const& f = features(fn);
            if (f.size >= 0x80u && f.size <= 0x300u && !f.version9 && f.biomeSize && f.limit255 && f.calls.count(0x30)
                && (f.calls.count(0x80) || f.calls.count(0x88))) {
                auto const [csz, cins, ccnt] = img.getFuncInsns(fn, 256u);
                (void)csz;
                bool loadsCapture = false;
                bool tailWrite50  = false;
                for (size_t i = 0; cins && i < ccnt; ++i) {
                    if (auto ld = decLdrXUimm(cins[i]); ld && ld->rn == 0u && ld->off == 8) loadsCapture = true;
                    if (auto br = decBrBlr(cins[i]); br && !br->isBlr && virtualSlot(cins, i) * 8 == 0x50)
                        tailWrite50 = true;
                }
                if (loadsCapture && tailWrite50) biomesClosures.insert(fn);
            }
            auto const calls = chunkCalls(img, fn);
            for (size_t j = 0; j + 1u < calls.size(); ++j) {
                auto const& border = features(calls[j].target);
                if (!border.calls.count(0x30) || !border.limit256) continue;
                auto const [ins, count] = img.getInsns(calls[j].pc + 4u, 3u);
                bool testsResult        = false;
                for (size_t n = 0; n < count; ++n) {
                    if ((ins[n] & 0x7EF8001Fu) == 0x36000000u || (ins[n] & 0x7E00001Fu) == 0x34000000u)
                        testsResult = true;
                }
                if (!testsResult) continue;
                for (size_t k = j + 1u; k <= j + 4u && k < calls.size(); ++k) {
                    if (calls[k].pc - calls[j].pc > 0x240u) break;
                    auto const& entities = features(calls[k].target);
                    if (!entities.calls.count(0x18)) continue;
                    for (auto head : entities.listHeads) {
                        borderEntityPairs.emplace(calls[j].target, calls[k].target, head);
                    }
                }
            }
        }
        if (biomesClosures.size() == 1u) {
            out.levelChunkSerializeBiomesVa        = *biomesClosures.begin();
            out.levelChunkSerializeBiomesIsClosure = true;
        }
        if (borderEntityPairs.size() == 1u) {
            std::tie(out.levelChunkSerializeBorderBlocksVa, out.levelChunkSerializeBlockEntitiesVa, listHead) =
                *borderEntityPairs.begin();
            out.levelChunkBlockEntitiesOff = listHead - 0x18;
            auto const next                = img.funcBounds(out.levelChunkSerializeBlockEntitiesVa).second;
            if (ctx.concreteEntry(next) && features(next).calls.count(0x18)) otherCalls.insert(next);
        }
    }
    auto const matchesPopulate = [&](ChunkFeatures const& f) {
        return f.pointers.count(0x30) && f.pointers.count(out.levelChunkSubChunksOff)
            && (f.limit256 || f.heightPlane512) && f.heightOutput;
    };
    for (auto fn : otherCalls) {
        auto const& f = features(fn);
        if (fn != out.levelChunkSerializeBlockEntitiesVa && f.listHeads.count(listHead)) partial.insert(fn);
        if (matchesPopulate(f)) populate.insert(fn);
    }
    if (populate.empty() && out.levelChunkRecomputeHeightMapVa != 0 && out.levelChunkSubChunksOff >= 0) {
        auto const end = std::min(img.textRange.end, out.levelChunkRecomputeHeightMapVa + 0x30000u);
        for (auto pc = out.levelChunkRecomputeHeightMapVa; pc < end;) {
            auto const next = img.funcBounds(pc).second;
            if (next <= pc) break;
            if (next - pc >= 0x100 && next - pc <= 0x800) {
                if (matchesPopulate(features(pc))) populate.insert(pc);
            }
            pc = next;
        }
    }
    if (partial.size() == 1u) out.levelChunkSerializeSubChunkBlockEntitiesVa = *partial.begin();
    if (populate.size() == 1u) out.levelChunkPopulateHeightMapVa = *populate.begin();
    std::set<uintptr_t> heightMapFns;
    if (out.levelChunkPopulateHeightMapVa != 0) {
        heightMapFns.insert(out.levelChunkPopulateHeightMapVa);
    } else if (out.levelChunkSerializeSubChunkBlockEntitiesVa != 0) {
        for (auto const& [target, hits] : img.findBranchCallersBatch({out.levelChunkSerializeSubChunkBlockEntitiesVa})) {
            (void)target;
            for (auto const& hit : hits) {
                if (!hit.isBl) continue;
                uintptr_t const cfn = img.funcBounds(hit.pc).first;
                if (ctx.concreteEntry(cfn)) heightMapFns.insert(cfn);
            }
        }
    }
    if (!heightMapFns.empty()) {
        std::set<int32_t> heightMapOffs;
        for (auto cfn : heightMapFns) {
            auto const [csz, cins, ccnt] = img.getFuncInsns(cfn, 4096u);
            (void)csz;
            for (size_t i = 0; cins && i < ccnt; ++i) {
                uint32_t const w = cins[i];
                // Second plane heightmap load: ldrh wt, [xBase, #0x200]
                if ((w & 0xFFC00000u) != 0x79400000u || ((w >> 10) & 0xFFFu) * 2u != 0x200u) continue;
                bool hasSxth = false;
                bool hasCmpF = false;
                for (size_t k = i + 1u; k < ccnt && k <= i + 6u; ++k) {
                    if ((cins[k] & 0xFFFFFC00u) == 0x13003C00u) hasSxth = true;
                    // Compare full imm12 (Arm64Decode::decCmpWImm masks out imm12 with 0xFFC0001F).
                    if ((cins[k] & 0xFFFFFC1Fu) == (0x7100001Fu | (0xFu << 10))) hasCmpF = true;
                }
                if (!hasSxth || !hasCmpF) continue;
                uint8_t      cur = static_cast<uint8_t>((w >> 5) & 31u);
                size_t const lo  = i > 48u ? i - 48u : 0u;
                for (size_t k = i; k-- > lo;) {
                    uint32_t const wk = cins[k];
                    if (arm64decode::isBl(wk) || arm64decode::blrReg(wk) || wk == kInsnRet) break;
                    if (auto mv = decMovXReg(wk); mv && mv->dst == cur) {
                        cur = mv->src;
                        continue;
                    }
                    if (auto add = decAddXUimm(wk); add && add->rd == cur) {
                        if (add->rn == cur) continue;
                        if (add->rn != 29u && add->rn != 31u && add->imm >= 0x400 && add->imm <= 0x1800
                            && (add->imm & 1) == 0) {
                            heightMapOffs.insert(add->imm);
                        }
                        break;
                    }
                }
            }
        }
        if (heightMapOffs.size() == 1u) out.levelChunkHeightMapOff = *heightMapOffs.begin();
    }
    if (out.subChunkNetworkBlockWriteCbVa == 0) {
        std::set<uintptr_t> netCbs;
        for (auto fn : publishers) {
            if (ctx.concreteEntry(fn) && features(fn).version9) collectSubChunkNetworkBlockWriteCbs(img, fn, netCbs);
        }
        if (netCbs.size() == 1u) out.subChunkNetworkBlockWriteCbVa = *netCbs.begin();
    }
}

} // namespace

void resolveSubChunkAndLevelChunkAnchors(ResolveContext& ctx) {
    auto& img = ctx.img;
    auto& out = ctx.out;

    // A5.4b) SubChunk reset & LevelChunk deserializers
    {
        auto const resolveSubChunkResetLights = [&] {
            std::set<uintptr_t> centers{out.subChunkStateGetVa};
            if (!out.subChunkStateGetVa) centers = {out.subChunkSerializeVa, out.subChunkDeserializeVa};
            centers.erase(0);
            if (centers.empty()) {
                out.notes.push_back("SubChunk::resetLights skipped: state getter and codecs unresolved");
                return;
            }
            uintptr_t const memsetPlt = img.findPltStubBySymbol("memset");
            // Overlapping codec windows must not count the same memset twice.
            std::unordered_map<uintptr_t, std::set<uintptr_t>> resetLightHits;
            for (auto center : centers) {
                if (!img.isText(center)) continue;
                auto const scanLo = center - std::min<uintptr_t>(center - img.textRange.start, 0x20000u);
                auto const scanHi = std::min(img.textRange.end, center + 0x20000u);
                auto const*  words = reinterpret_cast<uint32_t const*>(scanLo);
                size_t const count = static_cast<size_t>((scanHi - scanLo) / 4u);
                for (size_t i = 0u; i + 4u < count; ++i) {
                    // mov w1, #0xff (0x52801fe1); mov w2, #0x800 (0x52810002)
                    if (words[i] != 0x52801FE1u || words[i + 1u] != 0x52810002u) continue;
                    bool callsMemset = false;
                    for (size_t k = 2u; k <= 8u && i + k < count; ++k) {
                        if (words[i + k] == kInsnRet || arm64decode::blrReg(words[i + k])) break;
                        uintptr_t const bpc = scanLo + (i + k) * 4u;
                        auto const      br  = decBBl(words[i + k], bpc);
                        if (!br) continue;
                        uintptr_t const tgt = img.resolveVeneer(br->target);
                        if ((memsetPlt != 0 && tgt == memsetPlt) || (memsetPlt == 0 && img.isPltStub(tgt))) {
                            callsMemset = true;
                            break;
                        }
                        break;
                    }
                    if (!callsMemset) continue;
                    uintptr_t const fn = img.funcBounds(scanLo + i * 4u).first;
                    if (img.isText(fn) && !img.isPltStub(fn)) {
                        resetLightHits[fn].insert(scanLo + i * 4u);
                    }
                }
            }

            std::vector<uintptr_t> rlCands;
            for (auto const& [fn, hits] : resetLightHits) {
                if (hits.size() < 2) continue;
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

                uintptr_t const rlLo = out.subChunkResetLightsVa
                                     - std::min<uintptr_t>(out.subChunkResetLightsVa - img.textRange.start, 0x20000u);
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
                        if (auto const st = decStrXUimm(cIns[j]); st && st->rt == 31u && st->off == 0x38)
                            hasStrXzr38 = true;
                        if (auto const lb = decLdrbUimm(cIns[j]); lb && lb->rn == 0u && lb->off >= 0x4c && lb->off <= 0x68) {
                            hasLdrbOff64 = true;
                        }
                    }
                    if (hasCbzX1 && hasStrXzr38) {
                        resetCands.insert(cfn);
                    } else if (hasLdrbOff64) {
                        uniformCands.insert(cfn);
                    }
                }
                if (uniformCands.empty() && callers.size() == 2u && resetCands.size() == 1u) {
                    for (uintptr_t cfn : callers) {
                        if (!resetCands.count(cfn)) uniformCands.insert(cfn);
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
        };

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
            std::set<uintptr_t>                     stackSubChunkCands, stackBiomesCands;
            std::set<std::pair<uintptr_t, size_t>>  fallbackTargets;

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

            auto matchesBorder = [&](uintptr_t tgt, size_t len) {
                auto const [ins, cnt] = img.getInsns(tgt, len / 4u);
                bool hasAndFf = false, hasStrbReg = false;
                for (size_t k = 0u; ins && k < cnt; ++k) {
                    if ((ins[k] & 0xFFFFFC00u) == 0x92401C00u) hasAndFf = true;
                    if ((ins[k] & 0xFFE0FC00u) == 0x38206800u) hasStrbReg = true;
                }
                return hasAndFf && hasStrbReg;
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

                    // 1) deserializeSubChunk: older callers pass a stack pointer in x3 instead of zero.
                    if (j >= 3u) {
                        bool hasX3   = false;
                        bool hasX4   = false;
                        bool hasX5   = false;
                        bool addX3Sp = false;
                        for (size_t k = (j >= 8u ? j - 8u : 0u); k < j; ++k) {
                            if (arm64decode::isBl(lIns[k]) || arm64decode::blrReg(lIns[k])) {
                                hasX3 = hasX4 = hasX5 = addX3Sp = false;
                                continue;
                            }
                            if (lIns[k] == 0xAA1F03E3u) hasX3 = true;
                            if (lIns[k] == 0xAA1F03E4u) hasX4 = true;
                            if (lIns[k] == 0xAA1F03E5u) hasX5 = true;
                            if (auto add = decAddXUimm(lIns[k]); add && add->rd == 3u && (add->rn == 31u || add->rn == 29u))
                                addX3Sp = true;
                            if (auto sub = decSubXUimm(lIns[k]); sub && sub->rd == 3u && (sub->rn == 31u || sub->rn == 29u))
                                addX3Sp = true;
                        }
                        if ((hasX3 || addX3Sp) && hasX4 && hasX5) {
                            auto const tsz = img.funcSize(tgt);
                            if (tsz > 0u && tsz <= 0x400u)
                                (hasX3 ? deserSubChunkCands : stackSubChunkCands).insert(tgt);
                            else if (tsz > 0x400u && out.subChunkDeserializeVa == 0)
                                out.subChunkDeserializeVa = tgt;
                            // 2) The stack argument shifts the next BL's biome flag from w2 to w3 (or keeps w2 on 1.26.10).
                            size_t const bEnd = std::min(lCnt, j + 20u);
                            for (size_t k = j + 1u; k < bEnd; ++k) {
                                auto const br2 = decBBl(lIns[k], slot6 + k * 4u);
                                if (!br2 || !br2->isBl) continue;
                                bool const flagMatch = hasX3
                                    ? (lIns[k - 1u] == 0x52800022u)
                                    : (lIns[k - 1u] == 0x52800022u || lIns[k - 1u] == 0x52800023u);
                                if (flagMatch) {
                                    uintptr_t const bt = img.resolveVeneer(br2->target);
                                    if (img.isText(bt) && !img.isPltStub(bt)) {
                                        (hasX3 ? deserBiomesCands : stackBiomesCands).insert(bt);
                                    }
                                }
                                break;
                            }
                        }
                    }

                    // 3) deserializeBorderBlocks: small function (0x40..0x100) with and #0xff + strb w, [x, x]
                    auto const [tSt, tEn] = img.funcBounds(tgt);
                    size_t const tLen     = (tEn > tSt) ? static_cast<size_t>(tEn - tSt) : 0u;
                    if (tSt != tgt || tLen < 0x40u || tLen > 0x900u) continue;
                    fallbackTargets.emplace(tgt, tLen);
                    if (tLen <= 0x100u && matchesBorder(tgt, tLen)) deserBorderCands.insert(tgt);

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

            if (deserSubChunkCands.empty()) {
                deserSubChunkCands.swap(stackSubChunkCands);
                deserBiomesCands.swap(stackBiomesCands);
            }
            if (deserSubChunkCands.empty() && out.subChunkDeserializeVa != 0) {
                for (auto const& [tgt, hits] : img.findBranchCallersBatch({out.subChunkDeserializeVa})) {
                    (void)tgt;
                    for (auto const& hit : hits) {
                        if (!hit.isBl) continue;
                        auto const [cfn, cend] = img.funcBounds(hit.pc);
                        if (cend <= cfn || cend - cfn < 0x80u || cend - cfn > 0x400u) continue;
                        auto const [cIns, cCnt] = img.getInsns(cfn, (cend - cfn) / 4u);
                        bool hasStrbAbs         = false;
                        bool loadsDimFromX0     = false;
                        for (size_t k = 0u; cIns && k < cCnt; ++k) {
                            if ((cIns[k] & 0xFFC00000u) == 0x39000000u) {
                                int32_t const off = static_cast<int32_t>((cIns[k] >> 10) & 0xFFFu);
                                if (off >= 0x50 && off <= 0x67) hasStrbAbs = true;
                            }
                            if ((cIns[k] & 0xFFFFFFE0u) == 0xF9401800u) loadsDimFromX0 = true;
                        }
                        if (hasStrbAbs && !loadsDimFromX0 && hasSmaddlOrUmaddl(cIns, cCnt, nullptr))
                            deserSubChunkCands.insert(cfn);
                    }
                }
            }
            if (deserBorderCands.empty()) {
                for (auto const& [tgt, len] : fallbackTargets) {
                    if (len > 0x100u && matchesBorder(tgt, len)) deserBorderCands.insert(tgt);
                }
            }
            if (getSubChunkCands.empty()) {
                // Older builds use larger adjacent FDEs. Collect every distinct (function, stride)
                // so that conflicting multiplies within one function also fail uniqueness.
                auto scanProducts = [&](uintptr_t fn, size_t len, bool collect) {
                    auto const [ins, cnt] = img.getInsns(fn, len / 4u);
                    std::array<int32_t, 32> strides{};
                    bool found = false;
                    for (size_t k = 0; ins && k < cnt; ++k) {
                        auto const w = ins[k];
                        if (auto mz = decMovzW(w); mz && mz->rd < 31u) {
                            strides[mz->rd] = mz->imm16;
                            continue;
                        }
                        if (arm64decode::isBl(w) || arm64decode::blrReg(w)) {
                            std::fill_n(strides.begin(), 19, 0);
                            continue;
                        }
                        bool const longAdd = (w & 0xFF608000u) == 0x9B200000u && ((w >> 10) & 31u) != 31u;
                        bool const madd64  = (w & 0xFFE08000u) == 0x9B000000u; // includes MUL
                        bool const umulh   = (w & 0xFFE0FC00u) == 0x9BC07C00u;
                        if (longAdd || madd64 || umulh) {
                            if (longAdd) found = true;
                            for (auto reg : {(w >> 5) & 31u, (w >> 16) & 31u}) {
                                auto const stride = strides[reg];
                                if (stride < 0x38 || stride > 0x90 || stride % 8 != 0) continue;
                                found = true;
                                if (collect) getSubChunkCands.emplace(fn, stride);
                            }
                        }
                        // Invalidate integer destinations, including MOVK pieces of reciprocal constants.
                        if ((w & 0x1C000000u) == 0x10000000u || (w & 0x0E000000u) == 0x0A000000u
                            || (w & 0x0A400000u) == 0x08400000u)
                            strides[w & 31u] = 0;
                        if ((w & 0x3E400000u) == 0x28400000u) strides[(w >> 10) & 31u] = 0;
                    }
                    return found;
                };
                for (auto const& [tgt, len] : fallbackTargets) {
                    if (len > 0x800u || !scanProducts(tgt, len, false)) continue;
                    auto const nextFn = tgt + len;
                    if (!img.isText(nextFn) || img.isPltStub(nextFn)) continue;
                    auto const [start, end] = img.funcBounds(nextFn);
                    if (start == nextFn && end > start && end - start <= 0x800u)
                        scanProducts(nextFn, end - start, true);
                }
                if (getSubChunkCands.empty()) {
                    for (auto const& [tgt, len] : fallbackTargets) {
                        if (len > 0x800u || !scanProducts(tgt, len, false)) continue;
                        auto const nextFn = tgt + len;
                        if (!img.isText(nextFn) || img.isPltStub(nextFn)) continue;
                        for (auto const& call : chunkCalls(img, nextFn)) {
                            auto const csz = img.funcSize(call.target);
                            if (csz < 0x40u || csz > 0x300u || !scanProducts(call.target, csz, false)) continue;
                            auto const [ci, cc] = img.getInsns(call.target, 64u);
                            bool loadsDim       = false;
                            for (size_t k = 0; ci && k < cc; ++k) {
                                if (auto ld = decLdrXUimm(ci[k]); ld && ld->rn == 0u && ld->off == 0x30) {
                                    loadsDim = true;
                                    break;
                                }
                            }
                            if (loadsDim) scanProducts(call.target, csz, true);
                        }
                    }
                }
                if (getSubChunkCands.empty() && deserSubChunkCands.size() == 1u) {
                    auto const nextFn = img.funcBounds(*deserSubChunkCands.begin()).second;
                    if (img.isText(nextFn) && !img.isPltStub(nextFn)) {
                        for (auto const& call : chunkCalls(img, nextFn)) {
                            auto const csz = img.funcSize(call.target);
                            if (csz < 0x40u || csz > 0x300u || !scanProducts(call.target, csz, false)) continue;
                            auto const [ci, cc] = img.getInsns(call.target, 64u);
                            bool loadsDim       = false;
                            for (size_t k = 0; ci && k < cc; ++k) {
                                if (auto ld = decLdrXUimm(ci[k]); ld && ld->rn == 0u && ld->off == 0x30) {
                                    loadsDim = true;
                                    break;
                                }
                            }
                            if (loadsDim) scanProducts(call.target, csz, true);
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
        auto publishers = resolveChunkReferences(ctx);
        resolveSubChunkLayout(ctx);
        resolveInlinedSubChunkState(ctx);
        resolveSubChunkCodec(ctx);
        resolveSubChunkResetLights();
        resolveChunkPacketCalls(ctx, std::move(publishers));
    }

    if (out.blockSerializationIdOff < 0 && out.itemStackBaseSaveVa != 0) {
        auto const [size, ins, count] = img.getFuncInsns(out.itemStackBaseSaveVa, 2048u);
        (void)size;
        std::set<int32_t> idOffs;
        for (size_t i = 0; ins && i < count; ++i) {
            auto const mz = decMovzW(ins[i]);
            if (!mz || mz->imm16 != 0x6C42u) continue;
            bool hasBloc = false;
            for (size_t j = i + 1u; j <= i + 4u && j < count; ++j) {
                uint32_t const w = ins[j];
                if ((w & 0xFFE0001Fu) == (0x72A00000u | mz->rd) && ((w >> 5) & 0xFFFFu) == 0x636Fu) {
                    hasBloc = true;
                    break;
                }
            }
            if (!hasBloc) continue;
            for (size_t j = i + 1u; j <= i + 32u && j + 2u < count; ++j) {
                auto const add = decAddXUimm(ins[j]);
                if (!add || add->rd != 1u || add->rn == 31u || add->rn == 29u || add->imm < 0x40 || add->imm > 0x200)
                    continue;
                for (size_t k = j + 1u; k <= j + 3u && k < count; ++k) {
                    if (arm64decode::isBl(ins[k])) {
                        idOffs.insert(add->imm);
                        break;
                    }
                }
            }
        }
        if (idOffs.size() == 1u) out.blockSerializationIdOff = *idOffs.begin();
    }
}

} // namespace playback::platform::android::anchors_detail
