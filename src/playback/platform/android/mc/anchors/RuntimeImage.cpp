#include "playback/platform/android/mc/anchors/RuntimeImage.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/anchors/Arm64Decode.h"

#ifndef PLAYBACK_OFFLINE_ELF_LOADER
#include <dlfcn.h>
#include <elf.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <iterator>
#include <set>
#include <thread>

namespace playback::platform::android::anchors_detail {

size_t anchorWorkerCount(size_t maxWorkers) noexcept {
    unsigned int const hw = std::thread::hardware_concurrency();
    if (hw == 0u) return std::min<size_t>(4u, maxWorkers);
    return std::clamp<size_t>(static_cast<size_t>(hw), 1u, maxWorkers);
}

size_t RuntimeImage::workerCount(size_t maxWorkers) const noexcept {
    size_t const cap = (maxWorkerThreads > 0u) ? std::min(maxWorkers, maxWorkerThreads) : maxWorkers;
    return anchorWorkerCount(cap);
}

void RuntimeImage::parseEhFrameHdr() {
    if (ehHdrRange.start == 0 || ehHdrRange.end <= ehHdrRange.start + 4u) return;
    auto const*   base = reinterpret_cast<uint8_t const*>(ehHdrRange.start);
    auto const*   end  = reinterpret_cast<uint8_t const*>(ehHdrRange.end);
    uint8_t const ver  = base[0];
    if (ver != 1u) return;
    uint8_t const ehPtrEnc  = base[1];
    uint8_t const fdeCntEnc = base[2];
    uint8_t const tableEnc  = base[3];
    if (fdeCntEnc == 0xFFu || tableEnc == 0xFFu) return;

    auto const* p = base + 4u;

    auto readSleb = [&](int64_t& out) -> bool {
        uint64_t res = 0;
        unsigned sh  = 0;
        uint8_t  b   = 0;
        do {
            if (p >= end || sh >= 64u) return false;
            b    = *p++;
            res |= static_cast<uint64_t>(b & 0x7Fu) << sh;
            sh  += 7u;
        } while ((b & 0x80u) != 0);
        if (sh < 64u && (b & 0x40u) != 0) res |= (~0ULL << sh);
        out = static_cast<int64_t>(res);
        return true;
    };

    auto readUleb = [&](uint64_t& out) -> bool {
        uint64_t res = 0;
        unsigned sh  = 0;
        uint8_t  b   = 0;
        do {
            if (p >= end || sh >= 64u) return false;
            b    = *p++;
            res |= static_cast<uint64_t>(b & 0x7Fu) << sh;
            sh  += 7u;
        } while ((b & 0x80u) != 0);
        out = res;
        return true;
    };

    auto readEnc = [&](uint8_t enc, uint64_t& val) -> bool {
        if (enc == 0xFFu) return false;
        uintptr_t const curVa    = reinterpret_cast<uintptr_t>(p);
        uint8_t const   fmt      = enc & 0x0Fu;
        uint8_t const   app      = enc & 0x70u;
        int64_t         sval     = 0;
        uint64_t        uval     = 0;
        bool            isSigned = false;

        switch (fmt) {
        case 0x01u: {
            if (!readUleb(uval)) return false;
            break;
        }
        case 0x02u: {
            if (p + 2 > end) return false;
            uint16_t v = 0;
            std::memcpy(&v, p, 2);
            p    += 2;
            uval  = v;
            break;
        }
        case 0x03u: {
            if (p + 4 > end) return false;
            uint32_t v = 0;
            std::memcpy(&v, p, 4);
            p    += 4;
            uval  = v;
            break;
        }
        case 0x04u: {
            if (p + 8 > end) return false;
            std::memcpy(&uval, p, 8);
            p += 8;
            break;
        }
        case 0x09u: {
            isSigned = true;
            if (!readSleb(sval)) return false;
            break;
        }
        case 0x0Au: {
            isSigned = true;
            if (p + 2 > end) return false;
            int16_t v = 0;
            std::memcpy(&v, p, 2);
            p    += 2;
            sval  = v;
            break;
        }
        case 0x0Bu: {
            isSigned = true;
            if (p + 4 > end) return false;
            int32_t v = 0;
            std::memcpy(&v, p, 4);
            p    += 4;
            sval  = v;
            break;
        }
        case 0x0Cu: {
            isSigned = true;
            if (p + 8 > end) return false;
            std::memcpy(&sval, p, 8);
            p += 8;
            break;
        }
        default:
            return false;
        }

        int64_t const relVal = isSigned ? sval : static_cast<int64_t>(uval);
        if (app == 0x00u) {
            val = isSigned ? static_cast<uint64_t>(sval) : uval;
        } else if (app == 0x10u) {
            val = static_cast<uint64_t>(static_cast<int64_t>(curVa) + relVal);
        } else if (app == 0x30u) {
            val = static_cast<uint64_t>(static_cast<int64_t>(ehHdrRange.start) + relVal);
        } else {
            return false;
        }
        return true;
    };

    uint64_t dummyPtr = 0;
    if (ehPtrEnc != 0xFFu && !readEnc(ehPtrEnc, dummyPtr)) return;
    uint64_t fdeCount = 0;
    if (!readEnc(fdeCntEnc, fdeCount)) return;
    if (fdeCount > 2000000u) return;

    // Fast path for DW_EH_PE_datarel | DW_EH_PE_sdata4 (0x3Bu)
    if (tableEnc == 0x3Bu) {
        struct Entry {
            int32_t initLoc;
            int32_t fdeOff;
        };
        size_t const avail = static_cast<size_t>(end - p) / sizeof(Entry);
        size_t const n     = std::min<size_t>(static_cast<size_t>(fdeCount), avail);
        ehStarts.reserve(n);
        auto const* entries = reinterpret_cast<Entry const*>(p);
        for (size_t i = 0; i < n; ++i) {
            uintptr_t const loc = static_cast<uintptr_t>(
                static_cast<int64_t>(ehHdrRange.start) + static_cast<int64_t>(entries[i].initLoc)
            );
            if (loc >= rxMain.start && loc < rxMain.end) {
                ehStarts.push_back(loc);
            }
        }
    } else {
        ehStarts.reserve(static_cast<size_t>(fdeCount));
        for (uint64_t i = 0; i < fdeCount; ++i) {
            uint64_t loc = 0;
            uint64_t fde = 0;
            if (!readEnc(tableEnc, loc) || !readEnc(tableEnc, fde)) break;
            if (loc >= rxMain.start && loc < rxMain.end) {
                ehStarts.push_back(static_cast<uintptr_t>(loc));
            }
        }
    }
    std::sort(ehStarts.begin(), ehStarts.end());
    ehStarts.erase(std::unique(ehStarts.begin(), ehStarts.end()), ehStarts.end());
}

void RuntimeImage::buildRelroIndex() {
    if (relroRange.start == 0 || relroRange.end <= relroRange.start + 8u) return;
    size_t const count = static_cast<size_t>((relroRange.end - relroRange.start) / 8u);
    auto const*  words = reinterpret_cast<uint64_t const*>(relroRange.start);
    relroSorted.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        // Only the address lookup index uses normalized keys. RELRO also contains raw constants.
        uintptr_t const v = mc::stripTag(words[i]);
        if (v != 0) {
            relroSorted.emplace_back(v, static_cast<uint32_t>(i));
        }
    }
    std::sort(relroSorted.begin(), relroSorted.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
}

bool RuntimeImage::isText(uintptr_t va) const noexcept {
    return va >= textRange.start && va < textRange.end && (va & 3u) == 0u;
}

bool RuntimeImage::isRodata(uintptr_t va) const noexcept {
    for (auto const& r : roRanges) {
        if (va >= r.start && va < r.end) return true;
    }
    return false;
}

bool RuntimeImage::isInAllExec(uintptr_t va) const noexcept {
    for (auto const& r : allExecRanges) {
        if (va >= r.start && va < r.end) return true;
    }
    return false;
}

bool RuntimeImage::isPureVirtual(uintptr_t va) const noexcept {
    if (va == 0 || (va & 3u) != 0u) return false;
    if ((cxaPureVirtual != 0 && va == cxaPureVirtual) || (cxaDeletedVirtual != 0 && va == cxaDeletedVirtual)) {
        return true;
    }
#ifndef PLAYBACK_OFFLINE_ELF_LOADER
    if ((va >> 48) == 0 && va >= 0x1000000u && !(va >= rxMain.start && va < rxMain.end)
        && !(va >= relroRange.start && va < relroRange.end) && !isRodata(va)) {
        Dl_info dli{};
        if (::dladdr(reinterpret_cast<void const*>(va), &dli) != 0 && dli.dli_sname != nullptr) {
            std::string_view const nm(dli.dli_sname);
            if (nm.find("pure_virtual") != std::string_view::npos
                || nm.find("deleted_virtual") != std::string_view::npos) {
                return true;
            }
        }
    }
#endif
    return false;
}

bool RuntimeImage::isVtableSlotStrict(uintptr_t va) const noexcept {
    if (va == 0 || (va & 3u) != 0u) return false;
    if (isText(va)) return true;
    return isPureVirtual(va);
}

uint32_t RuntimeImage::readRelroU32(uintptr_t va) const noexcept {
    uint32_t val = 0;
    std::memcpy(&val, reinterpret_cast<void const*>(va), sizeof(val));
    return val;
}

uint64_t RuntimeImage::readRelroU64(uintptr_t va) const noexcept {
    uint64_t val = 0;
    std::memcpy(&val, reinterpret_cast<void const*>(va), sizeof(val));
    return val;
}

int64_t RuntimeImage::readRelroI64(uintptr_t va) const noexcept {
    int64_t val = 0;
    std::memcpy(&val, reinterpret_cast<void const*>(va), sizeof(val));
    return val;
}

bool RuntimeImage::isPltStub(uintptr_t va) const noexcept {
    if (!isText(va)) return false;
    if (!ehStarts.empty() && va > ehStarts.back()) {
        auto const [ins, cnt] = getInsns(va, 1u);
        if (cnt == 1u && (ins[0] & 0x9F00001Fu) == 0x90000010u) {
            return true;
        }
    }
    return false;
}

size_t RuntimeImage::funcSize(uintptr_t fnVa) const noexcept {
    if (!isText(fnVa) || isPltStub(fnVa)) return 0;
    auto const [st, en] = funcBounds(fnVa);
    return (en > st) ? static_cast<size_t>(en - st) : 0u;
}

uintptr_t RuntimeImage::resolveVeneer(uintptr_t va) const noexcept {
    for (int hop = 0; hop < 4 && isText(va) && !isPltStub(va); ++hop) {
        auto const [ins, cnt] = getInsns(va, 1u);
        if (cnt != 1u) break;
        auto const br = decBBl(ins[0], va);
        if (!br || br->isBl || !isText(br->target) || isPltStub(br->target)) break;
        va = br->target;
    }
    return va;
}

bool RuntimeImage::isReadableAddr(uintptr_t va, size_t len) const noexcept {
    if (va == 0 || len == 0) return false;
    uintptr_t const clean = mc::stripTag(va);
    if (clean > UINTPTR_MAX - len) return false;
    uintptr_t const end     = clean + len;
    auto            inRange = [clean, end](AddrRange const& r) noexcept {
        return r.start != 0 && clean >= r.start && end <= r.end;
    };
    if (inRange(relroRange) || inRange(rxMain)) return true;
    for (auto const& r : rwRanges) {
        if (inRange(r)) return true;
    }
    for (auto const& r : roRanges) {
        if (inRange(r)) return true;
    }
    return false;
}

uintptr_t RuntimeImage::resolveCallTarget(uintptr_t targetVa) const noexcept {
    for (int hop = 0; hop < 2 && isText(targetVa) && !isPltStub(targetVa); ++hop) {
        auto const [ins, cnt] = getInsns(targetVa, 1u);
        if (cnt != 1u) break;
        auto const br = decBBl(ins[0], targetVa);
        if (!br || br->isBl || !isText(br->target)) break;
        targetVa = br->target;
    }
    if (isText(targetVa)) {
        auto const [ins, cnt] = getInsns(targetVa, 5u);
        size_t const idx      = (cnt >= 1u && ins[0] == 0xD503245Fu) ? 1u : 0u;
        if (cnt >= idx + 3u) {
            auto const ad       = decAdrp(ins[idx], targetVa + idx * 4u);
            auto const ld       = decLdrXUimm(ins[idx + 1u]);
            bool       hasBrX17 = false;
            for (size_t k = idx + 2u; k < cnt; ++k) {
                auto const br = decBrBlr(ins[k]);
                if (br && !br->isBlr && br->rn == 17u) {
                    hasBrX17 = true;
                    break;
                }
            }
            if (ad && ad->rd == 16u && ld && ld->rn == 16u && ld->rt == 17u && hasBrX17) {
                uintptr_t const gotVa = ad->page + static_cast<uintptr_t>(ld->off);
                if (loadBias != 0 && isReadableAddr(gotVa, sizeof(uintptr_t))) {
                    uintptr_t const resolved = mc::stripTag(readRelroU64(gotVa));
                    if (resolved != 0) {
                        return resolved;
                    }
                }
            }
        }
    }
    return mc::stripTag(targetVa);
}

uintptr_t RuntimeImage::findPltStubBySymbol(std::string_view symbolName, bool prefix) const noexcept {
    if (dynsymAddr == 0 || dynstrRange.start == 0 || jmprelRange.start == 0 || loadBias == 0) {
        return 0;
    }
    uintptr_t targetGotVa = 0;
    for (uintptr_t p = jmprelRange.start; p + sizeof(Elf64_Rela) <= jmprelRange.end; p += sizeof(Elf64_Rela)) {
        Elf64_Rela r{};
        std::memcpy(&r, reinterpret_cast<void const*>(p), sizeof(r));
        uint32_t const symIdx = static_cast<uint32_t>(r.r_info >> 32);
        Elf64_Sym      sym{};
        std::memcpy(
            &sym,
            reinterpret_cast<void const*>(dynsymAddr + static_cast<size_t>(symIdx) * sizeof(Elf64_Sym)),
            sizeof(sym)
        );
        uintptr_t const strOff = dynstrRange.start + sym.st_name;
        if (strOff >= dynstrRange.end) continue;
        auto const*  s     = reinterpret_cast<char const*>(strOff);
        size_t const avail = static_cast<size_t>(dynstrRange.end - strOff);
        if (avail > symbolName.size() && std::memcmp(s, symbolName.data(), symbolName.size()) == 0
            && (prefix || s[symbolName.size()] == '\0')) {
            targetGotVa = loadBias + static_cast<uintptr_t>(r.r_offset);
            break;
        }
    }
    if (targetGotVa == 0 || textRange.start >= textRange.end) return 0;

    auto scanPltRange = [&](uintptr_t startVa, uintptr_t endVa) noexcept -> uintptr_t {
        if (startVa < textRange.start) startVa = textRange.start;
        if (endVa > textRange.end) endVa = textRange.end;
        if (endVa < startVa + 12u) return 0;
        for (uintptr_t va = startVa; va + 12u <= endVa; va += 4u) {
            auto const [ins, cnt] = getInsns(va, 4u);
            if (cnt < 3u) break;
            auto const ad = decAdrp(ins[0], va);
            if (!ad || ad->rd != 16u) continue;
            auto const ld = decLdrXUimm(ins[1]);
            if (!ld || ld->rn != 16u || ld->rt != 17u) continue;
            if (ad->page + static_cast<uintptr_t>(ld->off) != targetGotVa) continue;
            bool hasBrX17 = false;
            for (size_t k = 2u; k < cnt; ++k) {
                auto const br = decBrBlr(ins[k]);
                if (br && !br->isBlr && br->rn == 17u) {
                    hasBrX17 = true;
                    break;
                }
            }
            if (!hasBrX17) continue;
            if (va >= textRange.start + 4u) {
                auto const [prev, pCnt] = getInsns(va - 4u, 1u);
                if (pCnt == 1u && prev[0] == 0xD503245Fu) {
                    return va - 4u;
                }
            }
            return va;
        }
        return 0;
    };

    if (!ehStarts.empty() && ehStarts.back() >= textRange.start && ehStarts.back() < textRange.end) {
        if (uintptr_t const hit = scanPltRange(ehStarts.back(), textRange.end); hit != 0) {
            return hit;
        }
    }
    return scanPltRange(textRange.start, textRange.end);
}

std::pair<uintptr_t, uintptr_t> RuntimeImage::funcBounds(uintptr_t pc) const noexcept {
    if (ehStarts.empty()) {
        return {pc, pc + 0x400u};
    }
    auto it = std::upper_bound(ehStarts.begin(), ehStarts.end(), pc);
    if (it == ehStarts.begin()) {
        return {pc, pc + 0x400u};
    }
    uintptr_t const start = *std::prev(it);
    uintptr_t       end   = (it != ehStarts.end()) ? *it : (start + 0x1000u);
    if (end > textRange.end) end = textRange.end;
    if (end <= start) end = std::min(start + 0x400u, textRange.end);
    if (end - start > 0x20000u) end = start + 0x20000u;
    return {start, end};
}

std::pair<uint32_t const*, size_t> RuntimeImage::getInsns(uintptr_t startVa, size_t maxCount) const noexcept {
    if (!isText(startVa)) return {nullptr, 0};
    size_t const avail = static_cast<size_t>((textRange.end - startVa) / 4u);
    size_t const cnt   = std::min(maxCount, avail);
    return {reinterpret_cast<uint32_t const*>(startVa), cnt};
}

std::tuple<size_t, uint32_t const*, size_t> RuntimeImage::getFuncInsns(uintptr_t fnVa, size_t maxInsns) const noexcept {
    auto const [st, en] = funcBounds(fnVa);
    if (fnVa < textRange.start || fnVa >= textRange.end || en <= fnVa) {
        return {0, nullptr, 0};
    }
    size_t const cnt         = std::min(maxInsns, std::max<size_t>(1u, static_cast<size_t>((en - fnVa) / 4u)));
    auto const [ptr, actual] = getInsns(fnVa, cnt);
    return {static_cast<size_t>(en - st), ptr, actual};
}

std::vector<uintptr_t> RuntimeImage::findRelroRefs(uintptr_t targetVa) const {
    targetVa = mc::stripTag(targetVa);
    std::vector<uintptr_t> refs;
    auto const             lo =
        std::lower_bound(relroSorted.begin(), relroSorted.end(), targetVa, [](auto const& entry, uintptr_t val) {
            return entry.first < val;
        });
    for (auto it = lo; it != relroSorted.end() && it->first == targetVa; ++it) {
        refs.push_back(relroRange.start + static_cast<uintptr_t>(it->second) * 8u);
    }
    std::sort(refs.begin(), refs.end());
    return refs;
}

std::vector<uintptr_t> RuntimeImage::findRodataCstrExact(std::string_view s) const {
    std::vector<uintptr_t> res;
    if (s.empty()) return res;
    size_t const numThreads = workerCount();
    for (auto const& r : roRanges) {
        auto const*  base = reinterpret_cast<uint8_t const*>(r.start);
        size_t const len  = static_cast<size_t>(r.end - r.start);
        if (len < s.size() + 1u) continue;

        if (std::memcmp(base, s.data(), s.size()) == 0 && base[s.size()] == 0) {
            res.push_back(r.start);
        }

        size_t const scanEnd = len - s.size();
        if (scanEnd <= 1u) continue;
        size_t const total = scanEnd - 1u;

        if (numThreads <= 1u || total < (256u * 1024u)) {
            size_t pos = 1u;
            while (pos < scanEnd) {
                void const* hit = std::memchr(base + pos, static_cast<unsigned char>(s[0]), scanEnd - pos);
                if (!hit) break;
                size_t const idx = static_cast<size_t>(static_cast<uint8_t const*>(hit) - base);
                if (base[idx - 1u] == 0 && base[idx + s.size()] == 0
                    && std::memcmp(base + idx, s.data(), s.size()) == 0) {
                    res.push_back(r.start + idx);
                }
                pos = idx + 1u;
            }
        } else {
            std::vector<std::vector<uintptr_t>> chunks(numThreads);
            std::vector<std::thread>            threads;
            threads.reserve(numThreads - 1u);
            auto worker = [&](size_t t) {
                size_t const cStart = 1u + (total * t) / numThreads;
                size_t const cEnd   = 1u + (total * (t + 1u)) / numThreads;
                size_t       pos    = cStart;
                auto&        local  = chunks[t];
                while (pos < cEnd) {
                    void const* hit = std::memchr(base + pos, static_cast<unsigned char>(s[0]), cEnd - pos);
                    if (!hit) break;
                    size_t const idx = static_cast<size_t>(static_cast<uint8_t const*>(hit) - base);
                    if (base[idx - 1u] == 0 && base[idx + s.size()] == 0
                        && std::memcmp(base + idx, s.data(), s.size()) == 0) {
                        local.push_back(r.start + idx);
                    }
                    pos = idx + 1u;
                }
            };
            for (size_t t = 1u; t < numThreads; ++t) {
                threads.emplace_back(worker, t);
            }
            worker(0u);
            for (auto& th : threads) th.join();
            for (auto const& c : chunks) {
                res.insert(res.end(), c.begin(), c.end());
            }
        }
    }
    return res;
}

RodataExactCache RuntimeImage::findRodataCstrExactBatch(std::vector<std::string_view> const& queries) const {
    RodataExactCache results;
    if (queries.empty() || roRanges.empty()) return results;

    struct ByteGroup {
        uint8_t                       c0 = 0;
        std::vector<std::string_view> strs;
    };
    std::array<int, 256> groupIdx{};
    groupIdx.fill(-1);
    std::vector<ByteGroup> groups;

    for (std::string_view q : queries) {
        if (q.empty()) continue;
        if (!results.try_emplace(q).second) continue;
        uint8_t const c0 = static_cast<uint8_t>(q[0]);
        if (groupIdx[c0] < 0) {
            groupIdx[c0] = static_cast<int>(groups.size());
            groups.push_back(ByteGroup{c0, {q}});
        } else {
            groups[static_cast<size_t>(groupIdx[c0])].strs.push_back(q);
        }
    }
    if (groups.empty()) return results;

    size_t const        numThreads = std::min(workerCount(), groups.size());
    std::atomic<size_t> nextGroup{0u};

    auto worker = [&]() {
        while (true) {
            size_t const gIdx = nextGroup.fetch_add(1u, std::memory_order_relaxed);
            if (gIdx >= groups.size()) break;
            auto const&   g  = groups[gIdx];
            uint8_t const c0 = g.c0;
            for (auto const& r : roRanges) {
                auto const*  base = reinterpret_cast<uint8_t const*>(r.start);
                size_t const len  = static_cast<size_t>(r.end - r.start);
                if (len < 2u) continue;

                if (base[0] == c0) {
                    for (std::string_view s : g.strs) {
                        if (len >= s.size() + 1u && base[s.size()] == 0 && std::memcmp(base, s.data(), s.size()) == 0) {
                            results[s].push_back(r.start);
                        }
                    }
                }

                size_t pos = 1u;
                while (pos < len) {
                    void const* hit = std::memchr(base + pos, c0, len - pos);
                    if (!hit) break;
                    size_t const idx = static_cast<size_t>(static_cast<uint8_t const*>(hit) - base);
                    if (base[idx - 1u] == 0) {
                        for (std::string_view s : g.strs) {
                            if (idx + s.size() < len && base[idx + s.size()] == 0
                                && std::memcmp(base + idx, s.data(), s.size()) == 0) {
                                results[s].push_back(r.start + idx);
                            }
                        }
                    }
                    pos = idx + 1u;
                }
            }
        }
    };

    if (numThreads <= 1u) {
        worker();
    } else {
        std::vector<std::thread> threads;
        threads.reserve(numThreads - 1u);
        for (size_t t = 1u; t < numThreads; ++t) {
            threads.emplace_back(worker);
        }
        worker();
        for (auto& th : threads) th.join();
    }
    return results;
}

std::vector<uintptr_t> RuntimeImage::findRodataCstrTail(std::string_view s) const {
    std::vector<uintptr_t> res;
    if (s.empty()) return res;
    size_t const numThreads = workerCount();
    for (auto const& r : roRanges) {
        auto const*  base = reinterpret_cast<uint8_t const*>(r.start);
        size_t const len  = static_cast<size_t>(r.end - r.start);
        if (len < s.size() + 1u) continue;

        size_t const scanEnd = len - s.size();
        if (numThreads <= 1u || scanEnd < (256u * 1024u)) {
            size_t pos = 0;
            while (pos < scanEnd) {
                void const* hit = std::memchr(base + pos, static_cast<unsigned char>(s[0]), scanEnd - pos);
                if (!hit) break;
                size_t const idx = static_cast<size_t>(static_cast<uint8_t const*>(hit) - base);
                if (base[idx + s.size()] == 0 && std::memcmp(base + idx, s.data(), s.size()) == 0) {
                    res.push_back(r.start + idx);
                }
                pos = idx + 1u;
            }
        } else {
            std::vector<std::vector<uintptr_t>> chunks(numThreads);
            std::vector<std::thread>            threads;
            threads.reserve(numThreads - 1u);
            auto worker = [&](size_t t) {
                size_t const cStart = (scanEnd * t) / numThreads;
                size_t const cEnd   = (scanEnd * (t + 1u)) / numThreads;
                size_t       pos    = cStart;
                auto&        local  = chunks[t];
                while (pos < cEnd) {
                    void const* hit = std::memchr(base + pos, static_cast<unsigned char>(s[0]), cEnd - pos);
                    if (!hit) break;
                    size_t const idx = static_cast<size_t>(static_cast<uint8_t const*>(hit) - base);
                    if (base[idx + s.size()] == 0 && std::memcmp(base + idx, s.data(), s.size()) == 0) {
                        local.push_back(r.start + idx);
                    }
                    pos = idx + 1u;
                }
            };
            for (size_t t = 1u; t < numThreads; ++t) {
                threads.emplace_back(worker, t);
            }
            worker(0u);
            for (auto& th : threads) th.join();
            for (auto const& c : chunks) {
                res.insert(res.end(), c.begin(), c.end());
            }
        }
    }
    return res;
}

RodataExactCache RuntimeImage::findRodataCstrTailBatch(std::vector<std::string_view> const& queries) const {
    RodataExactCache results;
    if (queries.empty() || roRanges.empty()) return results;

    std::vector<std::string_view> uniqueQueries;
    uniqueQueries.reserve(queries.size());
    for (std::string_view q : queries) {
        if (q.empty()) continue;
        if (results.try_emplace(q).second) {
            uniqueQueries.push_back(q);
        }
    }
    if (uniqueQueries.empty()) return results;
    if (uniqueQueries.size() == 1u) {
        results[uniqueQueries[0]] = findRodataCstrTail(uniqueQueries[0]);
        return results;
    }

    size_t minLen = uniqueQueries[0].size();
    for (std::string_view q : uniqueQueries) {
        minLen = std::min(minLen, q.size());
    }

    for (auto const& r : roRanges) {
        auto const*  base = reinterpret_cast<uint8_t const*>(r.start);
        size_t const len  = static_cast<size_t>(r.end - r.start);
        if (len < minLen + 1u) continue;

        size_t const                                     numThreads = (len >= (256u * 1024u)) ? workerCount() : 1u;
        std::vector<std::vector<std::vector<uintptr_t>>> chunks(
            numThreads,
            std::vector<std::vector<uintptr_t>>(uniqueQueries.size())
        );
        constexpr size_t kTileBytes = 256u * 1024u;

        auto worker = [&](size_t t) {
            size_t const cStart = (len * t) / numThreads;
            size_t const cEnd   = (len * (t + 1u)) / numThreads;
            auto&        local  = chunks[t];
            for (size_t bStart = cStart; bStart < cEnd; bStart += kTileBytes) {
                size_t const bEnd = std::min(bStart + kTileBytes, cEnd);
                for (size_t qIdx = 0u; qIdx < uniqueQueries.size(); ++qIdx) {
                    std::string_view const s = uniqueQueries[qIdx];
                    if (len < s.size() + 1u) continue;
                    size_t const scanEnd = std::min(bEnd, len - s.size());
                    size_t       pos     = bStart;
                    auto&        dst     = local[qIdx];
                    while (pos < scanEnd) {
                        void const* hit = std::memchr(base + pos, static_cast<unsigned char>(s[0]), scanEnd - pos);
                        if (!hit) break;
                        size_t const idx = static_cast<size_t>(static_cast<uint8_t const*>(hit) - base);
                        if (base[idx + s.size()] == 0 && std::memcmp(base + idx, s.data(), s.size()) == 0) {
                            dst.push_back(r.start + idx);
                        }
                        pos = idx + 1u;
                    }
                }
            }
        };

        if (numThreads <= 1u) {
            worker(0u);
        } else {
            std::vector<std::thread> threads;
            threads.reserve(numThreads - 1u);
            for (size_t t = 1u; t < numThreads; ++t) {
                threads.emplace_back(worker, t);
            }
            worker(0u);
            for (auto& th : threads) th.join();
        }

        for (size_t qIdx = 0u; qIdx < uniqueQueries.size(); ++qIdx) {
            auto& dst = results[uniqueQueries[qIdx]];
            for (size_t t = 0u; t < numThreads; ++t) {
                auto const& src = chunks[t][qIdx];
                dst.insert(dst.end(), src.begin(), src.end());
            }
        }
    }
    for (std::string_view q : uniqueQueries) {
        auto& dst = results[q];
        std::sort(dst.begin(), dst.end());
    }
    return results;
}

std::vector<std::vector<std::pair<uintptr_t, std::string>>>
RuntimeImage::findRodataCstrSubstrBatch(std::vector<RodataSubstrQuery> const& queries) const {
    std::vector<std::vector<std::pair<uintptr_t, std::string>>> results(queries.size());
    if (queries.empty() || roRanges.empty()) return results;

    for (auto const& r : roRanges) {
        auto const*  base = reinterpret_cast<uint8_t const*>(r.start);
        size_t const len  = static_cast<size_t>(r.end - r.start);
        if (len < 2u) continue;

        std::vector<size_t> activeIndices;
        activeIndices.reserve(queries.size());
        for (size_t qIdx = 0u; qIdx < queries.size(); ++qIdx) {
            auto const& q = queries[qIdx];
            if (q.sub.empty() || q.limit == 0u || results[qIdx].size() >= q.limit) continue;
            if (len < q.sub.size() + 1u) continue;
            activeIndices.push_back(qIdx);
        }
        if (activeIndices.empty()) continue;

        size_t const numThreads = (len >= (256u * 1024u)) ? workerCount() : 1u;
        std::vector<std::vector<std::vector<std::pair<uintptr_t, std::string>>>> chunks(
            numThreads,
            std::vector<std::vector<std::pair<uintptr_t, std::string>>>(activeIndices.size())
        );
        constexpr size_t kTileBytes = 256u * 1024u;

        auto worker = [&](size_t t) {
            size_t const cStart = (len * t) / numThreads;
            size_t const cEnd   = (len * (t + 1u)) / numThreads;
            auto&        local  = chunks[t];
            for (size_t bStart = cStart; bStart < cEnd; bStart += kTileBytes) {
                size_t const bEnd = std::min(bStart + kTileBytes, cEnd);
                for (size_t aIdx = 0u; aIdx < activeIndices.size(); ++aIdx) {
                    size_t const qIdx   = activeIndices[aIdx];
                    auto const&  q      = queries[qIdx];
                    size_t const remLim = q.limit - results[qIdx].size();
                    auto&        dst    = local[aIdx];
                    if (dst.size() >= remLim) continue;

                    size_t const subLen    = q.sub.size();
                    size_t const maxIdxEnd = std::min(bEnd, len - subLen + 1u);
                    size_t       pos       = bStart;
                    while (pos < maxIdxEnd && dst.size() < remLim) {
                        void const* hit =
                            std::memchr(base + pos, static_cast<unsigned char>(q.sub[0]), maxIdxEnd - pos);
                        if (!hit) break;
                        size_t const idx = static_cast<size_t>(static_cast<uint8_t const*>(hit) - base);
                        if (std::memcmp(base + idx, q.sub.data(), subLen) == 0) {
                            size_t const sStart = (idx > 240u) ? (idx - 240u) : 0u;
                            size_t       s      = idx;
                            while (s > sStart && base[s - 1u] != 0) --s;
                            if (s > 0 && base[s - 1u] != 0) {
                                pos = idx + 1u;
                                continue;
                            }
                            size_t const eMax = std::min(len, idx + 240u);
                            size_t       e    = idx + subLen;
                            while (e < eMax && base[e] != 0) ++e;
                            if (e < eMax && base[e] == 0) {
                                bool printable = true;
                                for (size_t k = s; k < e; ++k) {
                                    if (base[k] < 0x20u || base[k] > 0x7Eu) {
                                        printable = false;
                                        break;
                                    }
                                }
                                if (printable) {
                                    dst.emplace_back(
                                        r.start + s,
                                        std::string(reinterpret_cast<char const*>(base + s), e - s)
                                    );
                                }
                                pos = e + 1u;
                                continue;
                            }
                        }
                        pos = idx + 1u;
                    }
                }
            }
        };

        if (numThreads <= 1u) {
            worker(0u);
        } else {
            std::vector<std::thread> threads;
            threads.reserve(numThreads - 1u);
            for (size_t t = 1u; t < numThreads; ++t) {
                threads.emplace_back(worker, t);
            }
            worker(0u);
            for (auto& th : threads) th.join();
        }

        for (size_t aIdx = 0u; aIdx < activeIndices.size(); ++aIdx) {
            size_t const                                   qIdx = activeIndices[aIdx];
            std::vector<std::pair<uintptr_t, std::string>> rangeHits;
            for (size_t t = 0u; t < numThreads; ++t) {
                for (auto& item : chunks[t][aIdx]) {
                    rangeHits.push_back(std::move(item));
                }
            }
            if (rangeHits.empty()) continue;
            std::sort(rangeHits.begin(), rangeHits.end(), [](auto const& a, auto const& b) {
                return a.first < b.first;
            });
            rangeHits.erase(
                std::unique(
                    rangeHits.begin(),
                    rangeHits.end(),
                    [](auto const& a, auto const& b) { return a.first == b.first; }
                ),
                rangeHits.end()
            );
            auto&        dst  = results[qIdx];
            size_t const take = std::min(rangeHits.size(), queries[qIdx].limit - dst.size());
            for (size_t k = 0u; k < take; ++k) {
                dst.push_back(std::move(rangeHits[k]));
            }
        }
    }
    for (auto& vec : results) {
        std::sort(vec.begin(), vec.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
    }
    return results;
}

std::vector<std::pair<uintptr_t, std::string>>
RuntimeImage::findRodataCstrSubstr(std::string_view sub, size_t limit) const {
    if (sub.empty() || limit == 0u) return {};
    auto res = findRodataCstrSubstrBatch({
        RodataSubstrQuery{sub, limit}
    });
    return std::move(res[0]);
}

std::optional<std::string> RuntimeImage::readRodataCstr(uintptr_t va, size_t maxLen) const {
    for (auto const& r : roRanges) {
        if (va >= r.start && va < r.end) {
            auto const*  p     = reinterpret_cast<char const*>(va);
            size_t const avail = std::min<size_t>(maxLen, static_cast<size_t>(r.end - va));
            size_t       n     = 0;
            while (n < avail && p[n] != '\0') ++n;
            return std::string(p, n);
        }
    }
    return std::nullopt;
}

std::vector<int32_t> RuntimeImage::extractBlrVoffs(uintptr_t fnVa, size_t maxInsns) const {
    std::vector<int32_t> voffs;
    auto const [sz, insns, cnt] = getFuncInsns(fnVa, maxInsns);
    (void)sz;
    if (!insns || cnt == 0) return voffs;
    for (size_t k = 1u; k < cnt; ++k) {
        auto const br = decBrBlr(insns[k]);
        if (!br || !br->isBlr) continue;
        size_t const jMin = (k > 5u) ? (k - 5u) : 0u;
        for (size_t j = k; j-- > jMin;) {
            if (auto const dl = decLdrXUimm(insns[j]); dl && dl->rt == br->rn) {
                if (dl->off > 0 && (dl->off % 8) == 0) {
                    voffs.push_back(dl->off);
                }
                break;
            }
        }
    }
    return voffs;
}

std::unordered_map<uintptr_t, std::vector<uintptr_t>>
RuntimeImage::findAdrpAddXrefsBatch(std::vector<uintptr_t> const& targetVas, size_t window) const {
    std::unordered_map<uintptr_t, std::vector<uintptr_t>> results;
    if (targetVas.empty() || textRange.start >= textRange.end) return results;

    std::vector<uintptr_t> uniqueVas;
    uniqueVas.reserve(targetVas.size());
    std::unordered_map<uintptr_t, std::vector<std::pair<uint32_t, size_t>>> byPage;
    std::array<uint64_t, 64>                                                pageBloom{};
    for (uintptr_t va : targetVas) {
        if (va == 0) continue;
        if (!results.try_emplace(va).second) continue;
        size_t const vaIdx = uniqueVas.size();
        uniqueVas.push_back(va);
        uintptr_t const page = va & ~uintptr_t{0xFFFu};
        uint32_t const  off  = static_cast<uint32_t>(va & 0xFFFu);
        byPage[page].emplace_back(off, vaIdx);
        uint64_t const h   = (static_cast<uint64_t>(page >> 12) * 0x9E3779B97F4A7C15ULL) >> 52;
        pageBloom[h >> 6] |= (1ULL << (h & 63u));
    }
    if (byPage.empty()) return results;

    auto const*  insns      = reinterpret_cast<uint32_t const*>(textRange.start);
    size_t const n          = static_cast<size_t>((textRange.end - textRange.start) / 4u);
    size_t const numThreads = (n >= 262144u) ? workerCount() : 1u;

    auto scanChunk = [&](size_t cStart, size_t cEnd, std::vector<std::vector<uintptr_t>>& localHits) {
        for (size_t i = cStart; i < cEnd; ++i) {
            uint32_t const w = insns[i];
            if ((w & 0x9F000000u) != 0x90000000u) continue;
            uintptr_t const pc   = textRange.start + i * 4u;
            auto const      adrp = decAdrp(w, pc);
            if (!adrp) continue;
            uint64_t const h = (static_cast<uint64_t>(adrp->page >> 12) * 0x9E3779B97F4A7C15ULL) >> 52;
            if ((pageBloom[h >> 6] & (1ULL << (h & 63u))) == 0) continue;
            auto pageIt = byPage.find(adrp->page);
            if (pageIt == byPage.end()) continue;

            auto const&  wants = pageIt->second;
            size_t const endJ  = std::min(i + 1u + window, n);
            for (size_t j = i + 1u; j < endJ; ++j) {
                uint32_t const w2 = insns[j];
                if ((w2 & 0xFFC00000u) == 0x91000000u && ((w2 >> 5) & 0x1Fu) == adrp->rd) {
                    uint32_t const imm12 = (w2 >> 10) & 0xFFFu;
                    for (auto const& [wantOff, vaIdx] : wants) {
                        if (wantOff == imm12) {
                            localHits[vaIdx].push_back(pc);
                        }
                    }
                    break;
                }
                if ((w2 & 0x9F000000u) == 0x90000000u && (w2 & 0x1Fu) == adrp->rd) {
                    break;
                }
            }
        }
    };

    std::vector<std::vector<std::vector<uintptr_t>>> threadHits(
        numThreads,
        std::vector<std::vector<uintptr_t>>(uniqueVas.size())
    );
    if (numThreads <= 1u) {
        scanChunk(0u, n, threadHits[0]);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(numThreads - 1u);
        for (size_t t = 1u; t < numThreads; ++t) {
            size_t const cStart = (n * t) / numThreads;
            size_t const cEnd   = (n * (t + 1u)) / numThreads;
            threads.emplace_back([&, t, cStart, cEnd]() { scanChunk(cStart, cEnd, threadHits[t]); });
        }
        scanChunk(0u, n / numThreads, threadHits[0]);
        for (auto& th : threads) th.join();
    }

    for (size_t vaIdx = 0; vaIdx < uniqueVas.size(); ++vaIdx) {
        auto& dst = results[uniqueVas[vaIdx]];
        for (size_t t = 0; t < numThreads; ++t) {
            auto const& src = threadHits[t][vaIdx];
            dst.insert(dst.end(), src.begin(), src.end());
        }
    }
    return results;
}

std::unordered_map<uintptr_t, std::vector<BranchCallerHit>>
RuntimeImage::findBranchCallersBatch(std::vector<uintptr_t> const& targetVas) const {
    std::unordered_map<uintptr_t, std::vector<BranchCallerHit>> results;
    if (targetVas.empty() || textRange.start >= textRange.end) return results;

    std::vector<uintptr_t>                uniqueVas;
    std::unordered_map<uintptr_t, size_t> vaToIdx;
    std::array<uint64_t, 64>              bloom{};
    uniqueVas.reserve(targetVas.size());
    for (uintptr_t va : targetVas) {
        if (!isText(va)) continue;
        if (!results.try_emplace(va).second) continue;
        vaToIdx.emplace(va, uniqueVas.size());
        uniqueVas.push_back(va);
        uint64_t const h  = (static_cast<uint64_t>(va >> 2) * 0x9E3779B97F4A7C15ULL) >> 52;
        bloom[h >> 6]    |= (1ULL << (h & 63u));
    }
    if (uniqueVas.empty()) return results;

    auto const*  insns      = reinterpret_cast<uint32_t const*>(textRange.start);
    size_t const n          = static_cast<size_t>((textRange.end - textRange.start) / 4u);
    size_t const numThreads = (n >= 262144u) ? workerCount() : 1u;

    auto scanChunk = [&](size_t cStart, size_t cEnd, std::vector<std::vector<BranchCallerHit>>& localHits) {
        for (size_t i = cStart; i < cEnd; ++i) {
            uint32_t const w  = insns[i];
            uint32_t const op = w & 0xFC000000u;
            if (op != 0x14000000u && op != 0x94000000u) continue;
            int64_t const   imm26 = signExt(w & 0x03FFFFFFu, 26);
            uintptr_t const pc    = textRange.start + i * 4u;
            uintptr_t const dest  = static_cast<uintptr_t>(static_cast<int64_t>(pc) + (imm26 << 2));
            uint64_t const  h     = (static_cast<uint64_t>(dest >> 2) * 0x9E3779B97F4A7C15ULL) >> 52;
            if ((bloom[h >> 6] & (1ULL << (h & 63u))) == 0) continue;
            auto it = vaToIdx.find(dest);
            if (it != vaToIdx.end()) {
                localHits[it->second].push_back(BranchCallerHit{pc, op == 0x94000000u});
            }
        }
    };

    std::vector<std::vector<std::vector<BranchCallerHit>>> threadHits(
        numThreads,
        std::vector<std::vector<BranchCallerHit>>(uniqueVas.size())
    );
    if (numThreads <= 1u) {
        scanChunk(0u, n, threadHits[0]);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(numThreads - 1u);
        for (size_t t = 1u; t < numThreads; ++t) {
            size_t const cStart = (n * t) / numThreads;
            size_t const cEnd   = (n * (t + 1u)) / numThreads;
            threads.emplace_back([&, t, cStart, cEnd]() { scanChunk(cStart, cEnd, threadHits[t]); });
        }
        scanChunk(0u, n / numThreads, threadHits[0]);
        for (auto& th : threads) th.join();
    }

    for (size_t vaIdx = 0; vaIdx < uniqueVas.size(); ++vaIdx) {
        auto& dst = results[uniqueVas[vaIdx]];
        for (size_t t = 0; t < numThreads; ++t) {
            auto const& src = threadHits[t][vaIdx];
            dst.insert(dst.end(), src.begin(), src.end());
        }
    }
    return results;
}

std::vector<VtableCandidate> RuntimeImage::resolveAllVtables(
    std::string_view        ztsName,
    RodataExactCache const* exactCache,
    bool                    allowTailFallback
) const {
    std::vector<VtableCandidate> result;
    std::set<uintptr_t>          seenVt;
    std::vector<uintptr_t>       ztsHits;
    if (exactCache) {
        if (auto it = exactCache->find(ztsName); it != exactCache->end()) {
            ztsHits = it->second;
        } else {
            ztsHits = findRodataCstrExact(ztsName);
        }
    } else {
        ztsHits = findRodataCstrExact(ztsName);
    }
    if (ztsHits.empty() && allowTailFallback) {
        ztsHits = findRodataCstrTail(ztsName);
    }

    for (uintptr_t ztsVa : ztsHits) {
        for (uintptr_t ref : findRelroRefs(ztsVa)) {
            if (ref < relroRange.start + 8u) continue;
            uintptr_t const ztiVa = ref - 8u;
            uintptr_t const vptr  = mc::stripTag(readRelroU64(ztiVa));
            if (vptr == 0 || isText(vptr) || isRodata(vptr)) {
                continue;
            }
            for (uintptr_t r2 : findRelroRefs(ztiVa)) {
                if (r2 < relroRange.start + 8u || r2 + 16u > relroRange.end) continue;
                int64_t const   offToTop = readRelroI64(r2 - 8u);
                uintptr_t const firstFn  = mc::stripTag(readRelroU64(r2 + 8u));
                if (offToTop <= 0 && isVtableSlotStrict(firstFn)) {
                    uintptr_t const vtVa = r2 + 8u;
                    if (!seenVt.insert(vtVa).second) continue;
                    VtableCandidate cand;
                    cand.zts      = ztsVa;
                    cand.zti      = ztiVa;
                    cand.offToTop = offToTop;
                    cand.vtable   = vtVa;
                    uintptr_t cur = vtVa;
                    while (cur + 8u <= relroRange.end && cand.slots.size() < 2048u) {
                        uintptr_t const fn = mc::stripTag(readRelroU64(cur));
                        if (!isVtableSlotStrict(fn)) break;
                        cand.slots.push_back(fn);
                        cur += 8u;
                    }
                    result.push_back(std::move(cand));
                }
            }
        }
    }
    std::sort(result.begin(), result.end(), [](VtableCandidate const& a, VtableCandidate const& b) {
        return a.vtable < b.vtable;
    });
    return result;
}

std::vector<VtableCandidate> RuntimeImage::resolvePrimaryVtable(
    std::string_view        ztsName,
    RodataExactCache const* exactCache,
    bool                    allowTailFallback
) const {
    auto all = resolveAllVtables(ztsName, exactCache, allowTailFallback);
    all.erase(
        std::remove_if(all.begin(), all.end(), [](VtableCandidate const& c) { return c.offToTop != 0; }),
        all.end()
    );
    return all;
}

std::vector<uintptr_t> RuntimeImage::findZtisExact(std::string_view ztsName, RodataExactCache const* exactCache) const {
    std::vector<uintptr_t> ztis;
    std::vector<uintptr_t> ztsHits;
    if (exactCache) {
        if (auto it = exactCache->find(ztsName); it != exactCache->end()) {
            ztsHits = it->second;
        } else {
            ztsHits = findRodataCstrExact(ztsName);
        }
    } else {
        ztsHits = findRodataCstrExact(ztsName);
    }
    for (uintptr_t ztsVa : ztsHits) {
        for (uintptr_t ref : findRelroRefs(ztsVa)) {
            if (ref < relroRange.start + 8u) continue;
            uintptr_t const ztiVa = ref - 8u;
            uintptr_t const vptr  = mc::stripTag(readRelroU64(ztiVa));
            if (vptr == 0 || isText(vptr) || isRodata(vptr)) {
                continue;
            }
            ztis.push_back(ztiVa);
        }
    }
    std::sort(ztis.begin(), ztis.end());
    ztis.erase(std::unique(ztis.begin(), ztis.end()), ztis.end());
    return ztis;
}

std::pair<std::string, std::optional<VtableCandidate>> RuntimeImage::resolvePrimaryFromAlternates(
    std::initializer_list<char const*> ztsCandidates,
    RodataExactCache const*            exactCache
) const {
    for (char const* zts : ztsCandidates) {
        auto cands = resolvePrimaryVtable(zts, exactCache, false);
        if (cands.size() == 1u) {
            return {std::string(zts), std::move(cands[0])};
        }
    }
    for (char const* zts : ztsCandidates) {
        auto cands = resolvePrimaryVtable(zts, exactCache, true);
        if (cands.size() == 1u) {
            return {std::string(zts), std::move(cands[0])};
        }
    }
    return {{}, std::nullopt};
}

} // namespace playback::platform::android::anchors_detail
