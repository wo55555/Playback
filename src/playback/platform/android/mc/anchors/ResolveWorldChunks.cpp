#include "playback/platform/android/mc/anchors/ResolveInternal.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/anchors/Arm64Decode.h"

#include <algorithm>
#include <array>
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
        for (size_t i = at; i < std::min(count, at + 160u); ++i) {
            auto const w = ins[i];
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
    if (matches.size() == 1)
        std::tie(std::ignore, ctx.out.levelChunkLoadStateOff, ctx.out.levelChunkStateLoadedVal) = *matches.begin();
}

std::set<uintptr_t> resolveChunkReferences(ResolveContext& ctx) {
    auto const                vt      = resolveChunkSourceSlots(ctx);
    auto                      strings = ctx.img.findRodataCstrExactBatch({"deserialize SubChunkPacket"});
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
}

struct ChunkFeatures {
    size_t            size = 0;
    std::set<int32_t> pointers, byteReads, byteWrites, calls, states, listHeads;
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
    std::array<int32_t, 32> fields{};
    auto                    heightAccess = [&](uint8_t base, int32_t off) {
        if (output.regs[base] && off >= 0x28 && off <= 0x128) f.heightOutput = true;
    };
    for (size_t i = 0; ins && i < count; ++i) {
        auto const w = ins[i];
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
        if (auto ld = decLdrWUimm(w); ld && ld->rn != 31 && ld->off > 0 && ld->off < 0x68) {
            for (size_t j = i + 1u; j < std::min(count, i + 6u); ++j) {
                if (decCmpWImm(ins[j], 4) == ld->rt) f.states.insert(ld->off);
            }
        }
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
        self.step(w);
        output.step(w);
    }
    if (f.listHeads.empty() && f.calls.count(0x18)) {
        for (auto off : f.pointers) {
            if (off >= 0x1000 && off <= 0x1800) f.listHeads.insert(off);
        }
    }
    return f;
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
    }
    for (auto [reader, off] : readers) {
        for (auto end = reader; end >= img.textRange.start + 4u;) {
            auto const prev = img.funcBounds(end - 4u).first;
            if (prev >= end || (end != reader && reader - prev > 0x400u) || !img.isText(prev)) break;
            auto const f = inspectChunkFunction(img, prev);
            if (f.version9 && f.byteReads.count(off) && (f.calls.count(0x88) || f.calls.count(0x90))
                && (f.pointers.count(out.subChunkBlocksOff) || f.pointers.count(out.subChunkBlocksOff + 8)))
                codecs.emplace(prev, reader, off);
            end = prev;
        }
    }
    if (codecs.size() == 1u) {
        std::tie(out.subChunkSerializeVa, out.subChunkDeserializeVa, out.subChunkAbsoluteIndexOff) = *codecs.begin();
    } else if (readers.size() == 1u) {
        std::tie(out.subChunkDeserializeVa, out.subChunkAbsoluteIndexOff) = *readers.begin();
    }
    if (out.subChunkStateOff < 0) {
        auto states = inspectChunkFunction(img, out.levelChunkDeserializeSubChunkVa).states;
        if (out.subChunkDeserializeVa) states.merge(inspectChunkFunction(img, out.subChunkDeserializeVa).states);
        if (states.size() == 1u) out.subChunkStateOff = *states.begin();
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
        auto const lo = anchor - std::min<uintptr_t>(anchor - img.textRange.start, 0x20000u);
        auto const hi = std::min(img.textRange.end, anchor + 0x20000u);
        for (auto pc = lo; pc <= hi && pc < img.textRange.end;) {
            auto const [fn, end] = img.funcBounds(pc);
            if (end <= pc) break;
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
    for (auto fn : builders) {
        auto const calls       = chunkCalls(img, fn);
        uintptr_t  serializePc = 0;
        bool       wholeChunk  = false;
        for (size_t i = 0; i + 2u < calls.size(); ++i) {
            if (calls[i].target == out.subChunkSerializeVa) {
                serializePc = calls[i].pc;
                continue;
            }
            if (!serializePc || calls[i].pc - serializePc > 0x240u) continue;
            auto const& biomes = features(calls[i].target);
            if (!biomes.calls.count(0x30)) continue;
            if (!(biomes.biomeSize || biomes.limit255)
                && (!biomes.calls.count(0x88) || biomes.byteReads.lower_bound(0x800) == biomes.byteReads.end()))
                continue;
            for (size_t j = i + 1u; j <= i + 4u && j + 1u < calls.size(); ++j) {
                if (calls[j].pc - serializePc > 0x240u) break;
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
                    if (calls[k].pc - serializePc > 0x240u) break;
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
        } else {
            for (auto call : calls) otherCalls.insert(call.target);
        }
    }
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
        auto const end = std::min(img.textRange.end, out.levelChunkRecomputeHeightMapVa + 0x8000u);
        for (auto pc = out.levelChunkRecomputeHeightMapVa; pc < end;) {
            auto const next = img.funcBounds(pc).second;
            if (next <= pc) break;
            if (next - pc >= 0x100 && next - pc <= 0x600) {
                if (matchesPopulate(features(pc))) populate.insert(pc);
            }
            pc = next;
        }
    }
    if (partial.size() == 1u) out.levelChunkSerializeSubChunkBlockEntitiesVa = *partial.begin();
    if (populate.size() == 1u) out.levelChunkPopulateHeightMapVa = *populate.begin();
}

} // namespace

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
    auto publishers = resolveChunkReferences(ctx);
    resolveSubChunkLayout(ctx);
    resolveSubChunkCodec(ctx);
    resolveChunkPacketCalls(ctx, std::move(publishers));
}

} // namespace playback::platform::android::anchors_detail
