#include "OfflineRenderTimeHooks.h"

#include "playback/Playback.h"

#include "ll/api/memory/Hook.h"

#include "mc/client/gui/screens/ScreenView.h"
#include "mc/client/particlesystem/particle/ParticleSystemEngine.h"

#include <Windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <intrin.h>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::exporting {

namespace {

constexpr size_t ClockCount   = 2;
constexpr size_t VibrantClock = 0;
constexpr size_t RayClock     = 1;
constexpr size_t MaxRaySites  = 16;

// Exposure adaptation snaps on a large dt; timelapse frames would otherwise jump it every frame.
constexpr double VibrantMaxStepSeconds = 0.1;

using QueryCounterFn = long long(__cdecl*)();

struct VibrantSite {
    uintptr_t qpcRet{};
    uintptr_t callerRet{};
    size_t    callerStackOffset{};
};

struct RendererClock {
    // The value the sites read while an export is open.
    std::atomic<int64_t> value{};
    // Added to the real counter afterwards, so the renderers never see their time jump or run backwards.
    std::atomic<int64_t>  offset{};
    std::atomic<uint64_t> readsSinceStep{};
};

enum class InstallState : uint8_t { NotTried, Installed, Rejected, Released };

struct TimeStats {
    std::array<uint64_t, 4>          tokens{};
    std::array<uint64_t, 4>          renders{};
    uint64_t                         advances{};
    double                           expectedSeconds{};
    std::array<int64_t, ClockCount>  advancedTicks{};
    std::array<uint64_t, ClockCount> skipped{};
    uint64_t                         nativeFrames{};
    uint64_t                         screenRenders{};
    bool                             captureSeen{};
    uint64_t                         sinceCapture{};
    uint64_t                         captureGaps{};
    uint64_t                         extraPerCaptureMin{std::numeric_limits<uint64_t>::max()};
    uint64_t                         extraPerCaptureMax{};
};

std::atomic_bool                               gActive{false};
std::atomic<QueryCounterFn>                    gOriginal{nullptr};
QueryCounterFn*                                gSlot{};
VibrantSite                                    gVibrantSite{};
std::array<uintptr_t, MaxRaySites>             gRaySites{};
size_t                                         gRaySiteCount{};
std::array<RendererClock, ClockCount>          gClocks;
std::atomic<uint64_t>                          gVibrantHits{};
std::array<std::atomic<uint64_t>, MaxRaySites> gRaySiteHits{};
std::atomic<uint64_t>                          gOtherHits{};
std::atomic<uint32_t>                          gInFlightDetours{0};

// Main thread state.
std::mutex   gStateMutex;
InstallState gInstall{InstallState::NotTried};
std::string  gVerify{"untried"};
bool         gSessionOpen{};
int64_t      gFrequency{};
bool         gScreenHookInstalled{};
bool         gParticleHookInstalled{};
// The replay time the screens have been given in this export, and where on it each screen last rendered.
std::chrono::nanoseconds                                        gInterfaceTime{};
std::unordered_map<ScreenView const*, std::chrono::nanoseconds> gScreenTimes;
// The replay time the render in progress adds to the scene; empty outside the renders of an export.
std::optional<std::chrono::nanoseconds> gRenderSceneStep;
// When the last frame was drawn, which is where a frame the game draws for itself measures its time from.
std::chrono::steady_clock::time_point gLastFrameAt{};
TimeStats                             gStats;

struct ScopedDetourInFlight {
    ScopedDetourInFlight() { gInFlightDetours.fetch_add(1, std::memory_order_acq_rel); }
    ~ScopedDetourInFlight() { gInFlightDetours.fetch_sub(1, std::memory_order_release); }

    ScopedDetourInFlight(ScopedDetourInFlight const&)            = delete;
    ScopedDetourInFlight& operator=(ScopedDetourInFlight const&) = delete;
};

long long __cdecl queryCounterDetour() {
    ScopedDetourInFlight const inFlightGuard;
    auto const original = gOriginal.load(std::memory_order_acquire);
    auto const retAddr  = reinterpret_cast<uintptr_t>(_ReturnAddress());
    bool const active   = gActive.load(std::memory_order_acquire);

    if (retAddr == gVibrantSite.qpcRet) {
        bool matched = true;
        if (gVibrantSite.callerRet != 0) {
            auto const caller = *reinterpret_cast<uintptr_t const*>(
                reinterpret_cast<uintptr_t>(_AddressOfReturnAddress()) + gVibrantSite.callerStackOffset
            );
            matched = caller == gVibrantSite.callerRet;
        }
        if (matched) {
            auto& clock = gClocks[VibrantClock];
            if (active) {
                gVibrantHits.fetch_add(1, std::memory_order_relaxed);
                clock.readsSinceStep.fetch_add(1, std::memory_order_relaxed);
                return clock.value.load(std::memory_order_acquire);
            }
            return original() + clock.offset.load(std::memory_order_acquire);
        }
    }

    for (size_t index = 0; index < gRaySiteCount; ++index) {
        if (retAddr == gRaySites[index]) {
            auto& clock = gClocks[RayClock];
            if (active) {
                gRaySiteHits[index].fetch_add(1, std::memory_order_relaxed);
                clock.readsSinceStep.fetch_add(1, std::memory_order_relaxed);
                return clock.value.load(std::memory_order_acquire);
            }
            return original() + clock.offset.load(std::memory_order_acquire);
        }
    }

    if (active) gOtherHits.fetch_add(1, std::memory_order_relaxed);
    return original();
}

struct PeSection {
    uint32_t rva{};
    uint32_t size{};
};

struct ChunkRange {
    uint32_t begin{};
    uint32_t end{};
};

int32_t readI32(uint8_t const* ptr) {
    int32_t value{};
    std::memcpy(&value, ptr, sizeof(value));
    return value;
}

uint64_t readU64(uint8_t const* ptr) {
    uint64_t value{};
    std::memcpy(&value, ptr, sizeof(value));
    return value;
}

int64_t ripTargetRva(uint32_t nextRva, uint8_t const* displacement) {
    return static_cast<int64_t>(nextRva) + static_cast<int64_t>(readI32(displacement));
}

bool containsRva(std::vector<uint32_t> const& rvas, int64_t target) {
    if (target < 0) return false;
    auto const rva = static_cast<uint32_t>(target);
    return std::find(rvas.begin(), rvas.end(), rva) != rvas.end();
}

bool isInChunks(std::vector<ChunkRange> const& chunks, uint32_t rva) {
    for (auto const& chunk : chunks) {
        if (rva >= chunk.begin && rva < chunk.end) return true;
    }
    return false;
}

std::optional<PeSection> findSection(IMAGE_NT_HEADERS64 const& nt, uintptr_t imageSize, char const* name) {
    auto const* sections = IMAGE_FIRST_SECTION(&nt);
    for (WORD i = 0; i < nt.FileHeader.NumberOfSections; ++i) {
        auto const&  sec     = sections[i];
        auto const   rawName = reinterpret_cast<char const*>(sec.Name);
        size_t const len     = strnlen(rawName, IMAGE_SIZEOF_SHORT_NAME);
        if (std::string_view(rawName, len) != name) continue;
        uint32_t const rawSize = sec.Misc.VirtualSize != 0 ? sec.Misc.VirtualSize : sec.SizeOfRawData;
        if (sec.VirtualAddress >= imageSize || rawSize == 0) return std::nullopt;
        auto const clamped =
            static_cast<uint32_t>(std::min<uint64_t>(rawSize, imageSize - static_cast<uint64_t>(sec.VirtualAddress)));
        return PeSection{sec.VirtualAddress, clamped};
    }
    return std::nullopt;
}

// The game's import slot for MSVCP140's _Query_perf_counter.
QueryCounterFn* findImportSlot(uintptr_t base, IMAGE_NT_HEADERS64 const& nt, uintptr_t imageSize) {
    auto const& directory = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (directory.VirtualAddress == 0 || directory.VirtualAddress + sizeof(IMAGE_IMPORT_DESCRIPTOR) > imageSize) {
        return nullptr;
    }
    auto const* library = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR const*>(base + directory.VirtualAddress);
    for (; reinterpret_cast<uintptr_t>(library + 1) - base <= imageSize && library->Name != 0; ++library) {
        if (library->Name >= imageSize) return nullptr;
        if (_stricmp(reinterpret_cast<char const*>(base + library->Name), "MSVCP140.dll") != 0) continue;
        if (library->OriginalFirstThunk == 0 || library->OriginalFirstThunk >= imageSize) return nullptr;
        if (library->FirstThunk == 0 || library->FirstThunk >= imageSize) return nullptr;
        auto const* name = reinterpret_cast<IMAGE_THUNK_DATA64 const*>(base + library->OriginalFirstThunk);
        auto*       slot = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + library->FirstThunk);
        for (; reinterpret_cast<uintptr_t>(name + 1) - base <= imageSize
               && reinterpret_cast<uintptr_t>(slot + 1) - base <= imageSize && name->u1.AddressOfData != 0;
             ++name, ++slot) {
            if (IMAGE_SNAP_BY_ORDINAL64(name->u1.Ordinal)) continue;
            if (name->u1.AddressOfData + 2u >= imageSize) continue;
            auto const* import = reinterpret_cast<IMAGE_IMPORT_BY_NAME const*>(base + name->u1.AddressOfData);
            if (std::strcmp(import->Name, "_Query_perf_counter") == 0) {
                return reinterpret_cast<QueryCounterFn*>(&slot->u1.Function);
            }
        }
    }
    return nullptr;
}

RUNTIME_FUNCTION const* findRuntimeFunction(RUNTIME_FUNCTION const* entries, size_t entryCount, uint32_t rva) {
    auto const* it =
        std::upper_bound(entries, entries + entryCount, rva, [](uint32_t targetRva, RUNTIME_FUNCTION const& fn) {
            return targetRva < fn.BeginAddress;
        });
    if (it == entries) return nullptr;
    --it;
    if (rva < it->BeginAddress || rva >= it->EndAddress) return nullptr;
    return it;
}

std::optional<uint32_t> resolveRootBegin(uintptr_t base, uintptr_t imageSize, RUNTIME_FUNCTION const& entry) {
    RUNTIME_FUNCTION current = entry;
    for (int depth = 0; depth < 32; ++depth) {
        if (current.UnwindInfoAddress + 4u > imageSize) return std::nullopt;
        auto const*   info    = reinterpret_cast<uint8_t const*>(base + current.UnwindInfoAddress);
        uint8_t const version = info[0] & 0x07u;
        uint8_t const flags   = info[0] >> 3;
        if (version != 1 && version != 2) return std::nullopt;
        if ((flags & 0x04u) == 0) return current.BeginAddress;
        uint8_t const codeCount   = info[2];
        size_t const  paddedSlots = static_cast<size_t>(codeCount) + (codeCount & 1u);
        size_t const  tailOffset  = 4u + paddedSlots * 2u;
        if (current.UnwindInfoAddress + tailOffset + sizeof(RUNTIME_FUNCTION) > imageSize) return std::nullopt;
        std::memcpy(&current, info + tailOffset, sizeof(RUNTIME_FUNCTION));
    }
    return std::nullopt;
}

std::vector<ChunkRange> collectFunctionChunks(
    uintptr_t               base,
    uintptr_t               imageSize,
    PeSection               text,
    RUNTIME_FUNCTION const* entries,
    size_t                  entryCount,
    uint32_t                rootBegin
) {
    std::vector<ChunkRange> chunks;
    uint32_t const          textEnd = text.rva + text.size;
    for (size_t i = 0; i < entryCount; ++i) {
        auto const& entry = entries[i];
        if (entry.BeginAddress != rootBegin) {
            if (entry.UnwindInfoAddress + 4u > imageSize) continue;
            auto const* info = reinterpret_cast<uint8_t const*>(base + entry.UnwindInfoAddress);
            if (((info[0] >> 3) & 0x04u) == 0) continue;
            if (resolveRootBegin(base, imageSize, entry) != rootBegin) continue;
        }
        uint32_t const begin = std::max<uint32_t>(entry.BeginAddress, text.rva);
        uint32_t const end   = std::min<uint32_t>(entry.EndAddress, textEnd);
        if (begin < end) chunks.push_back(ChunkRange{begin, end});
    }
    return chunks;
}

// Distance in bytes from _AddressOfReturnAddress() in the detour to the caller's return address above this frame.
std::optional<size_t> computeStackFrameOffsetToCallerReturn(
    uintptr_t               base,
    uintptr_t               imageSize,
    RUNTIME_FUNCTION const& startEntry,
    uint32_t                callRetRva
) {
    if (callRetRva < startEntry.BeginAddress || callRetRva > startEntry.EndAddress) return std::nullopt;
    RUNTIME_FUNCTION current         = startEntry;
    uint32_t         codeOffsetLimit = callRetRva - startEntry.BeginAddress;
    size_t           frameBytes      = 0;

    for (int depth = 0; depth < 32; ++depth) {
        if (current.UnwindInfoAddress + 4u > imageSize) return std::nullopt;
        auto const*   info          = reinterpret_cast<uint8_t const*>(base + current.UnwindInfoAddress);
        uint8_t const version       = info[0] & 0x07u;
        uint8_t const flags         = info[0] >> 3;
        uint8_t const codeCount     = info[2];
        uint8_t const frameRegister = info[3] & 0x0Fu;
        if ((version != 1 && version != 2) || frameRegister != 0) return std::nullopt;

        size_t const codesBytes  = static_cast<size_t>(codeCount) * 2u;
        size_t const paddedSlots = static_cast<size_t>(codeCount) + (codeCount & 1u);
        size_t const tailOffset  = 4u + paddedSlots * 2u;
        if (current.UnwindInfoAddress + 4u + codesBytes > imageSize) return std::nullopt;

        auto const* codes = reinterpret_cast<uint16_t const*>(info + 4);
        for (size_t i = 0; i < codeCount;) {
            uint8_t const codeOffset = static_cast<uint8_t>(codes[i] & 0xFFu);
            uint8_t const op         = static_cast<uint8_t>((codes[i] >> 8) & 0x0Fu);
            uint8_t const opInfo     = static_cast<uint8_t>((codes[i] >> 12) & 0x0Fu);
            bool const    active     = codeOffset <= codeOffsetLimit;
            size_t        slots      = 1;

            switch (op) {
            case 0: // UWOP_PUSH_NONVOL
                if (active) frameBytes += 8;
                break;
            case 1: // UWOP_ALLOC_LARGE
                if (opInfo == 0) {
                    if (i + 1 >= codeCount) return std::nullopt;
                    slots = 2;
                    if (active) frameBytes += static_cast<size_t>(codes[i + 1]) * 8u;
                } else if (opInfo == 1) {
                    if (i + 2 >= codeCount) return std::nullopt;
                    slots = 3;
                    if (active) {
                        uint32_t const alloc =
                            static_cast<uint32_t>(codes[i + 1]) | (static_cast<uint32_t>(codes[i + 2]) << 16);
                        frameBytes += static_cast<size_t>(alloc);
                    }
                } else {
                    return std::nullopt;
                }
                break;
            case 2: // UWOP_ALLOC_SMALL
                if (active) frameBytes += static_cast<size_t>(opInfo) * 8u + 8u;
                break;
            case 3: // UWOP_SET_FPREG
                return std::nullopt;
            case 4: // UWOP_SAVE_NONVOL
            case 8: // UWOP_SAVE_XMM128
                if (i + 1 >= codeCount) return std::nullopt;
                slots = 2;
                break;
            case 5: // UWOP_SAVE_NONVOL_FAR
            case 9: // UWOP_SAVE_XMM128_FAR
                if (i + 2 >= codeCount) return std::nullopt;
                slots = 3;
                break;
            case 6: // UWOP_EPILOG
                slots = 1;
                break;
            case 7: // UWOP_SPARE_CODE
                return std::nullopt;
            case 10: // UWOP_PUSH_MACHFRAME
                if (active) frameBytes += opInfo ? 48u : 40u;
                break;
            default:
                return std::nullopt;
            }
            i += slots;
        }

        if ((flags & 0x04u) == 0) return frameBytes + 8u;
        if (current.UnwindInfoAddress + tailOffset + sizeof(RUNTIME_FUNCTION) > imageSize) return std::nullopt;
        std::memcpy(&current, info + tailOffset, sizeof(RUNTIME_FUNCTION));
        codeOffsetLimit = 255;
    }
    return std::nullopt;
}

std::vector<uint32_t> findRdataStrings(uintptr_t base, PeSection rdata, std::string_view needle) {
    std::vector<uint32_t>  matches;
    std::string_view const view(reinterpret_cast<char const*>(base + rdata.rva), rdata.size);
    size_t                 pos = 0;
    while ((pos = view.find(needle, pos)) != std::string_view::npos) {
        matches.push_back(rdata.rva + static_cast<uint32_t>(pos));
        pos += needle.size();
    }
    return matches;
}

std::vector<uint32_t> findDirectQpcCalls(
    uintptr_t                      base,
    std::vector<ChunkRange> const& chunks,
    uint32_t                       iatSlotRva,
    std::vector<uint32_t> const&   thunkRvas
) {
    auto const*           code = reinterpret_cast<uint8_t const*>(base);
    std::vector<uint32_t> retRvas;
    for (auto const& chunk : chunks) {
        for (uint32_t pos = chunk.begin; pos < chunk.end; ++pos) {
            uint8_t const b = code[pos];
            if (b == 0xFF && pos + 6u <= chunk.end && code[pos + 1] == 0x15) {
                if (ripTargetRva(pos + 6u, code + pos + 2) == static_cast<int64_t>(iatSlotRva)) {
                    retRvas.push_back(pos + 6u);
                }
            } else if (b == 0xE8 && pos + 5u <= chunk.end) {
                if (containsRva(thunkRvas, ripTargetRva(pos + 5u, code + pos + 1))) {
                    retRvas.push_back(pos + 5u);
                }
            }
        }
    }
    return retRvas;
}

struct CalleeSite {
    uint32_t callRetRva{};
    uint32_t calleeRoot{};
};

std::vector<CalleeSite> findDirectCallees(
    uintptr_t                      base,
    uintptr_t                      imageSize,
    PeSection                      text,
    RUNTIME_FUNCTION const*        entries,
    size_t                         entryCount,
    std::vector<ChunkRange> const& chunks,
    std::vector<uint32_t> const&   thunkRvas
) {
    auto const*             code    = reinterpret_cast<uint8_t const*>(base);
    uint32_t const          textEnd = text.rva + text.size;
    std::vector<CalleeSite> callees;
    for (auto const& chunk : chunks) {
        for (uint32_t pos = chunk.begin; pos + 5u <= chunk.end; ++pos) {
            if (code[pos] != 0xE8) continue;
            int64_t const target = ripTargetRva(pos + 5u, code + pos + 1);
            if (target < static_cast<int64_t>(text.rva) || target >= static_cast<int64_t>(textEnd)) continue;
            auto const targetRva = static_cast<uint32_t>(target);
            if (containsRva(thunkRvas, targetRva)) continue;
            auto const* fn = findRuntimeFunction(entries, entryCount, targetRva);
            if (!fn || fn->BeginAddress != targetRva) continue;
            auto const root = resolveRootBegin(base, imageSize, *fn);
            if (!root || *root != targetRva) continue;
            callees.push_back(CalleeSite{pos + 5u, *root});
        }
    }
    return callees;
}

bool chunksReferenceAnyString(
    uintptr_t                      base,
    std::vector<ChunkRange> const& chunks,
    std::vector<uint32_t> const&   stringRvas
) {
    auto const* code = reinterpret_cast<uint8_t const*>(base);
    for (auto const& chunk : chunks) {
        for (uint32_t pos = chunk.begin; pos + 7u <= chunk.end; ++pos) {
            uint8_t const b = code[pos];
            if ((b == 0x48 || b == 0x4C) && code[pos + 1] == 0x8D && (code[pos + 2] & 0xC7u) == 0x05u) {
                if (containsRva(stringRvas, ripTargetRva(pos + 7u, code + pos + 3))) return true;
            }
        }
    }
    return false;
}

std::string formatHex(uintptr_t value) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(value));
    return std::string(buf);
}

bool writeSlot(QueryCounterFn* slot, QueryCounterFn expected, QueryCounterFn replacement) {
    DWORD previous{};
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &previous)) return false;
    auto const old = InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID volatile*>(slot),
        reinterpret_cast<PVOID>(replacement),
        reinterpret_cast<PVOID>(expected)
    );
    DWORD ignored{};
    VirtualProtect(slot, sizeof(void*), previous, &ignored);
    return old == reinterpret_cast<PVOID>(expected);
}

// Discovers QPC call sites in the loaded binary at runtime; any unexpected layout falls back to the wall clock.
std::string installDetour() {
    auto const startTime = std::chrono::steady_clock::now();
    auto const base      = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto const dos       = reinterpret_cast<IMAGE_DOS_HEADER const*>(base);
    if (!dos || dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return "image";
    auto const nt = reinterpret_cast<IMAGE_NT_HEADERS64 const*>(base + static_cast<uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return "image";
    }
    uintptr_t const imageSize = nt->OptionalHeader.SizeOfImage;

    auto const textOpt  = findSection(*nt, imageSize, ".text");
    auto const rdataOpt = findSection(*nt, imageSize, ".rdata");
    if (!textOpt || !rdataOpt) return "sections";
    PeSection const text  = *textOpt;
    PeSection const rdata = *rdataOpt;

    auto const& excDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (excDir.VirtualAddress == 0 || excDir.Size < sizeof(RUNTIME_FUNCTION) || excDir.VirtualAddress >= imageSize
        || excDir.Size > imageSize - excDir.VirtualAddress) {
        return "pdata";
    }
    auto const*  entries    = reinterpret_cast<RUNTIME_FUNCTION const*>(base + excDir.VirtualAddress);
    size_t const entryCount = excDir.Size / sizeof(RUNTIME_FUNCTION);

    auto const runtime = GetModuleHandleW(L"msvcp140.dll");
    if (!runtime) return "msvcp140";
    auto const expected = reinterpret_cast<QueryCounterFn>(GetProcAddress(runtime, "_Query_perf_counter"));
    if (!expected) return "export";
    auto* const slot = findImportSlot(base, *nt, imageSize);
    if (!slot) return "import";
    if (*slot != expected) return "slot";

    auto const iatSlotRva = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(slot) - base);

    auto const rtxStringRvas = findRdataStrings(base, rdata, std::string_view("Direct3D 12 RTX\0", 16));
    if (rtxStringRvas.empty()) return "rtx-string";
    auto vvStringRvas = findRdataStrings(base, rdata, std::string_view("AdaptedFrameAverageLuminance\0", 29));
    if (vvStringRvas.empty()) {
        vvStringRvas = findRdataStrings(base, rdata, std::string_view("AdaptedFrameAverageLuminance", 28));
    }
    if (vvStringRvas.empty()) return "vv-string";
    auto const skinStringRvas =
        findRdataStrings(base, rdata, std::string_view("Type Mismatch in Vertex format used for GPU skin", 48));
    if (skinStringRvas.empty()) return "rtx-skin-string";

    // Single pass over .text to collect QPC thunks, RTX vtable getter candidates, and Vibrant Visuals string refs.
    std::vector<uint32_t> thunkRvas;
    std::vector<uint32_t> rtxGetterRvas;
    std::vector<uint32_t> vvStringRefRvas;
    auto const*           code    = reinterpret_cast<uint8_t const*>(base);
    uint32_t const        textEnd = text.rva + text.size;
    for (uint32_t pos = text.rva; pos + 6u <= textEnd; ++pos) {
        uint8_t const b = code[pos];
        if (b == 0xFF) {
            if (code[pos + 1] == 0x25 && ripTargetRva(pos + 6u, code + pos + 2) == static_cast<int64_t>(iatSlotRva)) {
                thunkRvas.push_back(pos);
            }
        } else if (b == 0x48 || b == 0x4C) {
            if (pos + 7u <= textEnd && code[pos + 1] == 0x8D) {
                uint8_t const modrm = code[pos + 2];
                if (b == 0x48 && modrm == 0x05u && pos + 8u <= textEnd && code[pos + 7] == 0xC3u) {
                    if (containsRva(rtxStringRvas, ripTargetRva(pos + 7u, code + pos + 3))) {
                        rtxGetterRvas.push_back(pos);
                    }
                }
                if ((modrm & 0xC7u) == 0x05u) {
                    if (containsRva(vvStringRvas, ripTargetRva(pos + 7u, code + pos + 3))) {
                        vvStringRefRvas.push_back(pos);
                    }
                }
            }
        }
    }

    if (vvStringRefRvas.empty()) return "vv-ref";
    if (rtxGetterRvas.empty()) return "rtx-getter";

    // Resolve Vibrant Visuals site (direct in vvRoot, or 1-level callee).
    struct VvCalleeCandidate {
        uint32_t              callRetRva{};
        uint32_t              calleeRoot{};
        std::vector<uint32_t> qpcRvas;
        size_t                callerCount{};
    };
    std::optional<VibrantSite>     vibrantSite;
    std::vector<VvCalleeCandidate> vvCandidates;
    std::vector<uint32_t>          vvRoots;
    for (uint32_t const refRva : vvStringRefRvas) {
        auto const* fn = findRuntimeFunction(entries, entryCount, refRva);
        if (!fn) continue;
        auto const root = resolveRootBegin(base, imageSize, *fn);
        if (!root) continue;
        if (std::find(vvRoots.begin(), vvRoots.end(), *root) != vvRoots.end()) continue;
        vvRoots.push_back(*root);

        auto const chunks    = collectFunctionChunks(base, imageSize, text, entries, entryCount, *root);
        auto const directQpc = findDirectQpcCalls(base, chunks, iatSlotRva, thunkRvas);
        if (!directQpc.empty()) {
            vibrantSite = VibrantSite{base + directQpc.front(), 0, 0};
            break;
        }
        auto const callees = findDirectCallees(base, imageSize, text, entries, entryCount, chunks, thunkRvas);
        for (auto const& callee : callees) {
            auto const calleeChunks =
                collectFunctionChunks(base, imageSize, text, entries, entryCount, callee.calleeRoot);
            auto calleeQpc = findDirectQpcCalls(base, calleeChunks, iatSlotRva, thunkRvas);
            if (!calleeQpc.empty()) {
                vvCandidates.push_back(
                    VvCalleeCandidate{callee.callRetRva, callee.calleeRoot, std::move(calleeQpc), 0}
                );
            }
        }
    }
    if (!vibrantSite && vvCandidates.empty()) return "vv-site";

    // Discover RTX RayTrace function from its vtable (slot 4 returns "Direct3D 12 RTX", followed by skin + RayTrace).
    std::optional<uint32_t> rayTraceRoot;
    uint32_t const          rdataEnd        = rdata.rva + rdata.size;
    uint32_t const          rdataAlignedBeg = (rdata.rva + 7u) & ~7u;
    for (uint32_t pos = rdataAlignedBeg; pos + 8u <= rdataEnd && !rayTraceRoot; pos += 8u) {
        uint64_t const ptr = readU64(reinterpret_cast<uint8_t const*>(base + pos));
        if (ptr < base + text.rva || ptr >= base + textEnd) continue;
        auto const ptrRva = static_cast<uint32_t>(ptr - base);
        if (std::find(rtxGetterRvas.begin(), rtxGetterRvas.end(), ptrRva) == rtxGetterRvas.end()) continue;
        if (pos < rdata.rva + 4u * 8u) continue;
        uint32_t const vtableStart = pos - 4u * 8u;

        std::optional<size_t> lastSkinSlot;
        for (size_t vslot = 0; vslot < 96u; ++vslot) {
            if (vtableStart + (vslot + 1u) * 8u > rdataEnd) break;
            uint64_t const slotVa = readU64(reinterpret_cast<uint8_t const*>(base + vtableStart + vslot * 8u));
            if (slotVa < base + text.rva || slotVa >= base + textEnd) break;
            auto const* fn = findRuntimeFunction(entries, entryCount, static_cast<uint32_t>(slotVa - base));
            if (!fn) continue;
            auto const root = resolveRootBegin(base, imageSize, *fn);
            if (!root) continue;
            auto const chunks     = collectFunctionChunks(base, imageSize, text, entries, entryCount, *root);
            size_t     totalBytes = 0;
            for (auto const& c : chunks) totalBytes += static_cast<size_t>(c.end - c.begin);
            if (totalBytes <= 500u || totalBytes >= 20000u) continue;
            if (chunksReferenceAnyString(base, chunks, skinStringRvas)) {
                lastSkinSlot = vslot;
            }
        }
        if (lastSkinSlot && *lastSkinSlot + 1u < 96u && vtableStart + (*lastSkinSlot + 2u) * 8u <= rdataEnd) {
            uint64_t const rtVa =
                readU64(reinterpret_cast<uint8_t const*>(base + vtableStart + (*lastSkinSlot + 1u) * 8u));
            if (rtVa >= base + text.rva && rtVa < base + textEnd) {
                if (auto const* rtFn = findRuntimeFunction(entries, entryCount, static_cast<uint32_t>(rtVa - base))) {
                    rayTraceRoot = resolveRootBegin(base, imageSize, *rtFn);
                }
            }
        }
    }
    if (!rayTraceRoot) return "rtx-vtable";

    auto const            rtChunks = collectFunctionChunks(base, imageSize, text, entries, entryCount, *rayTraceRoot);
    std::vector<uint32_t> rtxSiteRvas = findDirectQpcCalls(base, rtChunks, iatSlotRva, thunkRvas);

    struct RtxCalleeCandidate {
        uint32_t              calleeRoot{};
        std::vector<uint32_t> qpcRvas;
        bool                  sharedOutsideRt{};
    };
    std::vector<RtxCalleeCandidate> rtxCandidates;
    for (auto const& callee : findDirectCallees(base, imageSize, text, entries, entryCount, rtChunks, thunkRvas)) {
        bool already = false;
        for (auto const& existing : rtxCandidates) {
            if (existing.calleeRoot == callee.calleeRoot) {
                already = true;
                break;
            }
        }
        if (already) continue;
        auto const calleeChunks = collectFunctionChunks(base, imageSize, text, entries, entryCount, callee.calleeRoot);
        auto       calleeQpc    = findDirectQpcCalls(base, calleeChunks, iatSlotRva, thunkRvas);
        if (!calleeQpc.empty()) {
            rtxCandidates.push_back(RtxCalleeCandidate{callee.calleeRoot, std::move(calleeQpc), false});
        }
    }

    // One shared pass over .text to classify 1-level callees for Vibrant Visuals and RTX.
    if ((!vibrantSite && !vvCandidates.empty()) || !rtxCandidates.empty()) {
        for (uint32_t pos = text.rva; pos + 5u <= textEnd; ++pos) {
            if (code[pos] != 0xE8) continue;
            int64_t const target = ripTargetRva(pos + 5u, code + pos + 1);
            if (target < static_cast<int64_t>(text.rva) || target >= static_cast<int64_t>(textEnd)) continue;
            auto const targetRva = static_cast<uint32_t>(target);

            if (!vibrantSite) {
                for (auto& cand : vvCandidates) {
                    if (cand.calleeRoot == targetRva && cand.callerCount < 2u) ++cand.callerCount;
                }
            }
            for (auto& cand : rtxCandidates) {
                if (cand.calleeRoot == targetRva && !cand.sharedOutsideRt && !isInChunks(rtChunks, pos)) {
                    cand.sharedOutsideRt = true;
                }
            }
        }
    }

    if (!vibrantSite) {
        for (auto const& cand : vvCandidates) {
            uint32_t const qpcRetRva = cand.qpcRvas.front();
            if (cand.callerCount == 1u) {
                vibrantSite = VibrantSite{base + qpcRetRva, 0, 0};
                break;
            }
            if (cand.callerCount >= 2u) {
                auto const* qpcEntry = findRuntimeFunction(entries, entryCount, qpcRetRva - 1u);
                if (!qpcEntry) continue;
                auto const stackOffset = computeStackFrameOffsetToCallerReturn(base, imageSize, *qpcEntry, qpcRetRva);
                if (!stackOffset) continue;
                vibrantSite = VibrantSite{base + qpcRetRva, base + cand.callRetRva, *stackOffset};
                break;
            }
        }
    }
    if (!vibrantSite) return "vv-stack";

    for (auto const& cand : rtxCandidates) {
        if (!cand.sharedOutsideRt) {
            rtxSiteRvas.insert(rtxSiteRvas.end(), cand.qpcRvas.begin(), cand.qpcRvas.end());
        }
    }

    std::vector<uint32_t> uniqueRtxRvas;
    for (uint32_t const rva : rtxSiteRvas) {
        if (std::find(uniqueRtxRvas.begin(), uniqueRtxRvas.end(), rva) == uniqueRtxRvas.end()) {
            uniqueRtxRvas.push_back(rva);
        }
    }
    if (uniqueRtxRvas.empty()) return "rtx-site";
    if (uniqueRtxRvas.size() > MaxRaySites) return "rtx-overflow";

    gSlot         = slot;
    gVibrantSite  = *vibrantSite;
    gRaySiteCount = uniqueRtxRvas.size();
    for (size_t i = 0; i < gRaySiteCount; ++i) {
        gRaySites[i] = base + uniqueRtxRvas[i];
    }
    gOriginal.store(expected, std::memory_order_release);
    if (!writeSlot(slot, expected, &queryCounterDetour)) return "protect";

    auto const elapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - startTime).count();
    std::string callerStr = "none";
    if (gVibrantSite.callerRet != 0) {
        callerStr = formatHex(gVibrantSite.callerRet - base) + "+" + formatHex(gVibrantSite.callerStackOffset);
    }
    std::string rtxList;
    for (size_t i = 0; i < gRaySiteCount; ++i) {
        if (i != 0) rtxList += ", ";
        rtxList += formatHex(uniqueRtxRvas[i]);
    }
    Playback::getInstance().getSelf().getLogger().info(
        "Offline render QPC hooks ready in {}ms (vibrant={}, caller={}, rtx=[{}])",
        elapsedMs,
        formatHex(gVibrantSite.qpcRet - base),
        callerStr,
        rtxList
    );
    return "ok";
}

void stepClock(size_t index, double seconds) {
    auto const ticks = static_cast<int64_t>(std::llround(seconds * static_cast<double>(gFrequency)));
    if (ticks <= 0) return;
    auto& clock    = gClocks[index];
    bool  everRead = false;
    if (index == VibrantClock) {
        everRead = gVibrantHits.load(std::memory_order_relaxed) != 0;
    } else {
        for (size_t i = 0; i < gRaySiteCount; ++i) {
            if (gRaySiteHits[i].load(std::memory_order_relaxed) != 0) {
                everRead = true;
                break;
            }
        }
    }
    // A step nobody read means the render thread fell a whole sample behind the main thread.
    if (clock.readsSinceStep.exchange(0, std::memory_order_relaxed) == 0 && everRead) ++gStats.skipped[index];
    clock.value.fetch_add(ticks, std::memory_order_acq_rel);
    gStats.advancedTicks[index] += ticks;
}

double ticksToMilliseconds(int64_t ticks) {
    return gFrequency == 0 ? 0.0 : static_cast<double>(ticks) * 1000.0 / static_cast<double>(gFrequency);
}

// The time a screen's animations move by on this render: what its frames have added since it last rendered.
std::optional<std::chrono::nanoseconds> takeScreenStep(ScreenView const* screen) {
    std::scoped_lock lock(gStateMutex);
    if (!gSessionOpen) return std::nullopt;
    ++gStats.screenRenders;
    auto const entry = gScreenTimes.try_emplace(screen, gInterfaceTime).first;
    auto const step  = gInterfaceTime - entry->second;
    entry->second    = gInterfaceTime;
    return step;
}

// A screen steps its animations by the wall-clock time since its previous render, which it keeps in mCurrentTime.
LL_TYPE_INSTANCE_HOOK(
    OfflineRenderScreenAnimationHook,
    ll::memory::HookPriority::Normal,
    ScreenView,
    &ScreenView::render,
    void,
    UIRenderContext& uiRenderContext
) {
    if (auto const step = takeScreenStep(this)) this->mCurrentTime = std::chrono::steady_clock::now() - *step;
    origin(uiRenderContext);
}

std::optional<std::chrono::nanoseconds> takeRenderSceneStep() {
    std::scoped_lock lock(gStateMutex);
    if (!gSessionOpen) return std::nullopt;
    // Only the first tick of a render gets the step; a second one in the same render adds nothing.
    return std::exchange(gRenderSceneStep, gRenderSceneStep ? std::optional{std::chrono::nanoseconds{}} : std::nullopt);
}

// The particle systems tick once per render and age by the wall-clock time since their previous tick, which they keep
// in mLastTickTime. Ticks made outside a render, as a seek makes them, keep their own time.
LL_TYPE_INSTANCE_HOOK(
    OfflineRenderParticleSystemHook,
    ll::memory::HookPriority::Normal,
    ParticleSystemEngine,
    &ParticleSystemEngine::tick,
    void,
    float a,
    bool  paused
) {
    if (auto const step = takeRenderSceneStep(); step && this->mLastTickTimeValid) {
        this->mLastTickTime = std::chrono::steady_clock::now() - *step;
    }
    origin(a, paused);
}

char const* installName(InstallState state) {
    switch (state) {
    case InstallState::NotTried:
        return "untried";
    case InstallState::Installed:
        return "yes";
    case InstallState::Rejected:
        return "rejected";
    case InstallState::Released:
        return "released";
    }
    return "unknown";
}

void reportSession() {
    auto const& stats   = gStats;
    auto const  capture = static_cast<size_t>(OfflineRenderClockKind::Capture);
    auto const  warmup  = static_cast<size_t>(OfflineRenderClockKind::Warmup);
    auto const  extra   = static_cast<size_t>(OfflineRenderClockKind::ExtraRender);
    auto const  keep    = static_cast<size_t>(OfflineRenderClockKind::KeepAlive);
    std::string rtHits;
    for (size_t i = 0; i < gRaySiteCount; ++i) {
        if (i != 0) rtHits += ", ";
        rtHits += std::to_string(gRaySiteHits[i].load(std::memory_order_relaxed));
    }
    Playback::getInstance().getSelf().getLogger().debug(
        "Offline renderer clock: installed={}, verify={}, screens={}, hits(vv={}, rt=[{}], uiFrame={}), other={}, "
        "adv(n={}, vvMs={:.1f}, rtMs={:.1f}, uiMs={:.1f}, expectMs={:.1f}, nativeFrames={}), "
        "tok(cap={}, warm={}, extra={}), renders(cap={}, warm={}, extra={}, keep={}), retry={}, "
        "extraPerCap(gaps={}, min={}, max={}), skipped(vv={}, rt={}), off(vvMs={:.1f}, rtMs={:.1f})",
        installName(gInstall),
        gVerify,
        gScreenHookInstalled,
        gVibrantHits.load(std::memory_order_relaxed),
        rtHits,
        stats.screenRenders,
        gOtherHits.load(std::memory_order_relaxed),
        stats.advances,
        ticksToMilliseconds(stats.advancedTicks[VibrantClock]),
        ticksToMilliseconds(stats.advancedTicks[RayClock]),
        std::chrono::duration<double, std::milli>(gInterfaceTime).count(),
        stats.expectedSeconds * 1000.0,
        stats.nativeFrames,
        stats.tokens[capture],
        stats.tokens[warmup],
        stats.tokens[extra],
        stats.renders[capture],
        stats.renders[warmup],
        stats.renders[extra],
        stats.renders[keep],
        stats.renders[capture] - stats.tokens[capture],
        stats.captureGaps,
        stats.captureGaps == 0 ? 0 : stats.extraPerCaptureMin,
        stats.extraPerCaptureMax,
        stats.skipped[VibrantClock],
        stats.skipped[RayClock],
        ticksToMilliseconds(gClocks[VibrantClock].offset.load(std::memory_order_relaxed)),
        ticksToMilliseconds(gClocks[RayClock].offset.load(std::memory_order_relaxed))
    );
}

} // namespace

void beginOfflineRenderTime() {
    std::scoped_lock lock(gStateMutex);
    if (gSessionOpen) return;
    gSessionOpen = true;
    gStats       = {};
    gVibrantHits.store(0, std::memory_order_relaxed);
    for (auto& hits : gRaySiteHits) hits.store(0, std::memory_order_relaxed);
    gOtherHits.store(0, std::memory_order_relaxed);

    gInterfaceTime = {};
    gScreenTimes.clear();
    gLastFrameAt = std::chrono::steady_clock::now();
    gRenderSceneStep.reset();
    if (!gParticleHookInstalled) {
        gParticleHookInstalled = OfflineRenderParticleSystemHook::hook() == 0;
        if (!gParticleHookInstalled) {
            Playback::getInstance().getSelf().getLogger().warn(
                "Export timing of particle systems is unavailable; they follow the wall clock"
            );
        }
    }
    if (!gScreenHookInstalled) {
        gScreenHookInstalled = OfflineRenderScreenAnimationHook::hook() == 0;
        if (!gScreenHookInstalled) {
            Playback::getInstance().getSelf().getLogger().warn(
                "Export timing of interface animations is unavailable; they follow the wall clock"
            );
        }
    }

    if (gInstall == InstallState::NotTried) {
        gVerify  = installDetour();
        gInstall = gVerify == "ok" ? InstallState::Installed : InstallState::Rejected;
        if (gInstall == InstallState::Rejected) {
            Playback::getInstance().getSelf().getLogger().warn(
                "Export timing of ray tracing and Vibrant Visuals is unavailable on this game build (check={}); they "
                "follow the wall clock",
                gVerify
            );
        }
    }
    if (gInstall != InstallState::Installed) return;

    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    gFrequency          = frequency.QuadPart;
    auto const original = gOriginal.load(std::memory_order_acquire);
    // The lead covers reads that land between this store and the switch, so the clock never steps back.
    auto const lead = gFrequency / 1000;
    for (auto& clock : gClocks) {
        clock.value.store(original() + clock.offset.load(std::memory_order_relaxed) + lead, std::memory_order_relaxed);
        clock.readsSinceStep.store(0, std::memory_order_relaxed);
    }
    gActive.store(true, std::memory_order_release);
}

void endOfflineRenderTime() {
    std::scoped_lock lock(gStateMutex);
    if (!gSessionOpen) return;
    gSessionOpen = false;
    if (gActive.load(std::memory_order_relaxed)) {
        // Offsets land before the switch flips, so a read in between still returns at least the virtual value.
        auto const real = gOriginal.load(std::memory_order_acquire)();
        for (auto& clock : gClocks) {
            clock.offset.store(clock.value.load(std::memory_order_relaxed) - real, std::memory_order_release);
        }
        gActive.store(false, std::memory_order_release);
    }
    reportSession();
    // The screens kept the real time of their last render, so their next step is measured from there again.
    if (gScreenHookInstalled && OfflineRenderScreenAnimationHook::unhook()) gScreenHookInstalled = false;
    if (gParticleHookInstalled && OfflineRenderParticleSystemHook::unhook()) gParticleHookInstalled = false;
    gRenderSceneStep.reset();
    gScreenTimes.clear();
}

void advanceOfflineRenderTime(OfflineRenderClockKind kind, float deltaTicks, bool firstRender) {
    std::scoped_lock lock(gStateMutex);
    if (!gSessionOpen) return;
    auto const index = static_cast<size_t>(kind);
    ++gStats.renders[index];
    if (kind == OfflineRenderClockKind::Capture && firstRender) {
        if (gStats.captureSeen) {
            ++gStats.captureGaps;
            gStats.extraPerCaptureMin = std::min(gStats.extraPerCaptureMin, gStats.sinceCapture);
            gStats.extraPerCaptureMax = std::max(gStats.extraPerCaptureMax, gStats.sinceCapture);
        }
        gStats.captureSeen  = true;
        gStats.sinceCapture = 0;
    } else if (gStats.captureSeen) {
        ++gStats.sinceCapture;
    }
    if (firstRender) ++gStats.tokens[index];
    gLastFrameAt = std::chrono::steady_clock::now();

    double const seconds = static_cast<double>(deltaTicks) / 20.0;
    // The scene holds still through warm-up, so only the renderers' time runs there.
    gRenderSceneStep = kind != OfflineRenderClockKind::Warmup && seconds > 0.0
                         ? std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<double>(seconds))
                         : std::chrono::nanoseconds{};
    if (!(seconds > 0.0)) return;

    ++gStats.advances;
    gStats.expectedSeconds += seconds;
    gInterfaceTime += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<double>(seconds));
    if (!gActive.load(std::memory_order_relaxed)) return;
    stepClock(VibrantClock, std::min(seconds, VibrantMaxStepSeconds));
    stepClock(RayClock, seconds);
}

void finishOfflineRenderTime() {
    std::scoped_lock lock(gStateMutex);
    gRenderSceneStep.reset();
}

void advanceOfflineRenderTimeForNativeFrame() {
    std::scoped_lock lock(gStateMutex);
    if (!gSessionOpen) return;
    auto const now = std::chrono::steady_clock::now();
    ++gStats.nativeFrames;
    gInterfaceTime += now - gLastFrameAt;
    gLastFrameAt    = now;
}

void releaseOfflineRenderTimeHooks() {
    std::scoped_lock lock(gStateMutex);
    if (gInstall != InstallState::Installed) return;
    gActive.store(false, std::memory_order_release);
    gInstall = InstallState::Released;
    if (writeSlot(gSlot, &queryCounterDetour, gOriginal.load(std::memory_order_acquire))) {
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
        while (gInFlightDetours.load(std::memory_order_acquire) != 0
               && std::chrono::steady_clock::now() < deadline) {
            if (!SwitchToThread()) Sleep(0);
        }
        // A later enable may patch again.
        gInstall = InstallState::NotTried;
    } else {
        Playback::getInstance().getSelf().getLogger().warn(
            "The renderer clock import changed after Playback patched it; left it in place"
        );
    }
}

} // namespace playback::exporting
