#include "playback/platform/android/mc/anchors/ResolveInternal.h"

#include "playback/core/model/PacketIds.h"
#include "playback/platform/android/mc/anchors/Arm64Decode.h"
#ifndef PLAYBACK_OFFLINE_ELF_LOADER
#include "playback/utils/Log.h"
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::platform::android::anchors_detail {

namespace {
void resolvePendingChunkLoads(ResolveContext& ctx, uintptr_t containerOpenHandler) {
    auto const warn = [](std::string const& reason) {
#ifdef PLAYBACK_OFFLINE_ELF_LOADER
        (void)reason;
#else
        playback::log::warn(game::activeContext(), "Pending chunk load offsets unresolved: {}", reason);
#endif
    };
    if (ctx.out.clientNetworkHandlerRttiClass != "26LegacyClientNetworkHandler") {
        warn("26LegacyClientNetworkHandler RTTI missing");
        return;
    }
    if (!containerOpenHandler) {
        warn("Dispatcher_ContainerOpenPacket: could not resolve ContainerOpen handler");
        return;
    }

    auto const& img = ctx.img;
    auto const handler = img.resolveVeneer(containerOpenHandler);
    if (!ctx.concreteEntry(handler)) {
        warn("ContainerOpen handler invalid");
        return;
    }
    auto const [handlerSize, code, count] = img.getFuncInsns(handler);
    std::set<int32_t> matches;
    // Identify queueHandleWorldChangePacket by both libc++ maps in the same direct callee.
    for (size_t i = 0; i < count; ++i) {
        auto const call = decBBl(code[i], handler + i * 4);
        if (!call || !call->isBl) continue;
        auto const fn = img.resolveVeneer(call->target);
        if (!ctx.concreteEntry(fn)) continue;
        auto const [size, p, n] = img.getFuncInsns(fn);
        auto const reads = [&](int32_t off) {
            return std::any_of(p, p + n, [&](uint32_t word) {
                auto const load = decLdrXUimm(word);
                return load && load->rn == 20 && load->off == off;
            });
        };
        for (size_t j = 0; j < n; ++j) {
            auto const load = decLdrXUimm(p[j]);
            if (!load || load->rn != 20) continue;
            for (size_t k = j + 1; k < n && k <= j + 8; ++k) {
                auto const cbz = decCbzX(p[k], fn + k * 4);
                if (!cbz || cbz->reg != load->rt) continue;
                // Verify the pending bucket list and the adjacent deferred map's buckets, count and size.
                auto const imm = load->off;
                if (reads(imm - 0x08) && reads(imm + 0x20) && reads(imm + 0x28) && reads(imm + 0x38))
                    matches.insert(imm);
                break;
            }
        }
    }
    if (matches.size() != 1) {
        warn("expected 1 match, got " + std::to_string(matches.size()));
        return;
    }
    ctx.out.lcnhPendingChunksSizeOff     = *matches.begin() + 0x10;
    ctx.out.lcnhDeferredCallbacksSizeOff = *matches.begin() + 0x38;
}
} // namespace

void resolveNetworkAnchors(ResolveContext& ctx) {
    auto&       img               = ctx.img;
    auto&       out               = ctx.out;
    auto const& lvSlots           = ctx.getSlots("Level");
    auto const& clvSlots          = ctx.getSlots("ClientLevel");
    auto const& acSlots           = ctx.getSlots("Actor");
    auto const& lpsSlots          = ctx.getSlots("LoopbackPacketSender");
    auto const& cnhSlots          = ctx.getSlots("ClientNetworkHandler");
    auto const& emplaceVts        = ctx.emplaceVts;
    auto const& emplaceHelperSets = ctx.emplaceHelperSets;
    auto const& branchCallerMap   = ctx.branchCallerMap;

    // -------------------------------------------------------------------------
    // 6. Network & Packet Anchors
    // -------------------------------------------------------------------------

    // C1) LoopbackPacketSender::send & sendToServer
    if (lpsSlots.size() >= 10u) {
        std::vector<std::pair<int, uintptr_t>> stsCands;
        for (size_t idx = 0; idx < lpsSlots.size(); ++idx) {
            uintptr_t const fn = lpsSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 24u);
            (void)sz;
            if (!insns) continue;
            size_t const scanN = std::min<size_t>(16u, cnt);
            bool         hasLd = false;
            bool         hasSt = false;
            for (size_t j = 0; j < scanN; ++j) {
                if (auto const dl = decLdrbUimm(insns[j]); dl && dl->rn == 0) hasLd = true;
                if (auto const ds = decStrbUimm(insns[j]); ds && ds->rn == 1 && ds->off == 0x10) hasSt = true;
            }
            if (hasLd && hasSt) {
                stsCands.emplace_back(static_cast<int>(idx), fn);
            }
        }
        int initSlot = -1;
        for (size_t idx = 0; idx < std::min<size_t>(6u, lpsSlots.size()); ++idx) {
            uintptr_t const fn = lpsSlots[idx];
            if (!img.isText(fn)) continue;
            auto const [sz, insns, cnt] = img.getFuncInsns(fn, 6u);
            if (sz == 0x10u && cnt == 4u && insns[2] == kInsnCsetW0Ne && insns[3] == kInsnRet) {
                initSlot = static_cast<int>(idx);
                break;
            }
        }
        out.loopbackIsInitializedSlot = initSlot;
        int const sendSlot            = initSlot + 1;
        if (initSlot >= 0 && static_cast<size_t>(sendSlot) < lpsSlots.size()
            && ctx.concreteEntry(lpsSlots[static_cast<size_t>(sendSlot)])) {
            out.loopbackSendSlot = sendSlot;
            out.loopbackSendVa   = lpsSlots[static_cast<size_t>(sendSlot)];
        }
        if (stsCands.size() == 1u) {
            out.loopbackSendToServerSlot = stsCands[0].first;
            out.loopbackSendToServerVa   = stsCands[0].second;
            int const stcSlot            = out.loopbackSendToServerSlot + 2;
            if (stcSlot >= 0 && static_cast<size_t>(stcSlot) < lpsSlots.size()
                && ctx.concreteEntry(lpsSlots[static_cast<size_t>(stcSlot)])) {
                out.loopbackSendToClientSlot = stcSlot;
                out.loopbackSendToClientVa   = lpsSlots[static_cast<size_t>(stcSlot)];
            } else {
                ctx.addErr("LoopbackPacketSender::sendToClient: invalid slot");
            }
        } else {
            ctx.addErr(
                "LoopbackPacketSender::sendToServer: expected 1 candidate, got " + std::to_string(stsCands.size())
            );
        }
    } else {
        ctx.addErr("LoopbackPacketSender vtable missing or too short");
    }

    // C2) Packet vtable layout verified via SetTimePacket & MovePlayerPacket
    {
        auto const& stSlots = ctx.getSlots("SetTimePacket");
        auto const& mpSlots = ctx.getSlots("MovePlayerPacket");
        if (stSlots.size() >= 12u && mpSlots.size() >= 12u) {
            auto returnsId = [&](uintptr_t fn, uint16_t id) {
                auto const [ins, n] = img.getInsns(fn, 2u);
                if (n != 2u || ins[1] != kInsnRet) return false;
                auto const mov = decMovzW(ins[0]);
                return mov && mov->rd == 0 && mov->imm16 == id;
            };
            // getName returns a string/view, either through the indirect result
            // register x8 or as a reference/pointer to static storage.
            auto returnsName = [&](uintptr_t fn) {
                if (!ctx.concreteEntry(fn)) return false;
                auto const [sz, ins, n] = img.getFuncInsns(fn, 128u);
                (void)sz;
                bool result = false;
                for (size_t j = 0; j < n; ++j) {
                    if (ins[j] == kInsnRet) return result;
                    if (auto st = decStrXUimm(ins[j]); st && st->rn == 8) result = true;
                    if (auto st = decStrbUimm(ins[j]); st && st->rn == 8) result = true;
                    if (auto st = decStpXSigned(ins[j]); st && st->rn == 8) result = true;
                    if (auto ad = decAdrp(ins[j], fn + j * 4u)) {
                        for (size_t k = j + 1; k < n && k <= j + 4 && ins[k] != kInsnRet; ++k) {
                            auto add = decAddXUimm(ins[k]);
                            if (add && add->rn == ad->rd && (add->rd == 0 || add->rd == 1)) result = true;
                        }
                    }
                }
                return false;
            };
            auto const commonSlots = std::min(stSlots.size(), mpSlots.size());
            for (size_t idx = 0; idx < commonSlots; ++idx) {
                if (!returnsId(stSlots[idx], core::protocol::PacketIds::SetTime)
                    || !returnsId(mpSlots[idx], core::protocol::PacketIds::MovePlayer))
                    continue;
                if (out.packetGetIdSlot >= 0) {
                    out.packetGetIdSlot = -1;
                    break;
                }
                out.packetGetIdSlot = static_cast<int>(idx);
            }
            if (out.packetGetIdSlot >= 0) {
                auto const name = static_cast<size_t>(out.packetGetIdSlot) + 1u;
                if (name < commonSlots && stSlots[name] != mpSlots[name] && returnsName(stSlots[name])
                    && returnsName(mpSlots[name]))
                    out.packetGetNameSlot = static_cast<int>(name);
            }
            if (out.packetGetNameSlot < 0) ctx.addErr("Packet::getId / getName: reference packets disagree");

            size_t const maxWriteIdx = std::min<size_t>(12u, stSlots.size());
            for (size_t idx = 4u; idx < maxWriteIdx; ++idx) {
                if (!img.isText(stSlots[idx])) continue;
                auto const [ins4, cnt4] = img.getInsns(stSlots[idx], 4u);
                if (cnt4 != 4u) continue;
                auto const d0 = decLdrXUimm(ins4[0]);
                auto const d2 = decLdrXUimm(ins4[2]);
                auto const b3 = decBrBlr(ins4[3]);
                if (!d2 || d2->off <= 0 || d2->off % 8 != 0) continue;
                auto const mode = static_cast<size_t>(d2->off / 8);
                if (d0 && d0->rn == 0 && d0->off == 0 && d2->rn == d0->rt && b3 && !b3->isBlr && b3->rn == d2->rt
                    && mode < commonSlots && img.isText(stSlots[mode]) && img.isText(mpSlots[mode])) {
                    out.packetWriteWithCtxSlot  = static_cast<int>(idx);
                    out.packetWriteWithModeSlot = d2->off / 8;
                    break;
                }
            }
            if (out.packetWriteWithCtxSlot >= 0) {
                size_t const w1Idx = static_cast<size_t>(out.packetWriteWithCtxSlot + 1);
                if (w1Idx < stSlots.size() && w1Idx < mpSlots.size() && stSlots[w1Idx] != mpSlots[w1Idx]
                    && ctx.concreteEntry(stSlots[w1Idx]) && ctx.concreteEntry(mpSlots[w1Idx])) {
                    out.packetWriteSlot = static_cast<int>(w1Idx);
                }
            }
            if (out.packetWriteSlot < 0 || out.packetWriteWithModeSlot < 0 || out.packetWriteWithCtxSlot < 0) {
                ctx.addErr("Packet::write / writeWithSerializationMode / writeWithCtx slot not found");
            }

            auto decodeGetterOff = [&](uintptr_t fn) -> std::optional<uint32_t> {
                if (!img.isText(fn)) return std::nullopt;
                auto const [ins, cnt] = img.getInsns(fn, 2u);
                if (!ins || cnt != 2u || ins[1] != kInsnRet) return std::nullopt;
                auto op = decLdrWUimm(ins[0]);
                if (!op) op = decLdrbUimm(ins[0]);
                if (!op || op->rt != 0u || op->rn != 0u || op->off < 0) return std::nullopt;
                return static_cast<uint32_t>(op->off);
            };
            auto decodeSetterOff = [&](uintptr_t fn) -> std::optional<uint32_t> {
                if (!img.isText(fn)) return std::nullopt;
                auto const [ins, cnt] = img.getInsns(fn, 2u);
                if (!ins || cnt != 2u || ins[1] != kInsnRet) return std::nullopt;
                auto op = decStrWUimm(ins[0]);
                if (!op) op = decStrbUimm(ins[0]);
                if (!op || op->rt != 1u || op->rn != 0u || op->off < 0) return std::nullopt;
                return static_cast<uint32_t>(op->off);
            };
            auto isZeroGetterStub = [&](uintptr_t fn) -> bool {
                if (!img.isText(fn)) return false;
                auto const [ins, cnt] = img.getInsns(fn, 2u);
                if (!ins || cnt != 2u || ins[1] != kInsnRet) return false;
                return ins[0] == 0x2A1F03E0u || ins[0] == 0x52800000u;
            };
            auto isNoopSetterStub = [&](uintptr_t fn) -> bool {
                if (!img.isText(fn)) return false;
                auto const [ins, cnt] = img.getInsns(fn, 1u);
                return ins && cnt == 1u && ins[0] == kInsnRet;
            };
            auto matchesSerializationPair = [&](size_t slot, bool requireDistinctOffsets) -> bool {
                if (slot + 1u >= stSlots.size() || slot + 1u >= mpSlots.size()) return false;
                auto const stGet = decodeGetterOff(stSlots[slot]);
                auto const stSet = decodeSetterOff(stSlots[slot + 1u]);
                if (!stGet || !stSet || *stGet != *stSet) return false;
                auto const mpGet = decodeGetterOff(mpSlots[slot]);
                auto const mpSet = decodeSetterOff(mpSlots[slot + 1u]);
                if (mpGet && mpSet && *mpGet == *mpSet) {
                    return !requireDistinctOffsets || (*stGet != *mpGet);
                }
                return isZeroGetterStub(mpSlots[slot]) && isNoopSetterStub(mpSlots[slot + 1u]);
            };

            int serModeSlot = -1;
            if (out.packetWriteWithModeSlot >= 0 && static_cast<size_t>(out.packetWriteWithModeSlot) < stSlots.size()) {
                uintptr_t const writeModeFn = stSlots[static_cast<size_t>(out.packetWriteWithModeSlot)];
                if (img.isText(writeModeFn)) {
                    auto const [sz, fins, cnt] = img.getFuncInsns(writeModeFn, 40u);
                    (void)sz;
                    size_t const scanN = fins ? std::min<size_t>(40u, cnt) : 0u;
                    for (size_t j = 0; j + 1u < scanN && serModeSlot < 0; ++j) {
                        auto const dl = decLdrXUimm(fins[j]);
                        if (!dl || dl->off < 32 || (dl->off % 8) != 0) continue;
                        size_t const kEnd = std::min(scanN, j + 5u);
                        for (size_t k = j + 1u; k < kEnd; ++k) {
                            if (fins[k] == kInsnRet) break;
                            if (auto const br = decBrBlr(fins[k])) {
                                if (br->isBlr && br->rn == dl->rt) {
                                    size_t const cand = static_cast<size_t>(dl->off / 8);
                                    if (matchesSerializationPair(cand, false)) {
                                        serModeSlot = static_cast<int>(cand);
                                    }
                                }
                                break;
                            }
                            if (auto const clob = decLdrXUimm(fins[k]); clob && clob->rt == dl->rt) {
                                break;
                            }
                        }
                    }
                }
            }
            if (serModeSlot < 0) {
                size_t const commonLimit = std::min(stSlots.size(), mpSlots.size());
                for (size_t idx = 4u; idx + 1u < commonLimit; ++idx) {
                    if (matchesSerializationPair(idx, true)) {
                        serModeSlot = static_cast<int>(idx);
                        break;
                    }
                }
            }
            if (serModeSlot >= 0) {
                out.packetGetSerializationModeSlot = serModeSlot;
                out.packetSetSerializationModeSlot = serModeSlot + 1;
            } else {
                out.notes.push_back("Packet::getSerializationMode / setSerializationMode slot not found");
            }

            auto decodeReadWrapperImplSlot = [&](uintptr_t fn) -> int {
                if (!img.isText(fn)) return -1;
                auto const [sz, fins, cnt] = img.getFuncInsns(fn, 24u);
                (void)sz;
                if (!fins) return -1;
                bool savesX8 = false;
                for (size_t j = 0; j < std::min<size_t>(16u, cnt); ++j) {
                    auto const mv = decMovXReg(fins[j]);
                    if (mv && mv->src == 8) {
                        savesX8 = true;
                        break;
                    }
                }
                if (!savesX8) return -1;
                size_t const scanN = std::min<size_t>(20u, cnt);
                for (size_t j = 0; j + 1u < scanN; ++j) {
                    auto const dl = decLdrXUimm(fins[j]);
                    if (!dl || dl->off < 0x50 || (dl->off % 8) != 0) continue;
                    size_t const kEnd = std::min(cnt, j + 5u);
                    for (size_t k = j + 1u; k < kEnd; ++k) {
                        auto const br = decBrBlr(fins[k]);
                        if (br && br->isBlr && br->rn == dl->rt) {
                            return dl->off / 8;
                        }
                    }
                }
                return -1;
            };

            auto isVtableTailCallToSlot = [&](uintptr_t fn, int targetSlot) -> bool {
                if (!img.isText(fn) || targetSlot < 0) return false;
                auto const [sz, fins, cnt] = img.getFuncInsns(fn, 8u);
                if (!fins || sz > 0x20u || cnt < 3u) return false;
                for (size_t j = 0; j + 2u < cnt; ++j) {
                    auto const l0 = decLdrXUimm(fins[j]);
                    auto const l1 = decLdrXUimm(fins[j + 1u]);
                    auto const br = decBrBlr(fins[j + 2u]);
                    if (l0 && l0->rn == 0 && l0->off == 0 && l1 && l1->rn == l0->rt && l1->off == targetSlot * 8 && br
                        && !br->isBlr && br->rn == l1->rt) {
                        return true;
                    }
                }
                return false;
            };

            std::vector<std::pair<int, int>> readPairs;
            size_t const maxReadIdx = std::min<size_t>(14u, std::min(stSlots.size(), mpSlots.size()));
            for (size_t idx = 5u; idx < maxReadIdx; ++idx) {
                int const iIdx = static_cast<int>(idx);
                if (iIdx == out.packetWriteWithModeSlot || iIdx == out.packetWriteWithCtxSlot
                    || iIdx == out.packetWriteSlot) {
                    continue;
                }
                int const  stImpl        = decodeReadWrapperImplSlot(stSlots[idx]);
                bool const sharedWrapper = (stSlots[idx] == mpSlots[idx]);
                int const  mpImpl        = sharedWrapper ? stImpl : decodeReadWrapperImplSlot(mpSlots[idx]);
                int const  implSlot      = (stImpl >= 0) ? stImpl : mpImpl;
                if (implSlot < 0 || static_cast<size_t>(implSlot) >= stSlots.size()
                    || static_cast<size_t>(implSlot) >= mpSlots.size()) {
                    continue;
                }
                bool const matched = (stImpl == mpImpl)
                                  || (stImpl >= 0 && mpImpl < 0 && isVtableTailCallToSlot(mpSlots[idx], iIdx + 1))
                                  || (mpImpl >= 0 && stImpl < 0 && isVtableTailCallToSlot(stSlots[idx], iIdx + 1));
                if (matched && stSlots[static_cast<size_t>(implSlot)] != mpSlots[static_cast<size_t>(implSlot)]
                    && img.isText(stSlots[static_cast<size_t>(implSlot)])
                    && img.isText(mpSlots[static_cast<size_t>(implSlot)])) {
                    readPairs.emplace_back(iIdx, implSlot);
                }
            }
            if (readPairs.size() >= 2u) {
                out.packetReadWithCtxSlot     = readPairs[0].first;
                out.packetReadWithCtxImplSlot = readPairs[0].second;
                out.packetReadSlot            = readPairs[1].first;
                out.packetReadImplSlot        = readPairs[1].second;
            } else if (readPairs.size() == 1u) {
                out.packetReadSlot     = readPairs[0].first;
                out.packetReadImplSlot = readPairs[0].second;
                out.notes.push_back("Packet::read: only 1 wrapper pair found");
            } else {
                ctx.addErr("Packet::read / _read slot pair not found");
            }
        } else {
            ctx.addErr("Packet vtable layout: reference Packet RTTI missing");
        }
    }

    // C3) MinecraftPackets::createPacket (common caller of __shared_ptr_emplace<*Packet> ctors)
    {
        std::unordered_map<uintptr_t, int> callerVotes;
        for (auto const& helperSet : emplaceHelperSets) {
            std::set<uintptr_t> parents;
            for (uintptr_t hf : helperSet) {
                auto it = branchCallerMap.find(hf);
                if (it == branchCallerMap.end()) continue;
                for (auto const& hit : it->second) {
                    parents.insert(img.funcBounds(hit.pc).first);
                }
            }
            for (uintptr_t pf : parents) {
                callerVotes[pf] += 1;
            }
        }
        uintptr_t bestCp    = 0;
        int       bestVotes = 0;
        for (auto const& [pf, votes] : callerVotes) {
            if (votes > bestVotes || (votes == bestVotes && (bestCp == 0 || pf < bestCp))) {
                bestVotes = votes;
                bestCp    = pf;
            }
        }
        if (bestCp != 0 && bestVotes >= 3) {
            out.mcPacketsCreatePacketVa = bestCp;
        } else {
            ctx.addErr("MinecraftPackets::createPacket: insufficient ctor caller consensus");
        }

        // Probe Packet::mHandler offset via __shared_ptr_emplace helpers in createPacket
        {
            int32_t foundHandlerOff = -1;
            auto    probeEmplaceSet = [&](std::set<uintptr_t> const& helperFns, uintptr_t emplaceVt) -> int32_t {
                uintptr_t const empPage = emplaceVt & ~uintptr_t{0xFFFu};
                uint32_t const  empOff  = static_cast<uint32_t>(emplaceVt & 0xFFFu);
                for (uintptr_t hf : helperFns) {
                    auto const [sz, fins, cnt] = img.getFuncInsns(hf, 96u);
                    (void)sz;
                    if (!fins || cnt < 6u) continue;
                    int32_t pktCtrlOff = -1;
                    for (size_t j = 0; j < cnt; ++j) {
                        if (auto const add = decAddXUimm(fins[j]);
                            add && add->rn == 0 && add->imm >= 0x10 && add->imm <= 0x28 && (add->imm % 8) == 0) {
                            pktCtrlOff = add->imm;
                            break;
                        }
                        if (auto const sp = decStrXPreIndex(fins[j]);
                            sp && sp->off >= 0x10 && sp->off <= 0x28 && (sp->off % 8) == 0) {
                            pktCtrlOff = sp->off;
                            break;
                        }
                    }
                    if (pktCtrlOff < 0) continue;
                    for (size_t j = 0; j < cnt; ++j) {
                        auto const ad = decAdrp(fins[j], hf + j * 4u);
                        if (!ad) continue;
                        for (size_t k = j + 1u; k < std::min(cnt, j + 4u); ++k) {
                            auto const add = decAddXUimm(fins[k]);
                            if (!add || add->rn != ad->rd) continue;
                            uintptr_t const targetVa = ad->page + static_cast<uintptr_t>(add->imm);
                            if (targetVa == emplaceVt
                                || (ad->page == empPage && static_cast<uint32_t>(add->imm) == empOff)) {
                                continue;
                            }
                            if (img.isRodata(targetVa)) continue;
                            for (size_t m = k + 1u; m < std::min(cnt, k + 8u); ++m) {
                                if (auto const ds = decStrXUimm(fins[m]);
                                    ds && ds->rt == add->rd && ds->off > pktCtrlOff && ds->off <= pktCtrlOff + 0x40) {
                                    return ds->off - pktCtrlOff;
                                }
                                if (auto const dp = decStpXSigned(fins[m])) {
                                    int32_t storeOff = -1;
                                    if (dp->rt1 == add->rd) storeOff = dp->off;
                                    else if (dp->rt2 == add->rd) storeOff = dp->off + 8;
                                    if (storeOff > pktCtrlOff && storeOff <= pktCtrlOff + 0x40) {
                                        return storeOff - pktCtrlOff;
                                    }
                                }
                            }
                        }
                    }
                }
                return -1;
            };

            for (size_t ei = 0; ei < emplaceHelperSets.size() && ei < emplaceVts.size() && foundHandlerOff < 0; ++ei) {
                foundHandlerOff = probeEmplaceSet(emplaceHelperSets[ei], emplaceVts[ei]);
            }
            if (foundHandlerOff >= 0) {
                out.packetHandlerOff = foundHandlerOff;
            } else {
                ctx.addErr("Packet::mHandler offset not found in emplace helpers");
            }
        }
    }

    // C4) PacketHandlerDispatcherInstance<T>::handle -> NetEventCallback::handle slots + CNH RVAs
    auto& cnhHandleAddItemActorVa = ctx.cnhHandleAddItemActorVa;
    {
        auto decodeDispatcher = [&](uintptr_t fnH) -> int {
            if (!img.isText(fnH) || img.isPltStub(fnH)) return -1;
            auto const [sz, fins, cnt] = img.getFuncInsns(fnH, 32u);
            (void)sz;
            if (!fins) return -1;
            for (size_t j = 0; j < cnt; ++j) {
                if (fins[j] == kInsnRet) break;
                auto const dl = decLdrXUimm(fins[j]);
                if (!dl || dl->off <= 0 || (dl->off % 8) != 0) continue;
                int const slot = dl->off / 8;
                if (static_cast<size_t>(slot) >= cnhSlots.size() || slot >= out.necSlotCount
                    || !img.isText(cnhSlots[static_cast<size_t>(slot)]))
                    continue;
                size_t const kEnd = std::min(cnt, j + 5u);
                for (size_t k = j + 1u; k < kEnd; ++k) {
                    if (fins[k] == kInsnRet) break;
                    auto const br = decBrBlr(fins[k]);
                    if (br) {
                        if (br->rn == dl->rt && (!br->isBlr || slot >= 20)) return slot;
                        break;
                    }
                }
            }
            return -1;
        };
        // A common dispatcher entry must forward to distinct packet-specific callbacks.
        auto const& moveDispatcher = ctx.getSlots("Dispatcher_MovePlayerPacket");
        auto const& timeDispatcher = ctx.getSlots("Dispatcher_SetTimePacket");
        for (size_t i = 0; i < std::min(moveDispatcher.size(), timeDispatcher.size()); ++i) {
            int const m = decodeDispatcher(moveDispatcher[i]);
            int const t = decodeDispatcher(timeDispatcher[i]);
            if (m < 0 || t < 0 || m == t) continue;
            if (out.dispatcherHandleSlot >= 0) {
                out.dispatcherHandleSlot = -1;
                break;
            }
            out.dispatcherHandleSlot = static_cast<int>(i);
        }
        auto resolveDispatcherNecSlot = [&](char const* dispKey, int& outSlot, uintptr_t* outCnhVa, bool required) {
            auto const& dsl     = ctx.getSlots(dispKey);
            auto const  idx     = static_cast<size_t>(out.dispatcherHandleSlot);
            int const   necSlot = idx < dsl.size() ? decodeDispatcher(dsl[idx]) : -1;
            if (necSlot >= 0) {
                outSlot = necSlot;
                if (outCnhVa && static_cast<size_t>(necSlot) < cnhSlots.size()) {
                    *outCnhVa = cnhSlots[static_cast<size_t>(necSlot)];
                }
            } else if (required) {
                ctx.addErr(std::string(dispKey) + ": could not decode NetEventCallback slot");
            }
        };

        resolveDispatcherNecSlot(
            "Dispatcher_MovePlayerPacket",
            out.necMovePlayerSlot,
            &out.cnhHandleMovePlayerVa,
            true
        );
        resolveDispatcherNecSlot("Dispatcher_StartGamePacket", out.necStartGameSlot, &out.cnhHandleStartGameVa, true);
        resolveDispatcherNecSlot(
            "Dispatcher_LevelChunkPacket",
            out.necLevelChunkSlot,
            &out.cnhHandleLevelChunkVa,
            true
        );
        resolveDispatcherNecSlot("Dispatcher_SetTimePacket", out.necSetTimeSlot, &out.cnhHandleSetTimeVa, true);
        int       armorSlot = -1, equipmentSlot = -1;
        uintptr_t armorHandler = 0, equipmentHandler = 0;
        resolveDispatcherNecSlot("Dispatcher_MobArmorEquipmentPacket", armorSlot, &armorHandler, false);
        resolveDispatcherNecSlot("Dispatcher_MobEquipmentPacket", equipmentSlot, &equipmentHandler, false);
        resolveEquipment(img, out, acSlots, armorHandler, equipmentHandler);
        int       containerOpenSlot    = -1;
        uintptr_t containerOpenHandler = 0;
        resolveDispatcherNecSlot("Dispatcher_ContainerOpenPacket", containerOpenSlot, &containerOpenHandler, false);
        resolvePendingChunkLoads(ctx, containerOpenHandler);

        // Level::setTime(int): the SetTime handler loads packet+0x2c between two Level calls.
        // On 1.26.60.4 the getter blr (slot N) sits a few instructions before the load and the
        // setter blr (slot N+1) after it, so the adjacent-after-load pair never forms. Keep the
        // after-the-load path, and also accept a blr of slot N just before the load against a
        // blr of slot N+1 after it. Validated against the Level slot count.
        if (out.cnhHandleSetTimeVa != 0 && out.levelSlotCount > 0) {
            // In 1.26.20–1.26.33 inlined ILevel checks push the setter blr to instruction 100.
            auto const [sz, fins, cnt] = img.getFuncInsns(out.cnhHandleSetTimeVa, 256u);
            (void)sz;
            auto levelSlotOfBlr = [&](size_t k) -> int {
                auto const br = decBrBlr(fins[k]);
                if (!br || !br->isBlr) return -1;
                size_t const jMin = (k > 5u) ? (k - 5u) : 0u;
                for (size_t m = k; m-- > jMin;) {
                    auto const dl = decLdrXUimm(fins[m]);
                    if (!dl || dl->rt != br->rn) continue;
                    if (dl->off <= 0 || (dl->off % 8) != 0) return -1;
                    int const slot = dl->off / 8;
                    if (slot < out.levelSlotCount && static_cast<size_t>(slot) < lvSlots.size()
                        && img.isText(lvSlots[static_cast<size_t>(slot)])) {
                        return slot;
                    }
                    return -1;
                }
                return -1;
            };
            int setSlot = -1;
            for (size_t j = 0; j < cnt && setSlot < 0; ++j) {
                auto const lw = decLdrWUimm(fins[j]);
                if (!lw || lw->off != 0x2c) continue;
                int beforeSlot = -1;
                if (j > 0u) {
                    size_t const bMin = (j > 6u) ? (j - 6u) : 0u;
                    for (size_t k = j; k-- > bMin;) {
                        int const slot = levelSlotOfBlr(k);
                        if (slot >= 0) {
                            beforeSlot = slot;
                            break;
                        }
                    }
                }
                // Keep beforeSlot across intervening calls: the getter precedes the packet
                // load, but the setter can follow an entire inlined assertion block.
                int32_t prevOff = -1;
                for (size_t k = j + 1u; k < cnt && setSlot < 0; ++k) {
                    auto const br = decBrBlr(fins[k]);
                    if (!br || !br->isBlr) continue;
                    size_t const jMin = (k > 5u) ? (k - 5u) : (j + 1u);
                    int32_t      off  = -1;
                    for (size_t m = k; m-- > jMin;) {
                        auto const dl = decLdrXUimm(fins[m]);
                        if (!dl || dl->rt != br->rn) continue;
                        if (dl->off > 0 && (dl->off % 8) == 0) off = dl->off;
                        break;
                    }
                    if (off > 0 && prevOff > 0 && off == prevOff + 8) {
                        int const slot = off / 8;
                        if (slot < out.levelSlotCount && static_cast<size_t>(slot) < lvSlots.size()
                            && img.isText(lvSlots[static_cast<size_t>(slot)])) {
                            setSlot = slot;
                        }
                    }
                    if (setSlot < 0 && beforeSlot >= 0) {
                        int const slot = levelSlotOfBlr(k);
                        if (slot == beforeSlot + 1) setSlot = slot;
                    }
                    prevOff = off;
                }
            }
            if (setSlot >= 0) {
                out.levelSetTimeSlot = setSlot;
                out.levelSetTimeVa   = lvSlots[static_cast<size_t>(setSlot)];
            } else {
                ctx.addErr(
                    "Level::setTime: no get+8 Level slot pair follows the packet+0x2c load in handle(SetTimePacket)"
                );
            }
        }

        // Level time-manager offset. setTime calls the getter through a ClientLevel vtable slot:
        // `ldr xN,[xM,#slot*8]; blr xN`, and that slot's function is `ldr x0,[x0,#imm]; ret`. The
        // slot index is the load immediate divided by 8. The getter is shared, so the vtable that
        // owns the slot is the one whose function has that shape. setTime calls through the pointer
        // without a null check, so the runtime probes this offset first. Optional, and a miss stays
        // -1 rather than being reported as resolved.
        if (out.levelSetTimeVa != 0 && out.clientLevelSlotCount > 0) {
            auto const [sz, fins, cnt] = img.getFuncInsns(out.levelSetTimeVa, 256u);
            (void)sz;
            std::vector<int> slots;
            for (size_t j = 1u; j < cnt; ++j) {
                auto const br = decBrBlr(fins[j]);
                if (!br || !br->isBlr) continue;
                size_t const jMin = (j > 4u) ? (j - 4u) : 0u;
                for (size_t m = j; m-- > jMin;) {
                    auto const ld = decLdrXUimm(fins[m]);
                    if (!ld || ld->rt != br->rn) continue;
                    if (ld->off > 0 && (ld->off % 8) == 0) slots.push_back(ld->off / 8);
                    break;
                }
            }
            std::vector<int32_t> offs;
            for (int const slot : slots) {
                if (slot < 0 || slot >= out.clientLevelSlotCount || static_cast<size_t>(slot) >= clvSlots.size()) {
                    continue;
                }
                uintptr_t const fn = clvSlots[static_cast<size_t>(slot)];
                if (!img.isText(fn)) continue;
                auto const [gins, gcnt] = img.getInsns(fn, 2u);
                auto const off          = arm64decode::timeManagerLoad(gins, gcnt);
                if (off && *off >= 0x100) offs.push_back(*off);
            }
            std::sort(offs.begin(), offs.end());
            offs.erase(std::unique(offs.begin(), offs.end()), offs.end());
            if (offs.size() == 1u) {
                out.levelTimeManagerOff = offs[0];
            } else {
                out.notes.push_back(
                    "Level time manager: expected 1 getter among setTime's ClientLevel blr slots, got "
                    + std::to_string(offs.size())
                );
            }
        }

        // Daylight / WorldClock stop chain. Optional: misses add notes, never fail resolution.
        // 1) TickTimeManagerClient getter slots return StackRefResult<WorldClockRegistry> via x8:
        //    `ldr xCtrl, [x0, #ctrlOff]` -> `ldp xA, xB, [xCtrl, #8]` and
        //    `ldr xReg, [xSelf, #regOff]` -> `str xReg, [xRet, #0x10]`.
        // 2) WorldClockRegistry::getClock (called by WorldClockRegistry::getTime from Level::getTime)
        //    loads the sorted keys vector pair at `ldp [xSelf, #keysOff]` and the values vector pair
        //    at `ldp [xSelf, #valuesOff]`.
        // 3) WorldClockRegistryClient::tick (slot 2) iterates `[xSelf, #valuesOff]` and calls
        //    `WorldClock::tick(clock*)`, whose entry checks `ldrb wR, [x0, #stoppedFlagOff]; tb(n)z`.
        //    WorldClock::setStopped(bool) is uniquely located in the local WorldClock TU window by
        //    its `ldrb [x0, #flag]; and w?, w1, #1; cmp; b.eq; ...; strb [x?, #flag]` prologue.
        {
            auto const note = [&](std::string why) { out.notes.push_back("WorldClock chain: " + std::move(why)); };

            // Step 1: TickTimeManagerClient clock control & registry pointer offsets
            auto const& ttmSlots = ctx.getSlots("TickTimeManagerClient");
            if (!ttmSlots.empty()) {
                std::vector<std::pair<int32_t, int32_t>> pairs;
                for (uintptr_t const fn : ttmSlots) {
                    if (!img.isText(fn)) continue;
                    auto const [sz, ins, cnt] = img.getFuncInsns(fn, 32u);
                    (void)sz;
                    if (ins == nullptr || cnt < 16u) continue;
                    uint8_t selfReg = 0;
                    uint8_t retReg  = 8;
                    int32_t ctrlOff = -1;
                    uint8_t ctrlReg = 31;
                    int32_t regOff  = -1;
                    for (size_t j = 0; j < cnt; ++j) {
                        if (auto const mv = decMovXReg(ins[j]); mv) {
                            if (mv->src == 0) selfReg = mv->dst;
                            if (mv->src == 8) retReg = mv->dst;
                        }
                        if (ctrlOff < 0) {
                            if (auto const ld = decLdrXUimm(ins[j]); ld && ld->rn == 0 && ld->off > 0) {
                                bool hasCtrlLdp = false;
                                for (size_t k = j + 1u; k < std::min(cnt, j + 5u); ++k) {
                                    if (auto const lp = decLdpXSigned(ins[k]); lp && lp->rn == ld->rt && lp->off == 8) {
                                        hasCtrlLdp = true;
                                        break;
                                    }
                                }
                                if (hasCtrlLdp) {
                                    ctrlOff = ld->off;
                                    ctrlReg = ld->rt;
                                }
                            }
                        } else if (regOff < 0) {
                            if (auto const ld = decLdrXUimm(ins[j]);
                                ld && (ld->rn == selfReg || ld->rn == 0) && ld->off == ctrlOff + 8) {
                                for (size_t k = j + 1u; k < std::min(cnt, j + 4u); ++k) {
                                    if (auto const st = decStrXUimm(ins[k]);
                                        st && st->rt == ld->rt && st->rn == retReg && st->off == 0x10) {
                                        regOff = ld->off;
                                        break;
                                    }
                                }
                            }
                        }
                        if (ins[j] == kInsnRet && j > 2u) break;
                    }
                    (void)ctrlReg;
                    if (ctrlOff > 0 && regOff > 0) pairs.emplace_back(ctrlOff, regOff);
                }
                std::sort(pairs.begin(), pairs.end());
                pairs.erase(std::unique(pairs.begin(), pairs.end()), pairs.end());
                if (pairs.size() == 1u) {
                    out.tickTimeManagerClockCtrlOff     = pairs[0].first;
                    out.tickTimeManagerClockRegistryOff = pairs[0].second;
                } else {
                    note("expected 1 TickTimeManagerClient (ctrl,reg) pair, got " + std::to_string(pairs.size()));
                }
            }

            // Step 2: WorldClockRegistry keys & values vector offsets from Level::getTime -> WCR::getClock
            if (out.levelSetTimeSlot > 0 && static_cast<size_t>(out.levelSetTimeSlot - 1) < lvSlots.size()) {
                uintptr_t const getTimeVa     = lvSlots[static_cast<size_t>(out.levelSetTimeSlot - 1)];
                uintptr_t       wcrGetTimeVa  = 0;
                uintptr_t       wcrGetClockVa = 0;
                if (img.isText(getTimeVa)) {
                    auto const [sz, fins, cnt] = img.getFuncInsns(getTimeVa, 256u);
                    (void)sz;
                    for (size_t j = 0; j < cnt; ++j) {
                        auto const ld = decLdrXUimm(fins[j]);
                        if (!ld || ld->rt != 0 || ld->rn != 31 || ld->off != 0x10) continue;
                        for (size_t k = j + 1u; k < std::min(cnt, j + 8u); ++k) {
                            auto const call = decBBl(fins[k], getTimeVa + k * 4u);
                            if (call && call->isBl && img.isText(call->target)) {
                                wcrGetTimeVa = call->target;
                                break;
                            }
                        }
                        if (wcrGetTimeVa != 0) break;
                    }
                }
                bool       gotWcrOffs = false;
                auto const tryScanWcr = [&](uintptr_t fn) -> bool {
                    auto const [sz, cins, cnt] = img.getFuncInsns(fn, 128u);
                    (void)sz;
                    uint8_t              selfReg = 0;
                    std::vector<int32_t> ldpOffs;
                    for (size_t j = 0; j < cnt; ++j) {
                        if (auto const mv = decMovXReg(cins[j]); mv && mv->src == 0) selfReg = mv->dst;
                        if (auto const lp = decLdpXSigned(cins[j]);
                            lp && lp->rn == selfReg && lp->off >= 0 && lp->off < 0x100) {
                            if (ldpOffs.empty() || ldpOffs.back() != lp->off) ldpOffs.push_back(lp->off);
                        }
                        if (cins[j] == kInsnRet && j > 4u) break;
                    }
                    if (ldpOffs.size() >= 2u && ldpOffs[0] < ldpOffs[1]) {
                        out.worldClockRegistryKeysOff   = ldpOffs[0];
                        out.worldClockRegistryValuesOff = ldpOffs[1];
                        return true;
                    }
                    return false;
                };
                if (wcrGetTimeVa != 0) {
                    gotWcrOffs = tryScanWcr(wcrGetTimeVa);
                    if (!gotWcrOffs) {
                        auto const [sz, gins, cnt] = img.getFuncInsns(wcrGetTimeVa, 32u);
                        (void)sz;
                        for (size_t j = 0; j < cnt; ++j) {
                            auto const call = decBBl(gins[j], wcrGetTimeVa + j * 4u);
                            if (call && call->isBl && img.isText(call->target)) {
                                wcrGetClockVa = call->target;
                                break;
                            }
                        }
                    }
                }
                if (!gotWcrOffs) {
                    if (wcrGetClockVa != 0) {
                        if (!tryScanWcr(wcrGetClockVa)) {
                            note("WCR::getClock did not yield 2 ordered ldp offsets");
                        }
                    } else {
                        note("could not locate WorldClockRegistry::getClock from Level::getTime");
                    }
                }
            }

            // Step 3: WorldClock::tick (via WorldClockRegistryClient slot 2) -> stoppedFlagOff & setStoppedVa
            auto const& wcrcSlots = ctx.getSlots("WorldClockRegistryClient");
            if (wcrcSlots.size() > 2u && img.isText(wcrcSlots[2])) {
                uintptr_t const wcrcTickVa = wcrcSlots[2];
                auto const [sz, tins, cnt] = img.getFuncInsns(wcrcTickVa, 32u);
                (void)sz;
                uint8_t   selfReg    = 0;
                uint8_t   iterReg    = 31;
                uintptr_t wcTickVa   = 0;
                int32_t   tickValOff = -1;
                for (size_t j = 0; j < cnt; ++j) {
                    if (auto const mv = decMovXReg(tins[j]); mv && mv->src == 0) selfReg = mv->dst;
                    if (auto const lp = decLdpXSigned(tins[j]);
                        lp && lp->rn == selfReg && lp->off > 0 && lp->off < 0x100) {
                        tickValOff = lp->off;
                        iterReg    = lp->rt1;
                    }
                    if (iterReg != 31) {
                        if (auto const ld = decLdrXUimm(tins[j]);
                            ld && ld->rt == 0 && ld->rn == iterReg && ld->off == 8) {
                            for (size_t k = j + 1u; k < std::min(cnt, j + 3u); ++k) {
                                auto const call = decBBl(tins[k], wcrcTickVa + k * 4u);
                                if (call && call->isBl && img.isText(call->target)) {
                                    wcTickVa = call->target;
                                    break;
                                }
                            }
                            if (wcTickVa != 0) break;
                        }
                    }
                    if (tins[j] == kInsnRet && j > 2u) break;
                }
                if (out.worldClockRegistryValuesOff < 0 && tickValOff > 0) {
                    out.worldClockRegistryValuesOff = tickValOff;
                }

                if (wcTickVa != 0) {
                    auto const [wsz, wins, wcnt] = img.getFuncInsns(wcTickVa, 24u);
                    (void)wsz;
                    std::set<int32_t> stoppedOffsets;
                    for (size_t j = 0; j + 1u < wcnt; ++j) {
                        auto const ldb = decLdrbUimm(wins[j]);
                        if (!ldb || ldb->rn != 0 || ldb->off <= 0 || ldb->off >= 0x100) continue;
                        uint32_t const next    = wins[j + 1u];
                        bool const     isTbz0  = (next & 0xFFF8001Fu) == (0x36000000u | ldb->rt);
                        bool const     isTbnz0 = (next & 0xFFF8001Fu) == (0x37000000u | ldb->rt);
                        // CBZ/CBNZ Wt differ only in bit 24; match the loaded register too.
                        bool const isCbzOrCbnz = (next & 0xFE00001Fu) == (0x34000000u | ldb->rt);
                        if (isTbz0 || isTbnz0 || isCbzOrCbnz) stoppedOffsets.insert(ldb->off);
                    }
                    if (stoppedOffsets.size() != 1u) {
                        note("WorldClock::tick expected 1 stopped-flag offset, got " + std::to_string(stoppedOffsets.size()));
                    } else {
                        out.worldClockStoppedFlagOff = *stoppedOffsets.begin();
                        uintptr_t const winStart =
                            (wcTickVa > img.textRange.start + 0x4000u) ? (wcTickVa - 0x4000u) : img.textRange.start;
                        uintptr_t const        winEnd = std::min(img.textRange.end, wcTickVa + 0x2000u);
                        std::vector<uintptr_t> setStoppedHits;
                        if (winStart < winEnd) {
                            auto const*  words = reinterpret_cast<uint32_t const*>(winStart);
                            size_t const n     = static_cast<size_t>((winEnd - winStart) / 4u);
                            for (size_t k = 0; k + 16u < n; ++k) {
                                auto const ldb = decLdrbUimm(words[k]);
                                if (!ldb || ldb->rn != 0 || ldb->off != out.worldClockStoppedFlagOff) continue;
                                // and wR2, w1, #1
                                if ((words[k + 1u] & 0xFFFFFFE0u) != 0x12000020u) continue;
                                uint8_t const r1 = ldb->rt;
                                uint8_t const r2 = static_cast<uint8_t>(words[k + 1u] & 0x1Fu);
                                // cmp wR1, wR2 (or cmp wR2, wR1)
                                uint32_t const w2 = words[k + 2u];
                                if ((w2 & 0xFFE0FC1Fu) != 0x6B00001Fu) continue;
                                uint8_t const cmpRn = static_cast<uint8_t>((w2 >> 5) & 0x1Fu);
                                uint8_t const cmpRm = static_cast<uint8_t>((w2 >> 16) & 0x1Fu);
                                if (!((cmpRn == r1 && cmpRm == r2) || (cmpRn == r2 && cmpRm == r1))) continue;
                                // b.eq <ret>
                                if ((words[k + 3u] & 0xFF00001Fu) != 0x54000000u) continue;
                                // strb wR2, [x?, #stoppedFlagOff] within next 12 instructions
                                bool hasStore = false;
                                for (size_t m = 4u; m < 16u; ++m) {
                                    auto const stb = decStrbUimm(words[k + m]);
                                    if (stb && stb->rt == r2 && stb->off == out.worldClockStoppedFlagOff) {
                                        hasStore = true;
                                        break;
                                    }
                                }
                                if (hasStore) setStoppedHits.push_back(winStart + k * 4u);
                            }
                        }
                        if (setStoppedHits.size() == 1u) {
                            out.worldClockSetStoppedVa = setStoppedHits[0];
                        } else {
                            note(
                                "WorldClock::setStopped expected 1 hit in TU window, got "
                                + std::to_string(setStoppedHits.size())
                            );
                        }
                    }
                } else {
                    note("WorldClockRegistryClient::tick call to WorldClock::tick not found");
                }
            }

            // Older Level::getTime implementations bypass getClock. Adjacency only proposes a
            // candidate: require the destructor to pass the loaded vector begin to cleanup.
            constexpr int32_t vectorBytes = 3 * 8; // AArch64 begin, end, capacity
            if (out.worldClockRegistryValuesOff >= vectorBytes && out.worldClockRegistryKeysOff < 0) {
                int32_t const candOff = out.worldClockRegistryValuesOff - vectorBytes;
                auto const destroysKeys = [&](auto const& scan, uintptr_t fn, bool followHelper) -> bool {
                    if (!img.isText(fn)) return false;
                    auto const [sz, ins, cnt] = img.getFuncInsns(fn, 256u);
                    (void)sz;
                    enum Origin { Unknown, Self, KeysBegin };
                    Origin regs[32]{Self};
                    for (size_t j = 0; j < cnt; ++j) {
                        uint32_t const w = ins[j];
                        if (w == kInsnRet) break;
                        if (auto const branch = decBBl(w, fn + j * 4u)) {
                            // An intra-function jump is not evidence of a cleanup call; drop caller-saved
                            // state across the jump target and keep scanning callee-saved regs.
                            if (!branch->isBl && branch->target >= fn && branch->target < fn + cnt * 4u) {
                                std::fill_n(regs, 19, Unknown);
                                continue;
                            }
                            if (img.isText(branch->target)) {
                                if (regs[0] == KeysBegin) return true; // BL or tail call
                                if (followHelper && regs[0] == Self && scan(scan, branch->target, false)) return true;
                            }
                            if (!branch->isBl) break;
                            std::fill_n(regs, 19, Unknown);
                        } else if (auto const br = decBrBlr(w)) {
                            if (!br->isBlr) break;
                            if (regs[1] == KeysBegin) return true; // allocator->deallocate(x0=alloc, x1=ptr)
                            std::fill_n(regs, 19, Unknown);
                        } else if (auto const mv = decMovXReg(w)) {
                            regs[mv->dst] = regs[mv->src];
                        } else if (auto const ld = decLdrXUimm(w)) {
                            regs[ld->rt] = regs[ld->rn] == Self && ld->off == candOff ? KeysBegin : Unknown;
                        } else if (auto const lp = decLdpXSigned(w)) {
                            regs[lp->rt1] = regs[lp->rn] == Self && lp->off == candOff ? KeysBegin : Unknown;
                            regs[lp->rt2] = Unknown;
                        } else if ((w & 0x3e400000u) == 0x28400000u) { // other integer pair loads
                            regs[w & 31u] = regs[(w >> 10) & 31u] = Unknown;
                        } else if ((w & 0x1c000000u) == 0x10000000u || (w & 0x0e000000u) == 0x0a000000u
                                   || (w & 0x3f000000u) == 0x18000000u
                                   || ((w & 0x3e000000u) == 0x38000000u && (w & 0x00c00000u))) {
                            regs[w & 31u] = Unknown; // arithmetic or another integer load
                        }
                        regs[31] = Unknown;
                    }
                    return false;
                };
                if (candOff >= 8 && candOff != out.worldClockRegistryValuesOff) {
                    auto const tables = img.resolvePrimaryVtable("18WorldClockRegistry");
                    if (tables.size() == 1u) {
                        auto const& slots = tables.front().slots;
                        for (size_t slot = 0; slot < 2u && slot < slots.size(); ++slot) {
                            if (destroysKeys(destroysKeys, slots[slot], true)) {
                                out.worldClockRegistryKeysOff = candOff;
                                break;
                            }
                        }
                    }
                }
            }
        }
        resolveDispatcherNecSlot("Dispatcher_AddActorPacket", out.necAddActorSlot, &out.cnhHandleAddActorVa, true);
        resolveDispatcherNecSlot("Dispatcher_AddPlayerPacket", out.necAddPlayerSlot, &out.cnhHandleAddPlayerVa, true);
        int necAddItemActorSlot = -1;
        resolveDispatcherNecSlot("Dispatcher_AddItemActorPacket", necAddItemActorSlot, &cnhHandleAddItemActorVa, false);
        (void)necAddItemActorSlot;
        resolveDispatcherNecSlot("Dispatcher_PlayerAuthInputPacket", out.necPlayerAuthInputSlot, nullptr, false);
    }
}

} // namespace playback::platform::android::anchors_detail
