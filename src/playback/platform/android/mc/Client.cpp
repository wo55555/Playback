#include "playback/platform/android/mc/ClientInternal.h"

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/PlayerNametagCodec.h"
#include "playback/core/replay/EntityRenderPoseStore.h"
#include "playback/core/replay/ReplayScreenEffectPolicy.h"
#include "playback/core/ui/InterruptionPolicy.h"
#include "playback/exporting/EcoModeJournal.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/exporting/ExportEcoModeController.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/mc/Env.h"
#include "playback/platform/android/mc/anchors/Arm64Decode.h"
#include "playback/state/EditorContext.h"
#include "playback/utils/Log.h"

#if defined(__ANDROID__)
#include <dlfcn.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
#include <pl/memory/Hook.hpp>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace playback::platform::android::detail {

thread_local bool     gDrivingFmodNrtUpdate = false;
thread_local unsigned gLeaseDepth{};

RuntimeDispatch& gDispatch = *new RuntimeDispatch;

int64_t committedOverlayTick() {
    auto& c = game::activeContext();
    std::shared_ptr<core::replay::EntityRenderPoseStore const> store;
    {
        std::lock_guard lock(c.mutex);
        store = c.entityPoseSampler.store;
    }
    return store ? store->lastCommittedTick() : -1;
}

float rayDistance(game::Vec3 a, game::Vec3 b) noexcept {
    float const dx = b.x - a.x, dy = b.y - a.y, dz = b.z - a.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

[[nodiscard]] bool isValidVtable(uintptr_t va, AndroidGameAnchors const& a) noexcept {
    uintptr_t const ptr = mc::stripTag(va);
    if (!isSaneAddr(ptr) || ptr % alignof(void*) != 0) return false;
    return !a.imageSize || (ptr >= mc::stripTag(a.loadBias) && ptr - mc::stripTag(a.loadBias) < a.imageSize);
}

[[nodiscard]] bool readProcessMemory(uintptr_t address, size_t bytes, void* out) noexcept {
    if (out == nullptr || bytes == 0 || address < 0x10000ULL) return false;
    if (address > std::numeric_limits<uintptr_t>::max() - bytes) return false;
#if defined(__ANDROID__)
    iovec const   local{out, bytes};
    iovec const   remote{reinterpret_cast<void*>(address), bytes};
    ssize_t const got = ::process_vm_readv(::getpid(), &local, 1u, &remote, 1u, 0u);
    return got == static_cast<ssize_t>(bytes);
#else
    (void)address;
    (void)bytes;
    (void)out;
    return false;
#endif
}

[[nodiscard]] uintptr_t
resolveInstanceVtableFn(void const* obj, int slot, uintptr_t fallbackVa, AndroidGameAnchors const& a) noexcept {
    if (slot >= 0 && isSanePtr(obj)) {
        auto const vt = readField<uintptr_t>(obj, 0);
        if (isSaneAddr(vt)) {
            auto const fn = readField<uintptr_t>(
                reinterpret_cast<void const*>(mc::stripTag(vt)),
                static_cast<size_t>(slot) * sizeof(uintptr_t)
            );
            if (isCodePtrInImage(fn, a)) return mc::stripTag(fn);
        }
    }
    return isCodePtrInImage(fallbackVa, a) ? mc::stripTag(fallbackVa) : 0;
}

[[nodiscard]] void* resolveMinecraftNewFn() noexcept {
#if defined(__ANDROID__)
    if (void* handle = ::dlopen("libminecraftpe.so", RTLD_NOLOAD | RTLD_NOW)) {
        void* sym = ::dlsym(handle, "_Znwm");
        ::dlclose(handle);
        if (sym) return sym;
    }

    return ::dlsym(RTLD_DEFAULT, "_Znwm");
#else
    return reinterpret_cast<void*>(static_cast<void* (*)(std::size_t)>(&::operator new));
#endif
}

[[nodiscard]] void* resolveMinecraftDeleteFn() noexcept {
#if defined(__ANDROID__)
    void* sym = nullptr;
    if (void* handle = ::dlopen("libminecraftpe.so", RTLD_NOLOAD | RTLD_NOW)) {
        sym = ::dlsym(handle, "_ZdlPv");
        ::dlclose(handle);
    }

    if (!sym) {
        sym = ::dlsym(RTLD_DEFAULT, "_ZdlPv");
    }
    if (sym) {
        return sym;
    }
#endif
    return reinterpret_cast<void*>(&std::free);
}

[[nodiscard]] uintptr_t resolveCiGetSceneStackVa(AndroidGameAnchors const& anchors) noexcept {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (!isCodePtrInImage(anchors.ciIsInGameVa, anchors) || !isSaneAddr(anchors.vtableClientInstance)
        || anchors.ciSlotCount <= 0 || anchors.textStart == 0 || anchors.textEnd <= anchors.textStart) {
        return 0;
    }


    constexpr size_t kMaxInspectInsns = 64u;
    uintptr_t const  fnStart          = mc::stripTag(anchors.ciIsInGameVa);
    uintptr_t const  textEnd          = mc::stripTag(anchors.textEnd);
    if (fnStart + kMaxInspectInsns * 4u > textEnd) {
        return 0;
    }

    auto const* insns = reinterpret_cast<uint32_t const*>(fnStart);
    for (size_t k = 1u; k < kMaxInspectInsns; ++k) {
        // Match ARM64 BLR Xn: 11010110 00111111 000000nn nnn00000
        if ((insns[k] & 0xFFFFFC1Fu) != 0xD63F0000u) continue;
        uint32_t const blrRn = (insns[k] >> 5) & 0x1Fu;
        size_t const   jMin  = (k > 5u) ? (k - 5u) : 0u;
        for (size_t j = k; j-- > jMin;) {
            // Match ARM64 LDR Xt, [Xn, #uimm]: 11111001 01iiiiii iiiiiinn nnnttttt
            if ((insns[j] & 0xFFC00000u) == 0xF9400000u) {
                uint32_t const rt = insns[j] & 0x1Fu;
                if (rt == blrRn) {
                    int32_t const voff = static_cast<int32_t>(((insns[j] >> 10) & 0xFFFu) * 8u);
                    int const     slot = voff / 8;
                    if (voff > 0 && slot >= 0 && slot < anchors.ciSlotCount) {
                        uintptr_t const vt = mc::stripTag(anchors.vtableClientInstance);
                        uintptr_t const fn = readField<uintptr_t>(reinterpret_cast<void const*>(vt), voff);
                        if (isCodePtrInImage(fn, anchors)) {
                            return fn;
                        }
                    }
                }
                break;
            }
        }
    }
#else
    (void)anchors;
#endif
    return 0;
}

[[nodiscard]] int32_t resolveCiSceneStackOff(AndroidGameAnchors const& anchors) noexcept {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    uintptr_t const getSsVa = resolveCiGetSceneStackVa(anchors);
    if (!isCodePtrInImage(getSsVa, anchors) || anchors.textEnd <= anchors.textStart) {
        return -1;
    }


    constexpr size_t kMaxGetterInsns = 16u;
    uintptr_t const  fnStart         = mc::stripTag(getSsVa);
    uintptr_t const  textEnd         = mc::stripTag(anchors.textEnd);
    if (fnStart + kMaxGetterInsns * 4u > textEnd) {
        return -1;
    }

    // ClientInstance::getSceneStack() loads raw SceneStack* directly via LDR X*, [X0, #uimm].
    auto const* insns = reinterpret_cast<uint32_t const*>(fnStart);
    for (size_t k = 0; k < kMaxGetterInsns; ++k) {
        if ((insns[k] & 0xFFC00000u) == 0xF9400000u) {
            uint32_t const rn  = (insns[k] >> 5) & 0x1Fu;
            int32_t const  off = static_cast<int32_t>(((insns[k] >> 10) & 0xFFFu) * 8u);
            if (rn == 0u && off >= 0x100 && off <= 0x2000) {
                return off;
            }
        }
    }
#else
    (void)anchors;
#endif
    return -1;
}

[[nodiscard]] int32_t resolveMgMainSceneStackOff(AndroidGameAnchors const& anchors) noexcept {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (anchors.ciGetCurrentSceneStackSlot < 4 || anchors.ciMinecraftGameOff < 0
        || !isSaneAddr(anchors.vtableClientInstance) || !isSaneAddr(anchors.vtableMinecraftGame)
        || anchors.ciSlotCount <= 0 || anchors.mgSlotCount <= 0 || anchors.textStart == 0
        || anchors.textEnd <= anchors.textStart) {
        return -1;
    }

    uintptr_t const vtCi    = mc::stripTag(anchors.vtableClientInstance);
    uintptr_t const vtMg    = mc::stripTag(anchors.vtableMinecraftGame);
    uintptr_t const textEnd = mc::stripTag(anchors.textEnd);

    auto const decodeLdrX = [](uint32_t w, uint32_t& rt, uint32_t& rn, int32_t& off) noexcept -> bool {
        if ((w & 0xFFC00000u) != 0xF9400000u) return false;
        rt  = w & 0x1Fu;
        rn  = (w >> 5) & 0x1Fu;
        off = static_cast<int32_t>(((w >> 10) & 0xFFFu) * 8u);
        return true;
    };

    auto const decodeThunkMgOff = [&](int ciSlot) noexcept -> int32_t {
        if (ciSlot < 0 || ciSlot >= anchors.ciSlotCount) return -1;
        uintptr_t const fn = readField<uintptr_t>(reinterpret_cast<void const*>(vtCi), ciSlot * 8);
        if (!isCodePtrInImage(fn, anchors)) return -1;
        uintptr_t const fnStart = mc::stripTag(fn);
        if (fnStart + 16u > textEnd) return -1;

        auto const* insns = reinterpret_cast<uint32_t const*>(fnStart);
        uint32_t    rt0 = 0, rn0 = 0, rt1 = 0, rn1 = 0, rt2 = 0, rn2 = 0;
        int32_t     off0 = 0, off1 = 0, mgVoff = 0;
        if (!decodeLdrX(insns[0], rt0, rn0, off0) || rt0 != 0u || rn0 != 0u || off0 != anchors.ciMinecraftGameOff) {
            return -1;
        }
        if (!decodeLdrX(insns[1], rt1, rn1, off1) || rt1 == 0u || rt1 == 31u || rn1 != 0u || off1 != 0) {
            return -1;
        }
        if (!decodeLdrX(insns[2], rt2, rn2, mgVoff) || rt2 == 0u || rt2 == 31u || rn2 != rt1 || mgVoff <= 0) {
            return -1;
        }
        int const mgSlot = mgVoff / 8;
        if (mgSlot < 0 || mgSlot >= anchors.mgSlotCount) return -1;
        if ((insns[3] & 0xFFFFFC1Fu) != 0xD61F0000u || ((insns[3] >> 5) & 0x1Fu) != rt2) {
            return -1;
        }

        uintptr_t const mgFn = readField<uintptr_t>(reinterpret_cast<void const*>(vtMg), mgVoff);
        if (!isCodePtrInImage(mgFn, anchors)) return -1;
        uintptr_t const  mgStart         = mc::stripTag(mgFn);
        constexpr size_t kMaxGetterInsns = 16u;
        if (mgStart + kMaxGetterInsns * 4u > textEnd) return -1;

        auto const* mgInsns = reinterpret_cast<uint32_t const*>(mgStart);
        for (size_t k = 0; k < kMaxGetterInsns; ++k) {
            uint32_t rt = 0, rn = 0;
            int32_t  off = 0;
            if (decodeLdrX(mgInsns[k], rt, rn, off) && rn == 0u && off >= 0x200 && off <= 0x8000) {
                return off;
            }
        }
        return -1;
    };

    int const curSS     = anchors.ciGetCurrentSceneStackSlot;
    int32_t   exactOff  = -1;
    int32_t   uniqueOff = -1;
    bool      ambiguous = false;
    for (int s = curSS - 4; s <= curSS - 1; ++s) {
        int32_t const off = decodeThunkMgOff(s);
        if (off < 0) continue;
        if (s == curSS - 2) {
            exactOff = off;
        }
        if (uniqueOff < 0) {
            uniqueOff = off;
        } else if (uniqueOff != off) {
            ambiguous = true;
        }
    }
    if (exactOff >= 0) return exactOff;
    return !ambiguous ? uniqueOff : -1;
#else
    (void)anchors;
    return -1;
#endif
}

[[nodiscard]] std::string_view viewMcLibcxxString(void const* ptr) noexcept {
    if (!isSanePtr(ptr)) {
        return {};
    }

    uint64_t words[3]{};
    static_assert(sizeof(words) == sizeof(McLibcxxString), "McLibcxxString words size mismatch");
    std::memcpy(words, ptr, sizeof(words));
    if ((words[0] & 1ULL) == 0ULL) {
        size_t const len = std::min<size_t>(static_cast<size_t>((words[0] & 0xFFULL) >> 1u), 22u);
        return std::string_view(static_cast<char const*>(ptr) + 1, len);
    }
    size_t const len     = static_cast<size_t>(words[1]);
    uintptr_t    rawAddr = static_cast<uintptr_t>(words[2]);
    if (!isSaneAddr(rawAddr)) {
        return {};
    }
    return std::string_view(reinterpret_cast<char const*>(rawAddr), std::min<size_t>(len, 4096u));
}

[[nodiscard]] std::string decodeAndFreeMcString(McLibcxxString& raw, void* deleteFnPtr) {
    if ((raw.words[0] & 1ULL) == 0ULL) {
        size_t const len = std::min<size_t>(static_cast<size_t>((raw.words[0] & 0xFFULL) >> 1u), 22u);
        auto const*  buf = reinterpret_cast<char const*>(raw.words) + 1;
        return std::string(buf, len);
    }


    size_t const len     = static_cast<size_t>(raw.words[1]);
    uintptr_t    rawAddr = static_cast<uintptr_t>(raw.words[2]);
    std::string  out;
    if (isSaneAddr(rawAddr)) {
        auto const*  ptr     = reinterpret_cast<char const*>(rawAddr);
        size_t const safeLen = std::min<size_t>(len, 4096u);
        out.assign(ptr, safeLen);
        if (deleteFnPtr != nullptr) {
            reinterpret_cast<DeleteVoidFn>(deleteFnPtr)(reinterpret_cast<void*>(rawAddr));
        }
    }
    raw.words[0] = 0;
    raw.words[1] = 0;
    raw.words[2] = 0;
    return out;
}

[[nodiscard]] std::string extractAndFreeMcPacketBuffer(McLibcxxString& raw, void* deleteFnPtr, bool* outOversized) {
    if (outOversized) {
        *outOversized = false;
    }

    if ((raw.words[0] & 1ULL) == 0ULL) {
        size_t const len = std::min<size_t>(static_cast<size_t>((raw.words[0] & 0xFFULL) >> 1u), 22u);
        auto const*  buf = reinterpret_cast<char const*>(raw.words) + 1;
        std::string  out(buf, len);
        raw.words[0] = 0;
        raw.words[1] = 0;
        raw.words[2] = 0;
        return out;
    }

    size_t const len     = static_cast<size_t>(raw.words[1]);
    uintptr_t    rawAddr = static_cast<uintptr_t>(raw.words[2]);
    std::string  out;
    bool const   oversized = len > kMaxSerializedPacketBytes;
    if (outOversized) {
        *outOversized = oversized;
    }
    if (isSaneAddr(rawAddr)) {
        if (!oversized) {
            out.assign(reinterpret_cast<char const*>(rawAddr), len);
        }
        if (deleteFnPtr != nullptr) {
            reinterpret_cast<DeleteVoidFn>(deleteFnPtr)(reinterpret_cast<void*>(rawAddr));
        }
    }
    raw.words[0] = 0;
    raw.words[1] = 0;
    raw.words[2] = 0;
    return out;
}

void releaseMcSharedPtr(AndroidGameRuntime::RawSharedPtr& sp) noexcept {
    void* cntrl = sp.cntrl;
    sp.ptr      = nullptr;
    sp.cntrl    = nullptr;
    if (!isSanePtr(cntrl)) {
        return;
    }


    auto* sharedOwners = reinterpret_cast<int64_t*>(static_cast<uint8_t*>(cntrl) + 8);
    if (__atomic_sub_fetch(sharedOwners, int64_t{1}, __ATOMIC_ACQ_REL) == int64_t{-1}) {
        uintptr_t const vt = readField<uintptr_t>(cntrl, 0);
        if (!isSaneAddr(vt)) {
            return;
        }
        auto const*     vtable           = reinterpret_cast<uintptr_t const*>(mc::stripTag(vt));
        uintptr_t const onZeroShared     = vtable[2];
        uintptr_t const onZeroSharedWeak = vtable[3];
        using ControlBlockVoidFn         = void (*)(void*);

        if (isSaneAddr(onZeroShared)) {
            reinterpret_cast<ControlBlockVoidFn>(mc::stripTag(onZeroShared))(cntrl);
        }
        auto* weakOwners = reinterpret_cast<int64_t*>(static_cast<uint8_t*>(cntrl) + 16);
        if (__atomic_load_n(weakOwners, __ATOMIC_ACQUIRE) == int64_t{0}
            || __atomic_sub_fetch(weakOwners, int64_t{1}, __ATOMIC_ACQ_REL) == int64_t{-1}) {
            if (isSaneAddr(onZeroSharedWeak)) {
                reinterpret_cast<ControlBlockVoidFn>(mc::stripTag(onZeroSharedWeak))(cntrl);
            }
        }
    }
}

[[nodiscard]] int getPacketId(void const* pkt, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(pkt) || a.packetGetIdSlot < 0) {
        return -1;
    }

    uintptr_t const pktVt = readField<uintptr_t>(pkt, 0);
    if (!isSaneAddr(pktVt)) {
        return -1;
    }
    uintptr_t const getIdFnVa =
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(pktVt)), a.packetGetIdSlot * 8);
    if (!isCodePtrInImage(getIdFnVa, a)) {
        return -1;
    }
    return reinterpret_cast<PacketGetIdFn>(mc::stripTag(getIdFnVa))(pkt);
}

[[nodiscard]] std::optional<uint32_t>
getPacketSerializationMode(void const* pkt, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(pkt) || a.packetGetSerializationModeSlot < 0) {
        return std::nullopt;
    }

    uintptr_t const pktVt = readField<uintptr_t>(pkt, 0);
    if (!isSaneAddr(pktVt)) {
        return std::nullopt;
    }
    uintptr_t const getModeFnVa =
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(pktVt)), a.packetGetSerializationModeSlot * 8);
    if (!isCodePtrInImage(getModeFnVa, a)) {
        return std::nullopt;
    }
    return reinterpret_cast<PacketGetSerializationModeFn>(mc::stripTag(getModeFnVa))(pkt);
}

[[nodiscard]] std::string
serializePacket(void const* pkt, AndroidGameAnchors const& a, void* deleteFnPtr, bool* outOversized) {
    if (outOversized) {
        *outOversized = false;
    }

    if (!isSanePtr(pkt) || a.packetWriteSlot < 0 || !isSaneAddr(a.vtableBinaryStream)) {
        return {};
    }
    uintptr_t const pktVt = readField<uintptr_t>(pkt, 0);
    if (!isSaneAddr(pktVt)) {
        return {};
    }
    uintptr_t const writeFnVa =
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(pktVt)), a.packetWriteSlot * 8);
    if (!isCodePtrInImage(writeFnVa, a)) {
        return {};
    }

    McBinaryStream bs{};
    bs.vptr           = mc::stripTag(a.vtableBinaryStream);
    bs.mView          = {};
    bs.mReadPointer   = 0;
    bs.mHasOverflowed = false;
    bs.mBuffer        = &bs.mOwnedBuffer;

    reinterpret_cast<PacketWriteFn>(mc::stripTag(writeFnVa))(pkt, &bs);
    return extractAndFreeMcPacketBuffer(bs.mOwnedBuffer, deleteFnPtr, outOversized);
}

void warnOversizedPacket(uint16_t packetId) {
    static std::atomic<uint64_t> skipped{0};
    uint64_t const               count = skipped.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (count <= 8u || (count % 100u) == 0u) {
        {
            game::system::log(
                game::activeContext(),
                game::LogLevel::Warn,
                "AndroidGameRuntime: skipped oversized serialized packet id=" + std::to_string(packetId)
                    + " limit=" + std::to_string(kMaxSerializedPacketBytes) + " count=" + std::to_string(count)
            );
        }
    }
}

[[nodiscard]] void* getMinecraftGamePtr(void* ci, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(ci)) {
        return nullptr;
    }

    void* mg = nullptr;
    if (a.ciMinecraftGameOff >= 0) {
        mg = readField<void*>(ci, a.ciMinecraftGameOff);
    }
    if (!isSanePtr(mg) && isCodePtrInImage(a.ciGetMinecraftGameVa, a)) {
        mg = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetMinecraftGameVa))(ci);
    }
    return isSanePtr(mg) ? mg : nullptr;
}

[[nodiscard]] void* getLevelRendererPtr(void* ci, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(ci)) {
        return nullptr;
    }

    void* lr = nullptr;
    if (a.ciLevelRendererOff >= 0) {
        lr = readField<void*>(ci, a.ciLevelRendererOff);
    }
    if (!isSanePtr(lr) && isCodePtrInImage(a.ciGetLevelRendererVa, a)) {
        lr = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetLevelRendererVa))(ci);
    }
    return isSanePtr(lr) ? lr : nullptr;
}

[[nodiscard]] bool hasLocalServerInstance(void* mg, AndroidGameAnchors const& a) noexcept {
    return isCodePtrInImage(a.mgGetServerInstanceVa, a)
        && isSanePtr(reinterpret_cast<MgPtrFn>(mc::stripTag(a.mgGetServerInstanceVa))(mg));
}

[[nodiscard]] bool reportsInServer(void* mg, AndroidGameAnchors const& a) noexcept {
    if (isCodePtrInImage(a.mgIsInServerVa, a) && reinterpret_cast<MgBoolFn>(mc::stripTag(a.mgIsInServerVa))(mg)) {
        return true;
    }

    if (a.mgGameServerStartupOff < 0 || !isCodePtrInImage(a.igssIsInServerVa, a)) return false;
    void* igss = reinterpret_cast<uint8_t*>(mg) + a.mgGameServerStartupOff;
    return reinterpret_cast<MgBoolFn>(mc::stripTag(a.igssIsInServerVa))(igss);
}

[[nodiscard]] bool isRemoteServerActive(void* mg, AndroidGameAnchors const& a) noexcept {
    // A hosted world is local even if an Android isInServer anchor also reports it as connected.
    return isSanePtr(mg) && !hasLocalServerInstance(mg, a) && reportsInServer(mg, a);
}

[[nodiscard]] bool subChunkBlockResetImpl(
    uintptr_t                 fnVa,
    AndroidGameAnchors const& a,
    void*                     subChunk,
    void const*               block,
    bool                      resetBlockLight,
    bool                      resetSkyLight
) noexcept {
    if (!isSanePtr(subChunk) || !isSanePtr(block) || !isCodePtrInImage(fnVa, a)) {
        return false;
    }

    reinterpret_cast<SubChunkBlockResetFn>(mc::stripTag(fnVa))(subChunk, block, resetBlockLight, resetSkyLight);
    return true;
}

bool clientInstanceUpdateDetour(void* ci, bool a, bool b) {
    return AndroidGameRuntime::instance().onClientInstanceUpdate(ci, a, b);
}

void levelTickDetour(void* level) { AndroidGameRuntime::instance().onLevelTick(level); }

void serverLevelSubTickDetour(void* serverLevel) { AndroidGameRuntime::instance().onServerLevelSubTick(serverLevel); }

void loopbackSendDetour(void* sender, void* packet) { AndroidGameRuntime::instance().onLoopbackSend(sender, packet); }

uint32_t minecraftScreenControllerTickDetour(void* controller) {
    return AndroidGameRuntime::instance().onMinecraftScreenControllerTick(controller);
}

uint32_t startMenuScreenControllerTickDetour(void* controller) {
    return AndroidGameRuntime::instance().onStartMenuScreenControllerTick(controller);
}

AndroidGameRuntime::RawSharedPtr createPacketDetour(int packetId) {
    return AndroidGameRuntime::instance().onCreatePacket(packetId);
}

bool optionsGetHideHudDetour(void* self) { return AndroidGameRuntime::instance().onOptionsGetHideHud(self); }

uint32_t screenControllerHandleEventDetour(void* ctrl, void* screenEvent) {
    return AndroidGameRuntime::instance().onScreenControllerHandleEvent(ctrl, screenEvent);
}

bool screenControllerBind4Detour(
    void*       ctrl,
    void const* bindingName,
    uint32_t    bindingHash,
    void const* bindingNameOverride,
    void*       bag
) {
    return AndroidGameRuntime::instance()
        .onScreenControllerBind4(ctrl, bindingName, bindingHash, bindingNameOverride, bag);
}

uint32_t hudScreenControllerTickDetour(void* ctrl) {
    return AndroidGameRuntime::instance().onHudScreenControllerTick(ctrl);
}

void lrcCameraPosUpdaterDetour(void* lrc, void* camState) {
    AndroidGameRuntime::instance().onLrcCameraPosUpdater(lrc, camState);
}

float dimensionGetTimeOfDayDetour(void* dim, int32_t time, float alpha) {
    auto& rt = AndroidGameRuntime::instance();
    if (rt.isOnGameThread() && rt.isInWorld() && !rt.isStopping()) {
        auto& c = game::activeContext();
        std::lock_guard lock(c.mutex);
        if (c.observed.session == rt.worldSessionId()) c.observed.time = time;
    }
    return AndroidGameRuntime::instance().onDimensionGetTimeOfDay(dim, time, alpha);
}

void lrpTickRainDetour(void* lrp) { AndroidGameRuntime::instance().onLrpTickRain(lrp); }

void theEndDimensionTickDetour(void* dim) { AndroidGameRuntime::instance().onTheEndDimensionTick(dim); }

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
AndroidGameRuntime::RawOpaqueVector extractRenderTextObjectsDetour(
    void*                        self,
    void*                        font,
    void*                        tessellator,
    void*                        actor,
    void const*                  str,
    AndroidGameRuntime::RawVec3  camTargetPos,
    float                        a,
    AndroidGameRuntime::RawColor color
) {
    return AndroidGameRuntime::instance()
        .onExtractRenderTextObjects(self, font, tessellator, actor, str, camTargetPos, a, color);
}

void screenViewRenderDetour(void* screen, void* uiRenderContext) {
    AndroidGameRuntime::instance().onScreenViewRender(screen, uiRenderContext);
}

void particleEngineTickDetour(void* engine, float deltaSeconds, bool paused) {
    AndroidGameRuntime::instance().onParticleEngineTick(engine, deltaSeconds, paused);
}

// AAPCS64 assigns general-purpose and floating-point arguments independently. Keep
// both banks live through RuntimeEntry's lease acquisition and the visibility check.
template <size_t Index>
void particleRenderDetour(
    void* x0, void* x1, void* x2, void* x3, void* x4, void* x5, void* x6, void* x7,
    double d0, double d1, double d2, double d3, double d4, double d5, double d6, double d7
) {
    auto& hooks = presentationHooks;
    if (hooks.particleRenderHooked && AndroidGameRuntime::instance().areReplayParticlesHidden()) return;
    auto orig = reinterpret_cast<decltype(&particleRenderDetour<Index>)>(loadOrigPtr(hooks.particleRenderOriginal[Index]));
    if (orig) orig(x0, x1, x2, x3, x4, x5, x6, x7, d0, d1, d2, d3, d4, d5, d6, d7);
}

void* sceneClearPassCreateDetour(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6) {
    return AndroidGameRuntime::instance().onSceneClearPassCreate(a0, a1, a2, a3, a4, a5, a6);
}

void lrcRenderSkyDetour(void* arg0, void* arg1, void* arg2, void* arg3) {
    AndroidGameRuntime::instance().onLrcRenderSky(arg0, arg1, arg2, arg3);
}

void lrcRenderCloudsDetour(void* closure) { AndroidGameRuntime::instance().onLrcRenderClouds(closure); }

void mcUpdateGraphicsDetour(void* mg, void const* ci, void const* timer) {
    AndroidGameRuntime::instance().onMcUpdateGraphics(mg, ci, timer);
}

void gameRendererRenderCurrentFrameDetour(void* gr, float partialTick) {
    AndroidGameRuntime::instance().onGameRendererRenderCurrentFrame(gr, partialTick);
}

void clientInstanceOnTickDetour(void* ci, int nTick, int maxTick) {
    AndroidGameRuntime::instance().onClientInstanceOnTick(ci, nTick, maxTick);
}

void timerAdvanceTimeDetour(void* timer, float maxDelta, bool isSim) {
    AndroidGameRuntime::instance().onTimerAdvanceTime(timer, maxDelta, isSim);
}

uintptr_t renderChunkEndRebuildDetour(
    void*     renderChunkShared,
    uintptr_t a1,
    uintptr_t a2,
    uintptr_t a3,
    uintptr_t a4,
    uintptr_t a5,
    uintptr_t a6,
    uintptr_t a7
) {
    return AndroidGameRuntime::instance().onRenderChunkEndRebuild(renderChunkShared, a1, a2, a3, a4, a5, a6, a7);
}

void ssfUpdateDetour(void* ssf, float dt) { AndroidGameRuntime::instance().onSsfUpdate(ssf, dt); }

bool ssfLoadFromMemoryDetour(void* ssf, void const* corePath, char const* data, uint64_t size) {
    return AndroidGameRuntime::instance().onSsfLoadFromMemory(ssf, corePath, data, size);
}

uint64_t ssfPlayAtDetour(
    void* ssf, void const* soundPath, void const* soundEvent, void const* eventName, uint64_t soundHandle,
    float x, float y, float z, float volume, float pitch, bool is3D, float minDistance, float maxDistance,
    bool useLegacyMaxDistance, bool isTTS, SsfServerSoundHandleOpt serverSoundHandle, int32_t loopCount,
    float volumeBase
) {
    return AndroidGameRuntime::instance().onSsfPlayAt(
        ssf, soundPath, soundEvent, eventName, soundHandle, x, y, z, volume, pitch, is3D, minDistance, maxDistance,
        useLegacyMaxDistance, isTTS, serverSoundHandle, loopCount, volumeBase
    );
}

int ssfUpdateThunkDetour(void* ssf) { return AndroidGameRuntime::instance().onSsfUpdateThunk(ssf); }

uintptr_t ssfStreamPauseDetour(void* ssf, uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    return AndroidGameRuntime::instance().onSsfStreamPause(ssf, a1, a2, a3);
}

void actorRenderDispatcherRender6Detour(
    void*       self,
    void*       ctx,
    void*       actor,
    void const* cameraTargetPos,
    void const* pos,
    void const* rot,
    bool        ignoreLighting
) {
    AndroidGameRuntime::instance()
        .onActorRenderDispatcherRender6(self, ctx, actor, cameraTargetPos, pos, rot, ignoreLighting);
}

void actorRenderDispatcherRender5Detour(
    void*       self,
    void*       ctx,
    void*       actor,
    void const* pos,
    void const* rot,
    bool        ignoreLighting
) {
    AndroidGameRuntime::instance().onActorRenderDispatcherRender5(self, ctx, actor, pos, rot, ignoreLighting);
}

void actorRenderDispatcherRender3Detour(void* self, void* ctx, void* actor, bool ignoreLighting) {
    AndroidGameRuntime::instance().onActorRenderDispatcherRender3(self, ctx, actor, ignoreLighting);
}

std::array<HookEntry, AndroidGameRuntime::kMaxContainerKeepOpenHooks> const kContainerIsStillValidTrampolines =
    makeContainerIsStillValidTrampolines(std::make_index_sequence<AndroidGameRuntime::kMaxContainerKeepOpenHooks>{});
#endif

void proxyDispatcherDtor(void*) noexcept {}

void proxyDispatcherHandle(
    void const*                       dispatcher,
    void const*                       netId,
    void*                             callback,
    AndroidGameRuntime::RawSharedPtr* pktSp
) {
    AndroidGameRuntime::instance().onProxyHandle(dispatcher, netId, callback, pktSp);
}

alignas(8) void const* const kProxyDispatcherVtable[4] = {
    reinterpret_cast<void const*>(&proxyDispatcherDtor),
    reinterpret_cast<void const*>(&proxyDispatcherDtor),
    reinterpret_cast<void const*>(&proxyDispatcherHandle),
    nullptr,
};

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
bool installDetour(
    uintptr_t                 targetVa,
    AndroidGameAnchors const& anchors,
    HookEntry                 detourFn,
    void*&                    origSlot,
    HookHandle&               hookSlot,
    std::atomic<bool>&        hookedFlag,
    std::string_view          name
) {
    if (!isCodePtrInImage(targetVa, anchors)) {
        playback::log::warn(game::activeContext(), "AndroidGameRuntime: {} anchor unresolved; hook skipped", name);
        return false;
    }

    if (hookSlot.install(
            reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(targetVa)),
            detourFn,
            &origSlot,
            pl::memory::HookPriority::Normal
        )) {
        hookedFlag.store(true, std::memory_order_release);
        return true;
    }
    playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook {}", name);
    return false;
}

#endif

} // namespace playback::platform::android::detail

namespace playback::platform::android::detail {
bool ensureHandRenderHook(AndroidGameAnchors const& a);
} // namespace playback::platform::android::detail

namespace playback::platform::android {

using namespace detail;

float AndroidGameRuntime::HookOwner::selectFov(AndroidGameRuntime& runtime, float nativeFov) {
    if (runtime.isStopping() || !runtime.mCameraRenderEnabled.load(std::memory_order_acquire)) return nativeFov;

    if (auto const ctx = keyframe::currentCameraTimelineRenderContext();
        ctx && ctx->sample && core::camera::isFiniteCameraState(ctx->sample->state)) {
        return core::replay::selectReplayFov(true, ctx->sample->state.fov, nativeFov);
    }
    CameraOverrideState ov{};
    if (runtime.mCameraOverrideActive.load(std::memory_order_acquire)) {
        std::lock_guard lock(runtime.mOverrideMutex);
        ov = runtime.mCameraOverride;
    }
    return core::replay::selectReplayFov(ov.active, ov.fov, nativeFov);
}

float AndroidGameRuntime::HookOwner::lrpGetFovDetour(void* lrp, float alpha, bool applyEffects) {
    auto& runtime = AndroidGameRuntime::instance();
    DetourDepthGuard guard(runtime.mActiveDetours);
    auto const orig = reinterpret_cast<LrpGetFovFn>(loadOrigPtr(runtime.mOrigLrpGetFov));
    float const native = orig ? orig(lrp, alpha, applyEffects) : core::camera::kDefaultCameraFov;
    if (!applyEffects) return native;

    float const effective = selectFov(runtime, native);
    if (core::camera::isValidCameraFov(effective)) {
        runtime.mLastEffectiveFov.store(effective, std::memory_order_release);
    }
    return effective;
}

float AndroidGameRuntime::HookOwner::lrpGetFovWithoutGameplayDetour(void* self) {
    auto& runtime = AndroidGameRuntime::instance();
    DetourDepthGuard guard(runtime.mActiveDetours);
    auto const orig = reinterpret_cast<LrpGetFovWithoutGameplayFn>(
        loadOrigPtr(runtime.mHookOwner->origLrpGetFovWithoutGameplay)
    );
    return selectFov(runtime, orig ? orig(self) : core::camera::kDefaultCameraFov);
}

namespace {

core::ui::InterruptionPolicy gInterruptionPolicy;

void logEcoMode(exporting::EcoModeLogLevel level, std::string_view message) noexcept {
    auto& ctx = game::activeContext();
    switch (level) {
    case exporting::EcoModeLogLevel::Debug:
        playback::log::debug(ctx, message);
        break;
    case exporting::EcoModeLogLevel::Info:
        playback::log::info(ctx, message);
        break;
    case exporting::EcoModeLogLevel::Warn:
        playback::log::warn(ctx, message);
        break;
    }
}

exporting::ExportEcoModeController gEcoModeController{
    exporting::EcoModeJournalCallbacks{
        .write           = exporting::writeEcoModeJournal,
        .clear           = exporting::clearEcoModeJournal,
        .findInterrupted = exporting::findInterruptedEcoModeJournals,
        .discard         = exporting::discardEcoModeJournals,
    },
    logEcoMode,
};

std::atomic_bool gInterruptionUiVisible{false};
std::atomic_bool gInterruptionGameInputCaptured{false};

[[nodiscard]] bool isExportActiveNow() noexcept {
    return exporting::isExportActivityActive() || exporting::isOfflineRenderActivityActive();
}

[[nodiscard]] core::ui::InterruptionContext currentInterruptionContext() noexcept {
    bool const exportActive = isExportActiveNow();
    if (exportActive) return {.exportActive = true};
    return {
        .exportActive      = false,
        .uiVisible         = gInterruptionUiVisible.load(std::memory_order_acquire),
        .gameInputCaptured = gInterruptionGameInputCaptured.load(std::memory_order_acquire),
    };
}

[[nodiscard]] bool isIdleRouteString(void const* strAddr) noexcept {
    uintptr_t const addr = mc::stripTag(strAddr);
    if (!addr) return false;
    std::array<uint8_t, 24> buf{};
    if (!readProcessMemory(addr, buf.size(), buf.data())) return false;
    constexpr std::string_view kIdleRoute = "/idle-route";
    if ((buf[0] & 1u) == 0u) {
        size_t const len = buf[0] >> 1u;
        if (len != kIdleRoute.size()) return false;
        return std::memcmp(buf.data() + 1u, kIdleRoute.data(), kIdleRoute.size()) == 0;
    }
    uint64_t  len     = 0;
    uintptr_t dataPtr = 0;
    std::memcpy(&len, buf.data() + 8u, sizeof(len));
    std::memcpy(&dataPtr, buf.data() + 16u, sizeof(dataPtr));
    if (len != kIdleRoute.size()) return false;
    uintptr_t const dataAddr = mc::stripTag(dataPtr);
    if (!dataAddr) return false;
    std::array<char, kIdleRoute.size()> chars{};
    if (!readProcessMemory(dataAddr, chars.size(), chars.data())) return false;
    return std::memcmp(chars.data(), kIdleRoute.data(), kIdleRoute.size()) == 0;
}

[[nodiscard]] bool hasReadableValidVtable(void const* obj, AndroidGameAnchors const& a, uintptr_t& vptrOut) noexcept {
    vptrOut = 0;
    if (!isSanePtr(obj)) return false;
    uintptr_t vptr = 0;
    if (!readProcessMemory(mc::stripTag(obj), sizeof(vptr), &vptr)) return false;
    if (!isValidVtable(vptr, a)) return false;
    vptrOut = vptr;
    return true;
}

[[nodiscard]] uintptr_t
resolveInstanceVtableFnSafe(void const* obj, int slot, uintptr_t fallbackVa, AndroidGameAnchors const& a) noexcept {
    uintptr_t vptr = 0;
    if (!hasReadableValidVtable(obj, a, vptr)) return 0;
    if (slot >= 0) {
        uintptr_t const vptrAddr = mc::stripTag(vptr);
        size_t const    offset   = static_cast<size_t>(slot) * sizeof(uintptr_t);
        if (offset <= std::numeric_limits<uintptr_t>::max() - vptrAddr) {
            uintptr_t fn = 0;
            if (readProcessMemory(vptrAddr + offset, sizeof(fn), &fn) && isCodePtrInImage(fn, a)) {
                return mc::stripTag(fn);
            }
        }
    }
    return isCodePtrInImage(fallbackVa, a) ? mc::stripTag(fallbackVa) : 0;
}

class AndroidEcoModePort final : public exporting::IEcoModeOptionPort {
public:
    AndroidEcoModePort(void* ci, AndroidGameAnchors const& anchors) noexcept : mCi(ci), mAnchors(anchors) {}

    [[nodiscard]] exporting::EcoModeOptionState query() noexcept override {
        void* const options = resolveOptions();
        if (!options) return {};
        auto const getFn = reinterpret_cast<OptionsGetEcoModeFn>(
            resolveInstanceVtableFnSafe(options, mAnchors.optionsGetEcoModeSlot, mAnchors.optionsGetEcoModeVa, mAnchors)
        );
        if (!getFn) return {};
        return {.available = true, .enabled = getFn(options)};
    }

    [[nodiscard]] bool set(bool enabled) noexcept override {
        void* const options = resolveOptions();
        if (!options) return false;
        auto const setFn = reinterpret_cast<OptionsSetEcoModeFn>(
            resolveInstanceVtableFnSafe(options, mAnchors.optionsSetEcoModeSlot, mAnchors.optionsSetEcoModeVa, mAnchors)
        );
        if (!setFn) return false;
        setFn(options, enabled);
        return true;
    }

private:
    [[nodiscard]] void* resolveOptions() const noexcept {
        if (!isSanePtr(mCi) || !mAnchors.hasEcoModeAnchors()) return nullptr;
        auto const getOptionsFn = reinterpret_cast<CiPtrFn>(
            resolveInstanceVtableFnSafe(mCi, mAnchors.ciGetOptionsSlot, mAnchors.ciGetOptionsVa, mAnchors)
        );
        if (!getOptionsFn) return nullptr;
        void* const options     = getOptionsFn(mCi);
        uintptr_t   optionsVptr = 0;
        return hasReadableValidVtable(options, mAnchors, optionsVptr) ? options : nullptr;
    }

    void*                     mCi{nullptr};
    AndroidGameAnchors const& mAnchors;
};

} // namespace

bool AndroidGameRuntime::HookOwner::oreUiRouterPushRouteDetour(
    void*       router,
    void const* routeStr,
    uint8_t     mode
) {
    auto&            runtime = AndroidGameRuntime::instance();
    DetourDepthGuard guard(runtime.mActiveDetours);
    if (!runtime.isStopping() && gInterruptionPolicy.shouldSuppressIdleRoute(currentInterruptionContext())
        && isIdleRouteString(routeStr)) {
        return false;
    }
    auto const orig =
        reinterpret_cast<OreUiRouterPushRouteFn>(loadOrigPtr(runtime.mHookOwner->origOreUiRouterPushRoute));
    return orig ? orig(router, routeStr, mode) : false;
}

void AndroidGameRuntime::HookOwner::openPauseMenuDetour(void* unused, void* clientInstance) {
    auto&            runtime = AndroidGameRuntime::instance();
    DetourDepthGuard guard(runtime.mActiveDetours);
    if (!runtime.isStopping() && gInterruptionPolicy.shouldSuppressPauseMenu(currentInterruptionContext())) {
        return;
    }
    auto const orig = reinterpret_cast<OpenPauseMenuInvokeFn>(loadOrigPtr(runtime.mHookOwner->origOpenPauseMenu));
    if (orig) orig(unused, clientInstance);
}

int32_t AndroidGameRuntime::HookOwner::appPlatformGetFocusStateDetour(void* appPlatform) {
    auto&            runtime = AndroidGameRuntime::instance();
    DetourDepthGuard guard(runtime.mActiveDetours);
    if (!runtime.isStopping() && core::ui::InterruptionPolicy::shouldForceFocused(isExportActiveNow())
        && runtime.mDetourAnchors.appFocusStateFocusedVal >= 0) {
        return runtime.mDetourAnchors.appFocusStateFocusedVal;
    }
    auto const orig =
        reinterpret_cast<AppPlatformGetFocusStateFn>(loadOrigPtr(runtime.mHookOwner->origAppPlatformGetFocusState));
    return orig ? orig(appPlatform) : 0;
}

namespace {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
[[nodiscard]] bool writeRelroSlot(uintptr_t* slotAddr, uintptr_t value) noexcept {
    if (!slotAddr) return false;
    long const      rawPageSize = ::sysconf(_SC_PAGESIZE);
    size_t const    pageSize    = (rawPageSize > 0) ? static_cast<size_t>(rawPageSize) : size_t{4096};
    if ((pageSize & (pageSize - 1u)) != 0u) return false;
    uintptr_t const addr = mc::stripTag(slotAddr);
    if (addr < pageSize || addr % alignof(uintptr_t) != 0
        || addr > std::numeric_limits<uintptr_t>::max() - sizeof(uintptr_t)) {
        return false;
    }
    uintptr_t const pageMask  = ~(static_cast<uintptr_t>(pageSize) - 1u);
    uintptr_t const pageStart = addr & pageMask;
    uintptr_t const lastByte  = addr + sizeof(uintptr_t) - 1u;
    uintptr_t const pageEnd   = (lastByte & pageMask) + pageSize;
    if (pageEnd <= pageStart) return false;
    size_t const span = static_cast<size_t>(pageEnd - pageStart);
    auto* const  base = reinterpret_cast<void*>(pageStart);
    if (::mprotect(base, span, PROT_READ | PROT_WRITE) != 0) {
        return false;
    }
    __atomic_store_n(reinterpret_cast<uintptr_t*>(addr), value, __ATOMIC_RELEASE);
    return ::mprotect(base, span, PROT_READ) == 0;
}

[[nodiscard]] bool patchVtableSlot(
    uintptr_t* slotAddr,
    uintptr_t  expectedOrigVa,
    uintptr_t  replacementVa,
    uintptr_t& outOrigVa
) noexcept {
    if (!isSanePtr(slotAddr) || !expectedOrigVa || !replacementVa) return false;
    uintptr_t current = 0;
    if (!readProcessMemory(mc::stripTag(slotAddr), sizeof(current), &current)) {
        return false;
    }
    if (mc::stripTag(current) != mc::stripTag(expectedOrigVa)) return false;
    if (!writeRelroSlot(slotAddr, replacementVa)) return false;
    outOrigVa = current;
    return true;
}
#endif

struct OverlayActors {
    void* local{};
    void* subject{};
};
thread_local OverlayActors gOverlayActors{};
thread_local core::replay::PortalDistortionState gPortalWarp;

constexpr uint64_t fnv1a64(std::string_view text) {
    uint64_t hash = 14695981039346656037ULL;
    for (unsigned char c : text) hash = (hash ^ c) * 1099511628211ULL;
    return hash;
}

bool insidePortal(void* subject) {
    constexpr uint32_t insideBlockComponent = 0xc1c8fb69;
    constexpr size_t kInsideBlockStride = 0x18;
    constexpr auto portal = fnv1a64("minecraft:portal");
    constexpr auto endPortal = fnv1a64("minecraft:end_portal");
    uintptr_t block{}, type{};
    uint64_t hash{};
    auto const probe = probeEntityComponentBytes(
        [](uintptr_t addr, size_t size, void* out) { return readProcessMemory(mc::stripTag(addr), size, out); },
        mc::stripTag(subject), insideBlockComponent, kInsideBlockStride, 0, &block, sizeof(block)
    );
    return probe.stage == ProbeStage::ok && isSaneAddr(block)
        && readProcessMemory(mc::stripTag(block) + 0x68, sizeof(type), &type) && isSaneAddr(type)
        && readProcessMemory(mc::stripTag(type) + 0xc8, sizeof(hash), &hash) && (hash == portal || hash == endPortal);
}

std::optional<bool> probeActorFlagOnFire(void* subject) {
    static_assert(core::protocol::kActorFlagOnFire < 64);
    if (!isSanePtr(subject)) return std::nullopt;
    using FlagWords = std::array<uint64_t, 3>; // ActorDataFlagComponent's 130/131-bit bitset
    uint64_t   lowFlags{};
    auto const probe = probeEntityComponentBytes(
        [](uintptr_t addr, size_t size, void* out) { return readProcessMemory(mc::stripTag(addr), size, out); },
        mc::stripTag(subject), fnv1a32("ActorDataFlagComponent"), sizeof(FlagWords), 0, &lowFlags, sizeof(lowFlags)
    );
    if (probe.stage != ProbeStage::ok) return std::nullopt;
    return (lowFlags & (std::uint64_t{1} << core::protocol::kActorFlagOnFire)) != 0;
}

uintptr_t overlayVirtual(void* object, int32_t slot, AndroidGameAnchors const& a) {
    uintptr_t table{}, fn{};
    if (slot < 0 || !isSanePtr(object) || !readProcessMemory(mc::stripTag(object), sizeof(table), &table)
        || !isValidVtable(table, a)
        || !readProcessMemory(mc::stripTag(table) + sizeof(fn) * static_cast<size_t>(slot), sizeof(fn), &fn)
        || !isCodePtrInImage(fn, a)) return 0;
    return mc::stripTag(fn);
}

char const* drawSleepVignette(void* ui, void* client, AndroidGameAnchors const& a, float alpha, float* outW, float* outH) {
    if (a.uiRenderContextFillRectSlot < 0 || a.clientGuiScaleSizeSlot < 0 || a.screenMetricsOff < 0
        || a.screenMetricsSizeOff < 0) return "anchors-missing";
    // AAPCS64 indirect result (x8): lifetime token followed by the borrowed GUI pointer.
    struct GuiRef {
        AndroidGameRuntime::RawSharedPtr token;
        uintptr_t gui{};
        ~GuiRef() { releaseMcSharedPtr(token); }
    };
    static_assert(offsetof(GuiRef, gui) == 0x10);
    auto getGui = reinterpret_cast<GuiRef (*)(void*)>(overlayVirtual(client, a.clientGuiScaleSizeSlot, a));
    if (!getGui) return "gui-fn-missing";
    auto const ref = getGui(client);
    uint8_t alive{};
    if (!isSanePtr(ref.token.ptr)) return "token-invalid";
    if (!readProcessMemory(mc::stripTag(ref.token.ptr), sizeof(alive), &alive) || !(alive & 1u)) return "token-dead";
    if (!isSaneAddr(ref.gui)) return "gui-invalid";
    struct Size { float w, h; } size{};
    if (!readProcessMemory(mc::stripTag(ref.gui) + a.screenMetricsOff + a.screenMetricsSizeOff, sizeof(size), &size)
        || !std::isfinite(size.w) || !std::isfinite(size.h) || size.w <= 0.f || size.h <= 0.f) return "bad-size";
    if (outW) *outW = size.w;
    if (outH) *outH = size.h;
    struct Rect { float left, right, top, bottom; };
    struct Color { float r, g, b, a; };
    using FillRect = void (*)(void*, Rect const&, Color const&, float);
    auto fill = reinterpret_cast<FillRect>(overlayVirtual(ui, a.uiRenderContextFillRectSlot, a));
    if (!fill) return "fill-missing";
    fill(ui, {0.f, size.w, 0.f, size.h}, {16.f / 255.f, 16.f / 255.f, 32.f / 255.f, 1.f}, alpha);
    return "ok";
}

struct ScopedOverlayActors {
    OverlayActors previous;

    ScopedOverlayActors(void* local, void* subject)
    : previous(std::exchange(gOverlayActors, OverlayActors{local, subject})) {}
    ~ScopedOverlayActors() { gOverlayActors = previous; }
};

struct ScopedPortalTimes {
    void*    local;
    int      current;
    int      previous;
    uint32_t savedCurrent{};
    uint32_t savedPrevious{};

    ScopedPortalTimes(void* player, AndroidGameAnchors const& a, float portal)
    : local(player), current(a.playerPortalEffectTimeOff), previous(a.playerOPortalEffectTimeOff) {
        if (current < 0 || previous < 0) return;
        savedCurrent  = readField<uint32_t>(local, current);
        savedPrevious = readField<uint32_t>(local, previous);
        writeField(local, current, portal);
        writeField(local, previous, portal);
    }

    ~ScopedPortalTimes() {
        if (current < 0 || previous < 0) return;
        writeField(local, current, savedCurrent);
        writeField(local, previous, savedPrevious);
    }
};

struct NoClipLayout {
    bool     valid       = false;
    uint32_t compSize    = 0;
    uint32_t layerBase   = 0;
    uint32_t layerStride = 0;
    uint32_t layerCount  = 0;
    uint32_t abilityOff  = 0;
    uint32_t typeOff     = 0;
    uint32_t boolOff     = 0;
    uint32_t unsetType   = 0;
};

constexpr uint32_t kAbilitiesComponentHash = fnv1a32("AbilitiesComponent");
static_assert(kAbilitiesComponentHash == 0x68b75d48u);
constexpr uint32_t kExpectedNoClipLayers = 6u;
constexpr uint32_t kMaxAbilitiesCompSize = 0x1000u;

struct MovkImm {
    uint8_t  rd    = 0;
    uint16_t imm16 = 0;
};

[[nodiscard]] constexpr std::optional<MovkImm> decMovkWLsl16(uint32_t w) noexcept {
    if ((w & 0xFFE00000u) == 0x72A00000u) {
        return MovkImm{static_cast<uint8_t>(w & 0x1Fu), static_cast<uint16_t>((w >> 5) & 0xFFFFu)};
    }
    return std::nullopt;
}

struct MaddOp {
    uint8_t rd = 0;
    uint8_t rn = 0;
    uint8_t rm = 0;
    uint8_t ra = 0;
};

// Matches `umaddl xD, wN, wM, xA` (0x9BA00000) and `madd xD, xN, xM, xA` (0x9B000000).
[[nodiscard]] constexpr std::optional<MaddOp> decUmaddlOrMaddX(uint32_t w) noexcept {
    uint32_t const masked = w & 0xFFE08000u;
    if (masked == 0x9BA00000u || masked == 0x9B000000u) {
        return MaddOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<uint8_t>((w >> 16) & 0x1Fu),
            static_cast<uint8_t>((w >> 10) & 0x1Fu),
        };
    }
    return std::nullopt;
}

// Extracts (rn, imm12) from unshifted `cmp wN, #imm12` (`subs wzr, wN, #imm12`).
[[nodiscard]] constexpr std::optional<std::pair<uint8_t, uint16_t>> decCmpWAnyImm(uint32_t w) noexcept {
    if ((w & 0xFFC0001Fu) == 0x7100001Fu) {
        return std::pair{static_cast<uint8_t>((w >> 5) & 0x1Fu), static_cast<uint16_t>((w >> 10) & 0xFFFu)};
    }
    return std::nullopt;
}

struct AddRegOp {
    uint8_t rd   = 0;
    uint8_t rn   = 0;
    uint8_t rm   = 0;
    bool    uxtw = false;
};

// Matches unshifted `add xD, xN, xM` (0x8B000000) and `add xD, xN, wM, uxtw` (0x8B204000).
[[nodiscard]] constexpr std::optional<AddRegOp> decAddXReg(uint32_t w) noexcept {
    uint32_t const masked = w & 0xFFE0FC00u;
    if (masked == 0x8B000000u || masked == 0x8B204000u) {
        return AddRegOp{
            static_cast<uint8_t>(w & 0x1Fu),
            static_cast<uint8_t>((w >> 5) & 0x1Fu),
            static_cast<uint8_t>((w >> 16) & 0x1Fu),
            masked == 0x8B204000u,
        };
    }
    return std::nullopt;
}

[[nodiscard]] constexpr std::optional<uintptr_t> decBCond(uint32_t w, uintptr_t pc) noexcept {
    if ((w & 0xFF000010u) == 0x54000000u) {
        int64_t const disp = anchors_detail::signExt((w >> 5) & 0x7FFFFu, 19) * 4;
        return static_cast<uintptr_t>(static_cast<int64_t>(pc) + disp);
    }
    return std::nullopt;
}

[[nodiscard]] constexpr bool insnWritesRd(uint32_t w) noexcept {
    uint32_t const top = w & 0xFC000000u;
    if (top == 0x14000000u || top == 0x94000000u) return false; // B / BL
    if ((w & 0xFF000010u) == 0x54000000u) return false;         // B.cond
    if ((w & 0x7E000000u) == 0x34000000u) return false;         // CBZ/CBNZ
    if ((w & 0x7E000000u) == 0x36000000u) return false;         // TBZ/TBNZ
    if ((w & 0xBFC00000u) == 0xB9000000u) return false;         // STR W/X
    if ((w & 0xBFC00000u) == 0x39000000u) return false;         // STRB/STRH
    if ((w & 0x7FC00000u) == 0x29000000u) return false;         // STP W/X
    if ((w & 0x3F80001Fu) == 0x3100001Fu) return false;         // CMP/CMN imm
    if ((w & 0x7FE0001Fu) == 0x6B00001Fu) return false;         // CMP/CMN reg
    return true;
}

struct WConstTracker {
    uint32_t values[32]{};
    uint32_t validMask = 0;

    void set(uint8_t rd, uint32_t val) noexcept {
        if (rd >= 31u) return;
        values[rd] = val;
        validMask |= (uint32_t{1} << rd);
    }
    void setMovkHi16(uint8_t rd, uint16_t imm16) noexcept {
        if (rd >= 31u || (validMask & (uint32_t{1} << rd)) == 0) return;
        values[rd] = (values[rd] & 0xFFFFu) | (static_cast<uint32_t>(imm16) << 16);
    }
    void clear(uint8_t rd) noexcept {
        if (rd < 31u) validMask &= ~(uint32_t{1} << rd);
    }
    [[nodiscard]] std::optional<uint32_t> get(uint8_t reg) const noexcept {
        if (reg >= 31u || (validMask & (uint32_t{1} << reg)) == 0) return std::nullopt;
        return values[reg];
    }
    void step(uint32_t w) noexcept {
        if (auto const mz = anchors_detail::decMovzW(w)) {
            set(mz->rd, mz->imm16);
            return;
        }
        if (auto const mk = decMovkWLsl16(w)) {
            setMovkHi16(mk->rd, mk->imm16);
            return;
        }
        if (auto const mv = anchors_detail::decMovWReg(w)) {
            if (auto const v = get(mv->src)) set(mv->dst, *v);
            else clear(mv->dst);
            return;
        }
        if ((w & 0xFC000000u) == 0x94000000u || (w & 0xFFFFFC1Fu) == 0xD63F0000u) {
            validMask &= ~uint32_t{0x3FFFFu}; // BL / BLR clobbers caller-saved x0..x17
            return;
        }
        if (auto const ldp = anchors_detail::decLdpXSigned(w)) {
            clear(ldp->rt1);
            clear(ldp->rt2);
            return;
        }
        if (auto const ldp = anchors_detail::decLdpWSigned(w)) {
            clear(ldp->rt1);
            clear(ldp->rt2);
            return;
        }
        if (insnWritesRd(w)) clear(static_cast<uint8_t>(w & 0x1Fu));
    }
};

struct BaseRegTracker {
    int64_t  offsets[32]{};
    uint32_t validMask = 0;

    void set(uint8_t rd, int64_t off) noexcept {
        if (rd >= 31u) return;
        offsets[rd] = off;
        validMask |= (uint32_t{1} << rd);
    }
    void clear(uint8_t rd) noexcept {
        if (rd < 31u) validMask &= ~(uint32_t{1} << rd);
    }
    [[nodiscard]] std::optional<int64_t> get(uint8_t reg) const noexcept {
        if (reg >= 31u || (validMask & (uint32_t{1} << reg)) == 0) return std::nullopt;
        return offsets[reg];
    }
};

[[nodiscard]] bool readCodeWords(
    uintptr_t                 startVa,
    size_t                    maxInsns,
    AndroidGameAnchors const& a,
    std::vector<uint32_t>&    out
) {
    out.clear();
    uintptr_t const clean = mc::stripTag(startVa);
    if (!isCodePtrInImage(clean, a) || (clean & 3u) != 0u || maxInsns == 0) return false;
    size_t availInsns = maxInsns;
    if (a.textEnd > a.textStart) {
        uintptr_t const textEnd = mc::stripTag(a.textEnd);
        if (clean >= textEnd) return false;
        availInsns = std::min(availInsns, static_cast<size_t>((textEnd - clean) / sizeof(uint32_t)));
    }
    if (availInsns == 0) return false;
    out.resize(availInsns);
    if (readProcessMemory(clean, availInsns * sizeof(uint32_t), out.data())) return true;
    size_t const pageBytes = 0x1000u - static_cast<size_t>(clean & 0xFFFu);
    size_t const pageInsns = std::min(availInsns, pageBytes / sizeof(uint32_t));
    if (pageInsns > 0) {
        out.resize(pageInsns);
        if (readProcessMemory(clean, pageInsns * sizeof(uint32_t), out.data())) return true;
    }
    out.clear();
    return false;
}

[[nodiscard]] uintptr_t followBranchVeneer(uintptr_t va, AndroidGameAnchors const& a) noexcept {
    uintptr_t cur = mc::stripTag(va);
    for (int hop = 0; hop < 2; ++hop) {
        if (!isCodePtrInImage(cur, a) || (cur & 3u) != 0u) return 0;
        uint32_t insn = 0;
        if (!readProcessMemory(cur, sizeof(insn), &insn)) return 0;
        auto const br = anchors_detail::decBBl(insn, cur);
        if (br && !br->isBl && isCodePtrInImage(br->target, a)) {
            cur = mc::stripTag(br->target);
            continue;
        }
        return cur;
    }
    return cur;
}

[[nodiscard]] NoClipLayout extractLayerLayout(
    std::vector<uint32_t> const& insns,
    size_t                       startIdx,
    uint8_t                      baseReg,
    uint32_t                     abilityOff,
    uint32_t                     compSize,
    size_t                       maxSpan
) {
    struct TypeProbe {
        int64_t  off = 0;
        uint16_t imm = 0;
    };
    struct LayerScanState {
        BaseRegTracker bases{};
        WConstTracker  consts{};

        [[nodiscard]] bool operator==(LayerScanState const& o) const noexcept {
            if (bases.validMask != o.bases.validMask || consts.validMask != o.consts.validMask) return false;
            for (uint8_t r = 0; r < 31u; ++r) {
                uint32_t const bit = uint32_t{1} << r;
                if ((bases.validMask & bit) != 0 && bases.offsets[r] != o.bases.offsets[r]) return false;
                if ((consts.validMask & bit) != 0 && consts.values[r] != o.consts.values[r]) return false;
            }
            return true;
        }
    };
    struct SeenState {
        size_t         idx = 0;
        LayerScanState state{};
    };
    struct TargetState {
        size_t         idx     = 0;
        LayerScanState state{};
        bool           visited = false;
    };

    if (startIdx >= insns.size() || compSize == 0 || abilityOff >= compSize) return {};
    size_t const endIdx   = std::min(insns.size(), startIdx + maxSpan);
    size_t const maxSteps = std::min<size_t>(maxSpan * 3u, 384u);

    LayerScanState           state;
    state.bases.set(baseReg, 0);
    std::vector<TypeProbe>   typeProbes;
    std::vector<int64_t>     allLoads;
    std::vector<TargetState> targets;
    std::vector<SeenState>   seenStates;
    seenStates.reserve(maxSteps);

    auto const alreadySeen = [&](size_t tgtIdx, LayerScanState const& st) noexcept -> bool {
        for (auto const& s : seenStates) {
            if (s.idx == tgtIdx && s.state == st) return true;
        }
        return false;
    };
    auto const recordTarget = [&](size_t tgtIdx, LayerScanState const& st) {
        if (tgtIdx <= startIdx || tgtIdx >= endIdx || alreadySeen(tgtIdx, st)) return;
        for (auto const& t : targets) {
            if (t.idx == tgtIdx && t.state == st) return;
        }
        if (targets.size() < 32u) targets.push_back(TargetState{tgtIdx, st, false});
    };
    auto const nextUnvisitedTarget = [&](size_t& outIdx, LayerScanState& outState) -> bool {
        size_t best = targets.size();
        for (size_t t = 0; t < targets.size(); ++t) {
            if (targets[t].visited) continue;
            if (alreadySeen(targets[t].idx, targets[t].state)) {
                targets[t].visited = true;
                continue;
            }
            if (best == targets.size() || targets[t].idx < targets[best].idx) best = t;
        }
        if (best == targets.size()) return false;
        targets[best].visited = true;
        outIdx                = targets[best].idx;
        outState              = targets[best].state;
        return true;
    };
    auto const addUniqueLoad = [&](int64_t off) {
        if (off < 0 || static_cast<uint64_t>(off) >= compSize) return;
        if (std::find(allLoads.begin(), allLoads.end(), off) == allLoads.end()) allLoads.push_back(off);
    };
    auto const addUniqueProbe = [&](int64_t off, uint16_t imm) {
        if (off < 0 || static_cast<uint64_t>(off) >= compSize) return;
        for (auto const& p : typeProbes) {
            if (p.off == off && p.imm == imm) return;
        }
        typeProbes.push_back(TypeProbe{off, imm});
    };

    size_t idx = startIdx;
    for (size_t steps = 0; steps < maxSteps && idx < endIdx; ++steps) {
        if (alreadySeen(idx, state)) {
            if (!nextUnvisitedTarget(idx, state)) break;
            continue;
        }
        seenStates.push_back(SeenState{idx, state});
        uint32_t const w        = insns[idx];
        uintptr_t const pc      = static_cast<uintptr_t>(idx) * sizeof(uint32_t);

        if (auto const br = anchors_detail::decBBl(w, pc)) {
            if (br->isBl) {
                if (!nextUnvisitedTarget(idx, state)) break;
                continue;
            }
            size_t const tgtIdx = static_cast<size_t>(br->target / sizeof(uint32_t));
            if (tgtIdx > idx && tgtIdx < endIdx) recordTarget(tgtIdx, state);
            if (!nextUnvisitedTarget(idx, state)) break;
            continue;
        }
        if (auto const rb = anchors_detail::decBrBlr(w); rb || w == anchors_detail::kInsnRet) {
            if (!nextUnvisitedTarget(idx, state)) break;
            continue;
        }
        if (auto const bc = decBCond(w, pc)) {
            size_t const tgtIdx = static_cast<size_t>(*bc / sizeof(uint32_t));
            if (tgtIdx > idx && tgtIdx < endIdx) recordTarget(tgtIdx, state);
            ++idx;
            continue;
        }
        if (auto const mv = anchors_detail::decMovXReg(w)) {
            if (auto const off = state.bases.get(mv->src)) state.bases.set(mv->dst, *off);
            else state.bases.clear(mv->dst);
            if (auto const c = state.consts.get(mv->src)) state.consts.set(mv->dst, *c);
            else state.consts.clear(mv->dst);
            ++idx;
            continue;
        }
        if (auto const ad = anchors_detail::decAddXUimm(w)) {
            if (auto const off = state.bases.get(ad->rn)) state.bases.set(ad->rd, *off + ad->imm);
            else state.bases.clear(ad->rd);
            state.consts.clear(ad->rd);
            ++idx;
            continue;
        }
        if (auto const ar = decAddXReg(w)) {
            if (auto const off = state.bases.get(ar->rn); off && state.consts.get(ar->rm)) {
                state.bases.set(ar->rd, *off + static_cast<int64_t>(*state.consts.get(ar->rm)));
            } else if (!ar->uxtw) {
                if (auto const off2 = state.bases.get(ar->rm); off2 && state.consts.get(ar->rn)) {
                    state.bases.set(ar->rd, *off2 + static_cast<int64_t>(*state.consts.get(ar->rn)));
                } else {
                    state.bases.clear(ar->rd);
                }
            } else {
                state.bases.clear(ar->rd);
            }
            state.consts.clear(ar->rd);
            ++idx;
            continue;
        }
        if (auto const ld = anchors_detail::decLdrbUimm(w)) {
            if (auto const baseOff = state.bases.get(ld->rn)) {
                int64_t const totalOff = *baseOff + ld->off;
                addUniqueLoad(totalOff);
                size_t const lookEnd = std::min(endIdx, idx + 5u);
                for (size_t k = idx + 1u; k < lookEnd; ++k) {
                    uint32_t const nw = insns[k];
                    if (nw == anchors_detail::kInsnRet || anchors_detail::decBrBlr(nw)) break;
                    if (auto const nbr = anchors_detail::decBBl(nw, static_cast<uintptr_t>(k) * 4u);
                        nbr && nbr->isBl) {
                        break;
                    }
                    if (auto const cmp = decCmpWAnyImm(nw); cmp && cmp->first == ld->rt) {
                        addUniqueProbe(totalOff, cmp->second);
                        break;
                    }
                    if (insnWritesRd(nw) && (nw & 0x1Fu) == ld->rt) break;
                }
            }
            state.bases.clear(ld->rt);
            state.consts.clear(ld->rt);
            ++idx;
            continue;
        }
        state.consts.step(w);
        if (auto const ldp = anchors_detail::decLdpXSigned(w)) {
            state.bases.clear(ldp->rt1);
            state.bases.clear(ldp->rt2);
        } else if (auto const ldp = anchors_detail::decLdpWSigned(w)) {
            state.bases.clear(ldp->rt1);
            state.bases.clear(ldp->rt2);
        } else if (insnWritesRd(w)) {
            state.bases.clear(static_cast<uint8_t>(w & 0x1Fu));
        }
        if (state.bases.validMask == 0) {
            if (!nextUnvisitedTarget(idx, state)) break;
            continue;
        }
        ++idx;
    }

    // Group layer type checks by unsetType immediate and require a unique group of exactly 6 layers.
    std::vector<uint16_t> imms;
    for (auto const& p : typeProbes) {
        if (std::find(imms.begin(), imms.end(), p.imm) == imms.end()) imms.push_back(p.imm);
    }
    NoClipLayout result{};
    for (uint16_t const imm : imms) {
        std::vector<int64_t> offs;
        for (auto const& p : typeProbes) {
            if (p.imm == imm) offs.push_back(p.off);
        }
        if (offs.size() != kExpectedNoClipLayers) continue;
        std::sort(offs.begin(), offs.end());
        int64_t const stride = offs[1] - offs[0];
        if (stride <= 0 || stride > 0x400) continue;
        bool arithmetic = true;
        for (size_t i = 2; i < offs.size(); ++i) {
            if (offs[i] - offs[i - 1] != stride) {
                arithmetic = false;
                break;
            }
        }
        if (!arithmetic) continue;

        int64_t foundBoolRel = -1;
        bool    ambiguous    = false;
        for (int64_t cand = 1; cand < stride; ++cand) {
            bool allPresent = true;
            for (int64_t const baseOff : offs) {
                if (std::find(allLoads.begin(), allLoads.end(), baseOff + cand) == allLoads.end()) {
                    allPresent = false;
                    break;
                }
            }
            if (allPresent) {
                if (foundBoolRel >= 0) {
                    ambiguous = true;
                    break;
                }
                foundBoolRel = cand;
            }
        }
        if (ambiguous || foundBoolRel < 0) continue;

        uint64_t const layerBase   = static_cast<uint64_t>(offs.front());
        uint64_t const layerStride = static_cast<uint64_t>(stride);
        uint64_t const boolOff     = static_cast<uint64_t>(foundBoolRel);
        uint64_t const maxLayer    = uint64_t{kExpectedNoClipLayers - 1u};
        if (uint64_t{abilityOff} + layerBase + maxLayer * layerStride + boolOff >= compSize) continue;
        if (result.valid) return {}; // ambiguous across multiple unset immediates

        result = NoClipLayout{
            .valid       = true,
            .compSize    = compSize,
            .layerBase   = static_cast<uint32_t>(layerBase),
            .layerStride = static_cast<uint32_t>(layerStride),
            .layerCount  = kExpectedNoClipLayers,
            .abilityOff  = abilityOff,
            .typeOff     = 0u,
            .boolOff     = static_cast<uint32_t>(boolOff),
            .unsetType   = imm,
        };
    }
    return result;
}

[[nodiscard]] uint32_t decodeAbilitiesCompSize(uintptr_t tryGetVa, AndroidGameAnchors const& a) {
    std::vector<uint32_t> insns;
    if (!readCodeWords(tryGetVa, 128u, a, insns)) return 0;
    WConstTracker wRegs;
    bool          sawHash  = false;
    uint32_t      compSize = 0;
    for (uint32_t const w : insns) {
        if (w == anchors_detail::kInsnRet) break;
        if (auto const m = decUmaddlOrMaddX(w)) {
            auto const checkReg = [&](uint8_t reg) {
                auto const val = wRegs.get(reg);
                if (!val || *val < 0x100u || *val > kMaxAbilitiesCompSize || (*val % 8u) != 0u) return true;
                if (compSize != 0 && compSize != *val) return false;
                compSize = *val;
                return true;
            };
            if (!checkReg(m->rn) || !checkReg(m->rm)) return 0;
        }
        wRegs.step(w);
        if (auto const mz = anchors_detail::decMovzW(w)) {
            if (wRegs.get(mz->rd) == kAbilitiesComponentHash) sawHash = true;
        } else if (auto const mk = decMovkWLsl16(w)) {
            if (wRegs.get(mk->rd) == kAbilitiesComponentHash) sawHash = true;
        }
    }
    return (sawHash && compSize != 0) ? compSize : 0;
}

[[nodiscard]] NoClipLayout decodeLayeredAbilitiesGetBool(
    uintptr_t                 getBoolVa,
    uint32_t                  abilityIdx,
    uint32_t                  compSize,
    AndroidGameAnchors const& a
) {
    std::vector<uint32_t> insns;
    if (!readCodeWords(getBoolVa, 128u, a, insns)) return {};

    WConstTracker wRegs;
    uint32_t      x0Mask         = uint32_t{1} << 0;
    uint32_t      w1Mask         = uint32_t{1} << 1;
    bool          sawBoundsCheck = false;

    for (size_t i = 0; i < insns.size(); ++i) {
        uint32_t const w = insns[i];
        if (w == anchors_detail::kInsnRet) break;
        if (auto const cmp = decCmpWAnyImm(w)) {
            if ((w1Mask & (uint32_t{1} << cmp->first)) != 0 && cmp->second > abilityIdx && cmp->second <= 64u) {
                sawBoundsCheck = true;
            }
        } else if (auto const m = decUmaddlOrMaddX(w); m && sawBoundsCheck) {
            if (m->ra < 31u && (x0Mask & (uint32_t{1} << m->ra)) != 0) {
                uint32_t elemSize = 0;
                if ((w1Mask & (uint32_t{1} << m->rn)) != 0) {
                    if (auto const v = wRegs.get(m->rm)) elemSize = *v;
                } else if ((w1Mask & (uint32_t{1} << m->rm)) != 0) {
                    if (auto const v = wRegs.get(m->rn)) elemSize = *v;
                }
                if (elemSize >= 4u && elemSize <= 64u
                    && static_cast<uint64_t>(abilityIdx) * elemSize < compSize) {
                    uint32_t const abilityOff = abilityIdx * elemSize;
                    auto const     layout     = extractLayerLayout(insns, i + 1u, m->rd, abilityOff, compSize, 120u);
                    if (layout.valid) return layout;
                }
            }
        }

        if (auto const mv = anchors_detail::decMovXReg(w)) {
            if (mv->dst < 31u) {
                uint32_t const bit = uint32_t{1} << mv->dst;
                if (mv->src < 31u && (x0Mask & (uint32_t{1} << mv->src)) != 0) x0Mask |= bit;
                else x0Mask &= ~bit;
                if (mv->src < 31u && (w1Mask & (uint32_t{1} << mv->src)) != 0) w1Mask |= bit;
                else w1Mask &= ~bit;
            }
        } else if (auto const mv = anchors_detail::decMovWReg(w)) {
            if (mv->dst < 31u) {
                uint32_t const bit = uint32_t{1} << mv->dst;
                x0Mask &= ~bit;
                if (mv->src < 31u && (w1Mask & (uint32_t{1} << mv->src)) != 0) w1Mask |= bit;
                else w1Mask &= ~bit;
            }
        } else if ((w & 0xFFFFFC00u) == 0xD3407C00u || (w & 0xFFFFFC00u) == 0x93407C00u
                   || (w & 0xFFFFFC00u) == 0x12001C00u || (w & 0xFFFFFC00u) == 0x92401C00u) {
            // Preserve tracked abilityIdx through ubfx/sbfx 32-bit or `and wD/xD, wN/xN, #0xff`.
            uint8_t const rd  = static_cast<uint8_t>(w & 0x1Fu);
            uint8_t const rn  = static_cast<uint8_t>((w >> 5) & 0x1Fu);
            if (rd < 31u) {
                uint32_t const bit = uint32_t{1} << rd;
                x0Mask &= ~bit;
                if (rn < 31u && (w1Mask & (uint32_t{1} << rn)) != 0) w1Mask |= bit;
                else w1Mask &= ~bit;
            }
        } else if (insnWritesRd(w)) {
            uint8_t const rd = static_cast<uint8_t>(w & 0x1Fu);
            if (rd < 31u) {
                uint32_t const bit = uint32_t{1} << rd;
                x0Mask &= ~bit;
                w1Mask &= ~bit;
            }
        }
        wRegs.step(w);
    }
    return {};
}

[[nodiscard]] NoClipLayout decodeNoClipLayout(uintptr_t overlayVa, AndroidGameAnchors const& a) {
    std::vector<uint32_t> insns;
    if (!readCodeWords(overlayVa, 1536u, a, insns)) return {};
    uintptr_t const base = mc::stripTag(overlayVa);

    // 1) 1.26.45.1-1.26.66.1 outlined form:
    //    bl tryGetComponent<AbilitiesComponent>; [cbz x0, ...]; mov w1, #NoClip; bl LayeredAbilities::getBool
    for (size_t i = 0; i < insns.size(); ++i) {
        auto const call = anchors_detail::decBBl(insns[i], base + i * sizeof(uint32_t));
        if (!call || !call->isBl) continue;
        uintptr_t const tryGetVa = followBranchVeneer(call->target, a);
        uint32_t const  compSize = tryGetVa ? decodeAbilitiesCompSize(tryGetVa, a) : 0u;
        if (!compSize) continue;

        size_t const               winEnd = std::min(insns.size(), i + 8u);
        std::optional<uint32_t>    abilityIdx;
        for (size_t j = i + 1u; j < winEnd; ++j) {
            uint32_t const w = insns[j];
            if (auto const mz = anchors_detail::decMovzW(w); mz && mz->rd == 1u) {
                abilityIdx = mz->imm16;
                continue;
            }
            if (auto const rb = anchors_detail::decBrBlr(w); rb && rb->isBlr) break;
            auto const call2 = anchors_detail::decBBl(w, base + j * sizeof(uint32_t));
            if (!call2 || !call2->isBl) continue;
            if (!abilityIdx) break;
            uintptr_t const getBoolVa = followBranchVeneer(call2->target, a);
            if (!getBoolVa) break;
            auto const layout = decodeLayeredAbilitiesGetBool(getBoolVa, *abilityIdx, compSize, a);
            if (layout.valid) return layout;
            break;
        }
    }

    // 2) 1.26.10.4-1.26.30.5 inlined form:
    //    0x68b75d48 -> umaddl xC, wI, #0x5b8, xG -> add xB, xC, #abilityOff -> 6x ldrb/cmp/ldrb
    WConstTracker wRegs;
    for (size_t i = 0; i < insns.size(); ++i) {
        uint32_t const w = insns[i];
        wRegs.step(w);
        bool matchedHash = false;
        if (auto const mz = anchors_detail::decMovzW(w)) {
            matchedHash = (wRegs.get(mz->rd) == kAbilitiesComponentHash);
        } else if (auto const mk = decMovkWLsl16(w)) {
            matchedHash = (wRegs.get(mk->rd) == kAbilitiesComponentHash);
        }
        if (!matchedHash) continue;

        WConstTracker innerRegs = wRegs;
        size_t const  maddEnd   = std::min(insns.size(), i + 96u);
        for (size_t j = i + 1u; j < maddEnd; ++j) {
            uint32_t const jw = insns[j];
            if (auto const m = decUmaddlOrMaddX(jw)) {
                uint32_t compSize = 0;
                if (auto const v = innerRegs.get(m->rn); v && *v >= 0x100u && *v <= kMaxAbilitiesCompSize && (*v % 8u) == 0u) {
                    compSize = *v;
                } else if (auto const v2 = innerRegs.get(m->rm);
                           v2 && *v2 >= 0x100u && *v2 <= kMaxAbilitiesCompSize && (*v2 % 8u) == 0u) {
                    compSize = *v2;
                }
                if (compSize != 0) {
                    BaseRegTracker compBases;
                    compBases.set(m->rd, 0);
                    size_t const addEnd = std::min(insns.size(), j + 32u);
                    for (size_t k = j + 1u; k < addEnd; ++k) {
                        uint32_t const kw = insns[k];
                        if (auto const ad = anchors_detail::decAddXUimm(kw)) {
                            if (auto const cOff = compBases.get(ad->rn)) {
                                int64_t const abilityOff = *cOff + ad->imm;
                                if (abilityOff > 0 && static_cast<uint64_t>(abilityOff) < compSize) {
                                    auto const layout = extractLayerLayout(
                                        insns,
                                        k + 1u,
                                        ad->rd,
                                        static_cast<uint32_t>(abilityOff),
                                        compSize,
                                        128u
                                    );
                                    if (layout.valid) return layout;
                                }
                                compBases.set(ad->rd, abilityOff);
                                continue;
                            }
                            compBases.clear(ad->rd);
                            continue;
                        }
                        if (auto const mv = anchors_detail::decMovXReg(kw)) {
                            if (auto const cOff = compBases.get(mv->src)) compBases.set(mv->dst, *cOff);
                            else compBases.clear(mv->dst);
                            continue;
                        }
                        if (auto const br = anchors_detail::decBBl(kw, base + k * sizeof(uint32_t)); br && br->isBl) break;
                        if (auto const rb = anchors_detail::decBrBlr(kw); rb && rb->isBlr) break;
                        if (auto const ldp = anchors_detail::decLdpXSigned(kw)) {
                            compBases.clear(ldp->rt1);
                            compBases.clear(ldp->rt2);
                        } else if (auto const ldp = anchors_detail::decLdpWSigned(kw)) {
                            compBases.clear(ldp->rt1);
                            compBases.clear(ldp->rt2);
                        } else if (insnWritesRd(kw)) {
                            compBases.clear(static_cast<uint8_t>(kw & 0x1Fu));
                        }
                    }
                }
            }
            innerRegs.step(jw);
        }
    }
    return {};
}

[[nodiscard]] NoClipLayout getOrResolveNoClipLayout(uintptr_t overlayVa, AndroidGameAnchors const& a) {
    struct Cache {
        std::mutex   mutex;
        uintptr_t    overlayVa = 0;
        NoClipLayout layout{};
    };
    static Cache& cache = *new Cache;

    uintptr_t const cleanVa = mc::stripTag(overlayVa);
    if (!cleanVa) return {};

    std::lock_guard lock(cache.mutex);
    if (cache.overlayVa == cleanVa) return cache.layout;

    NoClipLayout const layout = decodeNoClipLayout(cleanVa, a);
    cache.overlayVa           = cleanVa;
    cache.layout              = layout;
    if (layout.valid) {
        playback::log::debug(
            game::activeContext(),
            "AndroidGameRuntime: NoClip layout validated (compSize=0x{:x}, layerBase=0x{:x}, stride=0x{:x}, layers={}, abilityOff=0x{:x}, boolOff=0x{:x}, unset={})",
            layout.compSize,
            layout.layerBase,
            layout.layerStride,
            layout.layerCount,
            layout.abilityOff,
            layout.boolOff,
            layout.unsetType
        );
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: failed to validate NoClip layout from ItemInHandRenderer::overlayRender; suffocation suppression disabled"
        );
    }
    return layout;
}

[[nodiscard]] uintptr_t probeAbilitiesComponent(void* actor, uint32_t compSize, uint8_t* outBytes) noexcept {
    if (!isSanePtr(actor) || compSize == 0 || compSize > kMaxAbilitiesCompSize) return 0;
    uint8_t   dummy{};
    void*     dst      = outBytes ? static_cast<void*>(outBytes) : static_cast<void*>(&dummy);
    size_t    readSize = outBytes ? static_cast<size_t>(compSize) : size_t{1};
    uintptr_t captured = 0;
    auto const reader  = [&](uintptr_t address, size_t size, void* out) noexcept {
        if (!readProcessMemory(address, size, out)) return false;
        if (out == dst && size == readSize) captured = mc::stripTag(address);
        return true;
    };
    auto const probe = probeEntityComponentBytes(
        reader, mc::stripTag(actor), kAbilitiesComponentHash, compSize, 0, dst, readSize
    );
    return (probe.stage == ProbeStage::ok && isSaneAddr(captured)) ? captured : 0;
}

struct ScopedObserverNoClip {
    struct SavedByte {
        uint8_t layerIdx = 0;
        uint8_t value    = 0;
    };

    void*                    localActor = nullptr;
    NoClipLayout             layout{};
    std::array<SavedByte, 8> saved{};
    size_t                   savedCount = 0;

    ScopedObserverNoClip(void* local, AndroidGameAnchors const& a) : localActor(local) {
        if (!gOverlayActors.subject || !isSanePtr(local)) return;
        layout = getOrResolveNoClipLayout(a.itemInHandRendererOverlayRenderVa, a);
        if (!layout.valid || layout.compSize == 0 || layout.compSize > kMaxAbilitiesCompSize
            || layout.layerCount == 0 || layout.layerCount > saved.size()) {
            return;
        }
        uint64_t const maxLayer = uint64_t{layout.layerCount - 1u};
        if (uint64_t{layout.abilityOff} + layout.layerBase + maxLayer * layout.layerStride + layout.typeOff
                >= layout.compSize
            || uint64_t{layout.abilityOff} + layout.layerBase + maxLayer * layout.layerStride + layout.boolOff
                   >= layout.compSize) {
            return;
        }

        std::array<uint8_t, kMaxAbilitiesCompSize> bytes{};
        uintptr_t const compAddr = probeAbilitiesComponent(local, layout.compSize, bytes.data());
        if (!compAddr) return;

        for (uint32_t i = 0; i < layout.layerCount; ++i) {
            size_t const base = static_cast<size_t>(layout.abilityOff) + layout.layerBase
                              + static_cast<size_t>(i) * layout.layerStride;
            uint8_t const typeByte = bytes[base + layout.typeOff];
            uint8_t const boolByte = bytes[base + layout.boolOff];
            if (typeByte != layout.unsetType && boolByte != 0u) {
                saved[savedCount++] = SavedByte{static_cast<uint8_t>(i), boolByte};
                writeField<uint8_t>(reinterpret_cast<void*>(compAddr), static_cast<int32_t>(base + layout.boolOff), 0u);
            }
        }
    }

    ~ScopedObserverNoClip() noexcept {
        if (!savedCount || !isSanePtr(localActor)) return;
        uintptr_t const compAddr = probeAbilitiesComponent(localActor, layout.compSize, nullptr);
        if (!compAddr) return;
        for (size_t i = 0; i < savedCount; ++i) {
            size_t const off = static_cast<size_t>(layout.abilityOff) + layout.layerBase
                             + static_cast<size_t>(saved[i].layerIdx) * layout.layerStride + layout.boolOff;
            writeField<uint8_t>(reinterpret_cast<void*>(compAddr), static_cast<int32_t>(off), saved[i].value);
        }
    }

    ScopedObserverNoClip(ScopedObserverNoClip const&)            = delete;
    ScopedObserverNoClip& operator=(ScopedObserverNoClip const&) = delete;
};
} // namespace

void AndroidGameRuntime::HookOwner::togglePerspectiveDetour(void* client) {
    auto& rt = AndroidGameRuntime::instance();
    DetourDepthGuard guard(rt.mActiveDetours);
    auto orig = reinterpret_cast<decltype(&togglePerspectiveDetour)>(loadOrigPtr(rt.mHookOwner->origTogglePerspective));
    if (!orig) return;
    if (!rt.isStopping() && rt.mReplayWorldJoined.load(std::memory_order_acquire)) {
        auto const state                   = presentationHooks.overlayFollow.load(std::memory_order_acquire);
        bool const cameraOverrideActive    = rt.mCameraOverrideActive.load(std::memory_order_acquire);
        bool const exportActive            = exporting::isExportActivityActive();
        bool const offlineRender           = exporting::isOfflineRenderActivityActive();
        bool       freeView                = false;
        bool       followThirdPerson       = false;
        bool       allowFreeCamThirdPerson = false;
        auto&      ctx                     = game::activeContext();
        std::lock_guard lock(ctx.mutex);
        auto* const editor = ctx.editorContext;
        if (editor) {
            freeView                = editor->previewFlags().previewFreeView;
            followThirdPerson       = editor->followThirdPerson();
            allowFreeCamThirdPerson = editor->allowFreeCamThirdPerson();
        }
        auto const decision = core::replay::evaluateTogglePerspective({
            .hooksInstalled          = true,
            .following               = state.following,
            .exportActive            = exportActive,
            .offlineRender           = offlineRender,
            .cameraOverrideActive    = cameraOverrideActive,
            .freeView                = freeView,
            .allowFreeCamThirdPerson = allowFreeCamThirdPerson,
        });
        if (decision.submitFollowThirdPersonToggle && editor) {
            state::EditorAction action{state::EditorActionType::SetFollowThirdPerson};
            action.value = !followThirdPerson;
            editor->submit(std::move(action));
        }
        if (decision.blockNativeToggle) return;
    }
    orig(client);
}

void AndroidGameRuntime::HookOwner::hudVignetteRendererRenderDetour(
    void* self, void* uiRenderContext, void* client, void* owner, int pass
) {
    auto& rt = AndroidGameRuntime::instance();
    DetourDepthGuard guard(rt.mActiveDetours);
    auto orig = reinterpret_cast<decltype(&hudVignetteRendererRenderDetour)>(
        loadOrigPtr(rt.mHookOwner->origHudVignetteRendererRender)
    );
    if (!orig) return;
    auto const state = presentationHooks.overlayFollow.load(std::memory_order_acquire);
    char const* status = "idle";
    float       alpha  = 0.f;
    float       boost  = 0.f;
    float       w      = 0.f;
    float       h      = 0.f;
    if (!rt.isStopping() && core::replay::shouldRenderSleepVignette(
            state.following, state.thirdPersonFollow, state.viewWeight)) {
        alpha = core::replay::computeSleepVignetteAlpha(state.sleepTicks);
        boost = core::replay::computeSleepVignetteBoost(state.sleepTicks);
        if (alpha > 0.f) status = drawSleepVignette(uiRenderContext, client, rt.mDetourAnchors, alpha, &w, &h);
        else status = "alpha-zero";
    }
    static std::atomic<char const*> lastStatus{"idle"};
    static std::atomic<bool>        lastActive{false};
    bool const active = alpha > 0.f;
    char const* const prevStatus = lastStatus.exchange(status, std::memory_order_acq_rel);
    bool const        prevActive = lastActive.exchange(active, std::memory_order_acq_rel);
    if (!prevStatus || std::strcmp(prevStatus, status) != 0 || prevActive != active) {
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: sleepVignette status={} alpha={:.3f} boost={:.3f} follow={} tp={} weight={:.3f} ticks={:.1f} size={}x{}",
            status,
            alpha,
            boost,
            state.following,
            state.thirdPersonFollow,
            state.viewWeight,
            state.sleepTicks,
            w,
            h
        );
    }
    // Temporarily lower UIPropertyBag's "opacity_override" around native HudVignetteRenderer::render
    // so vanilla draws the darker radial black-edge vignette without guessing internal fields.
    static constexpr char const* kKey = "opacity_override";
    struct ScopedVignetteOpacityOverride {
        struct JsonValueStorage {
            alignas(8) uint8_t bytes[64]{};
            // User-declared destructor ensures AAPCS64 indirect result (x8) for removeMember.
            ~JsonValueStorage() noexcept {}
        };
        using GetPropertyBagFn = void* (*)(void*);
        using IsNullFn         = bool (*)(void const*);
        using IsObjectFn       = bool (*)(void const*);
        using IsMemberFn       = bool (*)(void const*, char const*);
        using IndexFn          = void* (*)(void*, char const*);
        using IsNumericFn      = bool (*)(void const*);
        using AsFloatFn        = float (*)(void const*, float);
        using CtorDoubleFn     = void (*)(void*, double);
        using MoveAssignFn     = void* (*)(void*, void*);
        using DtorFn           = void (*)(void*);
        using RemoveMemberFn   = JsonValueStorage (*)(void*, char const*);

        void*        targetVal    = nullptr;
        IndexFn      indexFn      = nullptr;
        CtorDoubleFn ctorDoubleFn = nullptr;
        MoveAssignFn moveAssignFn = nullptr;
        DtorFn       dtorFn       = nullptr;
        RemoveMemberFn removeFn   = nullptr;
        float        prevVal      = 0.0f;
        bool         hadPrev      = false;
        bool         applied      = false;

        static bool hasAnchors(AndroidGameAnchors const& a) noexcept {
            return a.hudVignetteBrightnessOff > 0 && a.hudVignetteBrightnessOff <= 0x40
                && isCodePtrInImage(a.uiControlGetPropertyBagVa, a)
                && isCodePtrInImage(a.jsonValueIsNullVa, a)
                && isCodePtrInImage(a.jsonValueIsObjectVa, a)
                && isCodePtrInImage(a.jsonValueIsMemberVa, a)
                && isCodePtrInImage(a.jsonValueIndexVa, a)
                && isCodePtrInImage(a.jsonValueIsNumericVa, a)
                && isCodePtrInImage(a.jsonValueAsFloatVa, a)
                && isCodePtrInImage(a.jsonValueCtorDoubleVa, a)
                && isCodePtrInImage(a.jsonValueMoveAssignVa, a)
                && isCodePtrInImage(a.jsonValueDtorVa, a)
                && isCodePtrInImage(a.jsonValueRemoveMemberVa, a);
        }

        ScopedVignetteOpacityOverride(
            void* self, void* owner, AndroidGameAnchors const& a, bool active, float boost
        ) noexcept {
            if (!active || boost <= 0.0f || !isSanePtr(self) || !isSanePtr(owner) || !hasAnchors(a)) return;
            auto const getBag   = reinterpret_cast<GetPropertyBagFn>(mc::stripTag(a.uiControlGetPropertyBagVa));
            auto const isNull   = reinterpret_cast<IsNullFn>(mc::stripTag(a.jsonValueIsNullVa));
            auto const isObject = reinterpret_cast<IsObjectFn>(mc::stripTag(a.jsonValueIsObjectVa));
            auto const isMember = reinterpret_cast<IsMemberFn>(mc::stripTag(a.jsonValueIsMemberVa));
            auto const isNum    = reinterpret_cast<IsNumericFn>(mc::stripTag(a.jsonValueIsNumericVa));
            auto const asFloat  = reinterpret_cast<AsFloatFn>(mc::stripTag(a.jsonValueAsFloatVa));
            indexFn             = reinterpret_cast<IndexFn>(mc::stripTag(a.jsonValueIndexVa));
            ctorDoubleFn        = reinterpret_cast<CtorDoubleFn>(mc::stripTag(a.jsonValueCtorDoubleVa));
            moveAssignFn        = reinterpret_cast<MoveAssignFn>(mc::stripTag(a.jsonValueMoveAssignVa));
            dtorFn              = reinterpret_cast<DtorFn>(mc::stripTag(a.jsonValueDtorVa));
            removeFn            = reinterpret_cast<RemoveMemberFn>(mc::stripTag(a.jsonValueRemoveMemberVa));

            void* const bag = getBag(owner);
            if (!isSanePtr(bag)) return;
            void* const val = static_cast<uint8_t*>(bag) + 8;
            if (!isSanePtr(val) || !isObject(val)) return;

            float baseBrightness = 0.0f;
            if (!isNull(val) && isMember(val, kKey)) {
                void* const existing = indexFn(val, kKey);
                if (!isSanePtr(existing) || !isNum(existing)) return;
                float const cur = asFloat(existing, 0.0f);
                if (!std::isfinite(cur)) return;
                hadPrev        = true;
                prevVal        = cur;
                baseBrightness = std::clamp(cur, 0.0f, 1.0f);
            } else {
                float cur = 0.0f;
                if (!readProcessMemory(
                        mc::stripTag(self) + static_cast<size_t>(a.hudVignetteBrightnessOff), sizeof(cur), &cur
                    )
                    || !std::isfinite(cur)) {
                    return;
                }
                hadPrev        = false;
                baseBrightness = std::clamp(cur, 0.0f, 1.0f);
            }

            float const target = std::clamp(std::min(baseBrightness, 1.0f - boost), 0.0f, 1.0f);
            if (target >= baseBrightness) return;

            void* const slot = indexFn(val, kKey);
            if (!isSanePtr(slot)) return;
            JsonValueStorage tmp;
            ctorDoubleFn(&tmp, static_cast<double>(target));
            moveAssignFn(slot, &tmp);
            dtorFn(&tmp);
            targetVal = val;
            applied   = true;
        }

        ~ScopedVignetteOpacityOverride() noexcept {
            if (!applied || !isSanePtr(targetVal)) return;
            if (hadPrev) {
                void* const slot = indexFn(targetVal, kKey);
                if (isSanePtr(slot)) {
                    JsonValueStorage tmp;
                    ctorDoubleFn(&tmp, static_cast<double>(prevVal));
                    moveAssignFn(slot, &tmp);
                    dtorFn(&tmp);
                }
            } else {
                JsonValueStorage removed = removeFn(targetVal, kKey);
                dtorFn(&removed);
            }
        }

        ScopedVignetteOpacityOverride(ScopedVignetteOpacityOverride const&)            = delete;
        ScopedVignetteOpacityOverride& operator=(ScopedVignetteOpacityOverride const&) = delete;
    };
    ScopedVignetteOpacityOverride vignetteBoost(self, owner, rt.mDetourAnchors, active, boost);
    orig(self, uiRenderContext, client, owner, pass);
}

std::optional<core::replay::ScreenEffectSample>
AndroidGameRuntime::HookOwner::sampleSubjectScreenEffect(void* subject, AndroidGameAnchors const& a) {
    if (!isSanePtr(subject)) return std::nullopt;
    auto const tick = committedOverlayTick();
    if (tick < 0) return std::nullopt;
    auto& rt = AndroidGameRuntime::instance();
    auto hasEffect = reinterpret_cast<decltype(&actorHasEffectDetour)>(loadOrigPtr(rt.mHookOwner->origActorHasEffect));
    constexpr int nausea = 9;
    core::replay::ScreenEffectSample sample{};
    sample.tick = tick;
    sample.valid = true;
    auto const origGetEffect =
        reinterpret_cast<decltype(&actorGetEffectDetour)>(loadOrigPtr(rt.mHookOwner->origActorGetEffect));
    auto const getEffect =
        origGetEffect ? origGetEffect
                      : (!rt.mHookOwner->actorGetEffectHooked.load(std::memory_order_acquire)
                                 && isCodePtrInImage(a.actorGetEffectVa, a)
                             ? reinterpret_cast<decltype(&actorGetEffectDetour)>(mc::stripTag(a.actorGetEffectVa))
                             : nullptr);
    void const* effect = nullptr;
    if (hasEffect) {
        sample.nauseaPresent = hasEffect(subject, nausea);
    } else if (getEffect) {
        effect = getEffect(subject, nausea);
        sample.nauseaPresent = isSanePtr(effect);
    }
    sample.nauseaActive = sample.nauseaPresent;
    if (sample.nauseaPresent && a.mobEffectDurationOff >= 0) {
        if (!effect && getEffect) effect = getEffect(subject, nausea);
        int32_t duration{};
        if (isSanePtr(effect) && readProcessMemory(mc::stripTag(effect) + a.mobEffectDurationOff, sizeof(duration), &duration))
            sample.nauseaActive = core::replay::isNauseaEffectActive(true, duration);
    }
    sample.insidePortal = insidePortal(subject);
    return sample;
}

AndroidGameRuntime::HookOwner::PortalData
AndroidGameRuntime::HookOwner::vanillaCameraApiTryGetPortalDataDetour(void* self) {
    auto& rt = AndroidGameRuntime::instance();
    DetourDepthGuard guard(rt.mActiveDetours);
    auto orig = reinterpret_cast<decltype(&vanillaCameraApiTryGetPortalDataDetour)>(
        loadOrigPtr(rt.mHookOwner->origVanillaCameraApiTryGetPortalData)
    );
    if (!orig) return {};
    auto data = orig(self);
    auto const state = presentationHooks.overlayFollow.load(std::memory_order_acquire);
    auto* subject = state.following ? resolveActiveFollowedSubjectActor() : nullptr;
    auto const sample = sampleSubjectScreenEffect(subject, rt.mDetourAnchors);
    if (!sample) {
        gPortalWarp.reset();
        return data;
    }
    auto const warp = gPortalWarp.advance(sample->tick, sample->nauseaPresent, sample->nauseaActive, sample->insidePortal);
    if (warp.level > 0.f && (data.hasValue & 0xffu)) {
        data.time = std::max(data.time, warp.level);
        data.rotation = warp.rotation;
    }
    return data;
}

bool AndroidGameRuntime::HookOwner::playerIsScopingDetour(void* player) {
    auto& rt = AndroidGameRuntime::instance();
    DetourDepthGuard guard(rt.mActiveDetours);
    auto const orig = reinterpret_cast<decltype(&playerIsScopingDetour)>(loadOrigPtr(rt.mHookOwner->origPlayerIsScoping));
    if (!orig) return false;
    bool const scoping = orig(player);
    if (scoping || !isLocalPlayerActor(player)) return scoping;
    auto* subject = resolveActiveFollowedSubjectActor();
    if (!subject || subject == player || !isPlayerActorPointer(subject)) return scoping;
    return scoping || core::replay::shouldRenderSpyglassScope(true, orig(subject));
}

bool AndroidGameRuntime::HookOwner::actorHasEffectDetour(void* actor, int effectId) {
    auto& rt = AndroidGameRuntime::instance();
    DetourDepthGuard guard(rt.mActiveDetours);
    auto const orig = reinterpret_cast<decltype(&actorHasEffectDetour)>(loadOrigPtr(rt.mHookOwner->origActorHasEffect));
    constexpr int kConfusion = 9;
    if (effectId == kConfusion && gOverlayActors.subject && mc::stripTag(actor) == mc::stripTag(gOverlayActors.local))
        actor = gOverlayActors.subject;
    return orig && orig(actor, effectId);
}

void const* AndroidGameRuntime::HookOwner::actorGetEffectDetour(void* actor, int effectId) {
    auto& rt = AndroidGameRuntime::instance();
    DetourDepthGuard guard(rt.mActiveDetours);
    auto const orig = reinterpret_cast<decltype(&actorGetEffectDetour)>(loadOrigPtr(rt.mHookOwner->origActorGetEffect));
    constexpr int kConfusion = 9;
    if (effectId == kConfusion && gOverlayActors.subject && mc::stripTag(actor) == mc::stripTag(gOverlayActors.local))
        actor = gOverlayActors.subject;
    return orig ? orig(actor, effectId) : nullptr;
}

AndroidGameRuntime::HookOwner::OverlayVec3
AndroidGameRuntime::HookOwner::vanillaOffsetGetCameraPosDetour(void* actor, float alpha) {
    auto&            rt = AndroidGameRuntime::instance();
    DetourDepthGuard guard(rt.mActiveDetours);
    auto const       orig = reinterpret_cast<decltype(&vanillaOffsetGetCameraPosDetour)>(
        loadOrigPtr(rt.mHookOwner->origVanillaOffsetGetCameraPos)
    );
    if (!orig) return {};
    bool const following = gOverlayActors.local && gOverlayActors.subject
                        && mc::stripTag(actor) == mc::stripTag(gOverlayActors.local);
    if (core::replay::shouldRenderSuffocationOverlay(following, true)) {
        return orig(gOverlayActors.subject, alpha);
    }
    return orig(actor, alpha);
}

bool AndroidGameRuntime::HookOwner::actorIsOnFireDetour(void* actor) {
    auto&            rt = AndroidGameRuntime::instance();
    DetourDepthGuard guard(rt.mActiveDetours);
    auto const       orig = reinterpret_cast<decltype(&actorIsOnFireDetour)>(loadOrigPtr(rt.mHookOwner->origActorIsOnFire));
    if (!orig) return false;
    bool const following = gOverlayActors.local && gOverlayActors.subject
                        && mc::stripTag(actor) == mc::stripTag(gOverlayActors.local)
                        && mc::stripTag(gOverlayActors.subject) != mc::stripTag(actor);
    if (following) {
        // Packets.cpp updates ActorDataFlagComponent.kActorFlagOnFire without clearing native
        // OnFireComponent, so treat the flag bit as authoritative when readable.
        auto const flagOnFire = probeActorFlagOnFire(gOverlayActors.subject);
        bool const onFire     = flagOnFire ? *flagOnFire : orig(gOverlayActors.subject);
        return core::replay::shouldRenderFireOverlay(true, onFire);
    }
    if (!rt.isStopping() && rt.isReplayIsolationActive()) {
        // OnFireComponent is never cleared when SetActorData clears kActorFlagOnFire, so 3P
        // actors in replay worlds also need the flag bit treated as authoritative when readable.
        auto const flagOnFire = probeActorFlagOnFire(actor);
        if (flagOnFire) return *flagOnFire;
    }
    return orig(actor);
}

void AndroidGameRuntime::HookOwner::itemInHandRendererOverlayDetour(
    void* self, void* screenCtx, void* arg2, void* actor, void* arg4, float alpha
) {
    auto& rt = AndroidGameRuntime::instance();
    DetourDepthGuard guard(rt.mActiveDetours);
    auto const orig = reinterpret_cast<decltype(&itemInHandRendererOverlayDetour)>(
        loadOrigPtr(rt.mHookOwner->origItemInHandRendererOverlay)
    );
    if (!orig) return;
    auto* subject = isLocalPlayerActor(actor) ? resolveActiveFollowedSubjectActor() : nullptr;
    if (!subject || subject == actor) return orig(self, screenCtx, arg2, actor, arg4, alpha);

    // Keep the overlay on the observer (PC ce3e9856d1). Reading LocalPlayer-only portal offsets
    // on a RemotePlayer, directly or via orig, can read out of bounds and turn the whole screen purple.
    auto const sample = sampleSubjectScreenEffect(subject, rt.mDetourAnchors);
    if (!sample) gPortalWarp.reset();
    float const portal = sample ? gPortalWarp.advancePortal(sample->tick, sample->nauseaPresent, sample->insidePortal) : 0.f;
    // Sync the observer's ActorRotationComponent to the rendered camera/subject pose around native
    // overlayRender so the fire overlay cancels the camera rotation instead of tilting into corners.
    struct ScopedObserverOverlayRotation {
        void*             actor{};
        int32_t           rotOff{-1};
        ActorRotationData saved{};
        bool              active{};

        ScopedObserverOverlayRotation(void* local, void* subj, AndroidGameAnchors const& a,
                                      std::optional<keyframe::CameraRenderState> const& renderCam) noexcept
        : actor(local), rotOff(a.actorRotationOff) {
            if (!isSanePtr(local) || rotOff < 0) return;
            auto* dst = readField<void*>(local, rotOff);
            if (!isSanePtr(dst)) return;
            float pitch = 0.0f, yaw = 0.0f;
            bool  hasPose = false;
            if (renderCam && std::isfinite(renderCam->pitch) && std::isfinite(renderCam->yaw)) {
                pitch   = renderCam->pitch;
                yaw     = renderCam->yaw;
                hasPose = true;
            } else if (isSanePtr(subj)) {
                auto* src = readField<void*>(subj, rotOff);
                if (isSanePtr(src)) {
                    auto const s = readField<ActorRotationData>(src, 0);
                    if (std::isfinite(s.pitch) && std::isfinite(s.yaw)) {
                        pitch   = s.pitch;
                        yaw     = s.yaw;
                        hasPose = true;
                    }
                }
            }
            if (!hasPose) return;
            saved  = readField<ActorRotationData>(dst, 0);
            active = true;
            writeField<ActorRotationData>(dst, 0, ActorRotationData{pitch, yaw, pitch, yaw});
        }

        ~ScopedObserverOverlayRotation() noexcept {
            if (!active || !isSanePtr(actor) || rotOff < 0) return;
            auto* dst = readField<void*>(actor, rotOff);
            if (isSanePtr(dst)) writeField<ActorRotationData>(dst, 0, saved);
        }

        ScopedObserverOverlayRotation(ScopedObserverOverlayRotation const&)            = delete;
        ScopedObserverOverlayRotation& operator=(ScopedObserverOverlayRotation const&) = delete;
    };
    std::optional<keyframe::CameraRenderState> renderCam;
    if (auto const ctx = keyframe::currentCameraTimelineRenderContext();
        ctx && ctx->sample && core::camera::isFiniteCameraState(ctx->sample->state)) {
        renderCam = ctx->sample->state;
    } else {
        renderCam = rt.currentRendererCameraState();
    }
    ScopedOverlayActors scope(actor, subject);
    ScopedPortalTimes times(actor, rt.mDetourAnchors, portal);
    ScopedObserverNoClip noClip(actor, rt.mDetourAnchors);
    ScopedObserverOverlayRotation rotScope(actor, subject, rt.mDetourAnchors, renderCam);
    orig(self, screenCtx, arg2, actor, arg4, alpha);
}

bool AndroidGameRuntime::HookOwner::tryUnhook() {
    std::unique_lock lock(gDispatch.mutex);
    if (!gDispatch.admitting.exchange(false)) return false;
    bool ok = !gLeaseDepth
           && gDispatch.changed.wait_for(lock, std::chrono::milliseconds(1000), [] { return gDispatch.leases == 0; });
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    bool const drained = ok;
    for (auto* hook = gDispatch.installed; hook;) {
        auto* next                         = hook->next;
        hook->entry.route->dormantOriginal = hook->original;
        if (drained && !hook->tryUnhook()) ok = false;
        hook = next;
    }
    if (drained) {
        bool anyPatched = false;
        for (auto& patch : appPlatformGetFocusStatePatches) {
            if (!patch.patched) continue;
            if (writeRelroSlot(patch.slotAddr, patch.origVa)) {
                patch = {};
            } else {
                anyPatched = true;
                ok         = false;
            }
        }
        if (!anyPatched) {
            if (void* const orig = loadOrigPtr(origAppPlatformGetFocusState)) {
                auto const entry = hookEntry<&HookOwner::appPlatformGetFocusStateDetour>();
                *entry.route     = {orig, nullptr};
                clearOrigPtr(origAppPlatformGetFocusState);
            }
        }
    }
#endif
    gDispatch.admitting = true;
    gDispatch.changed.notify_all();
    return ok;
}

ProxyPacketVtable const* AndroidGameRuntime::ProxyRegistry::fromSlots(uintptr_t vt) noexcept {
    auto const* proxy = reinterpret_cast<ProxyPacketVtable const*>(vt - offsetof(ProxyPacketVtable, slots));
    return proxy->magic == ProxyPacketVtable::kMagic ? proxy : nullptr;
}

RawResult AndroidGameRuntime::ProxyRegistry::proxyPacketReadWithCtx(void* pkt, void* robs, void const* ctx) {
    auto const* proxy = fromSlots(mc::stripTag(readField<uintptr_t>(pkt, 0)));
    if (proxy) writeField(pkt, 0, proxy->origVtable);

    auto&            runtime = AndroidGameRuntime::instance();
    DetourDepthGuard guard(runtime.mActiveDetours);
    auto const*      stream  = static_cast<McReadOnlyBinaryStream const*>(robs);
    size_t           begin   = 0;
    bool             capture = proxy && !runtime.mStopping.load(std::memory_order_acquire) && isSanePtr(stream);
    if (capture && !runtime.mRecordingPacketsActive.load(std::memory_order_acquire)) {
        namespace ids = core::protocol::PacketIds;
        int const id  = getPacketId(pkt, runtime.mDetourAnchors);
        capture       = id == ids::StartGame || id == ids::ItemRegistryPacket || id == ids::DimensionDataPacket
               || id == ids::FullChunkData || id == ids::SubChunkPacket;
    }
    if (capture) {
        begin   = stream->mReadPointer;
        capture = stream->mView.data() && begin <= stream->mView.size();
    }

    // Keep a single result object so the original reader constructs directly in the caller's x8 buffer.
    PacketReadWithCtxFn const origFn =
        proxy ? proxy->origReadWithCtxFn : +[](void*, void*, void const*) { return RawResult{}; };
    RawResult         res = origFn(pkt, robs, ctx);
    ReadPacketCapture read;
    bool const        decoded = proxy && (res.bytes[0x40] & 1u) != 0u;
    if (decoded && capture && !stream->mHasOverflowed && stream->mView.data() && stream->mReadPointer >= begin
        && stream->mReadPointer <= stream->mView.size()) {
        size_t const len = stream->mReadPointer - begin;
        read.oversized   = len > kMaxSerializedPacketBytes;
        if (!read.oversized) read.bytes.assign(stream->mView.data() + begin, len);
        read.valid = true;
    } else if (decoded) {
        // Recording can start between read and handle, after decoding consumed recipe state.
        read.decodedWithoutCapture = true;
    }
    detail::storePacketRead(pkt, std::move(read));
    return res;
}

// Runtime lifecycle and callbacks

AndroidGameRuntime& AndroidGameRuntime::instance() {
    // Explicit shutdown owns teardown. Static destruction cannot veto member destruction
    // on a drain timeout, and outstanding packets can still reference the proxy registry.
    static auto& runtime = *new AndroidGameRuntime;
    return runtime;
}

AndroidGameRuntime::AndroidGameRuntime()
: mHookOwner(std::make_unique<HookOwner>()),
  mProxyRegistry(std::make_unique<ProxyRegistry>()) {
    mc::readCameraOverride = [](AndroidGameRuntime const& rt) -> std::optional<keyframe::CameraRenderState> {
        if (!rt.mCameraOverrideActive.load(std::memory_order_acquire)) return std::nullopt;
        std::lock_guard lock(rt.mOverrideMutex);
        auto const& ov = rt.mCameraOverride;
        if (!ov.active) return std::nullopt;
        return keyframe::CameraRenderState{ov.x, ov.y, ov.z, ov.yaw, ov.pitch, presentationHooks.roll.load(), ov.fov};
    };
}

AndroidGameRuntime::~AndroidGameRuntime() = default;

bool AndroidGameRuntime::initialize() {
    std::unique_lock lock(mLifecycleMutex);
    if (mInitialized) {
        return !mStopping.load() && mAnchors.mcpeFound && mUpdateHooked.load(std::memory_order_acquire);
    }

    mStopping.store(true, std::memory_order_release);
    {
        std::lock_guard throttleLock(mExportThrottleMutex);
        mExportThrottleClosing = false;
    }
    double mainWaitMs = 0.0;
    bool   prefetched = false;
    mAnchors          = takeOrResolveAndroidGameAnchors(&mainWaitMs, &prefetched);
    playback::log::info(
        game::activeContext(),
        "AndroidGameRuntime: anchors ready (resolve_ms={:.2f} main_wait_ms={:.2f} prefetched={})",
        mAnchors.resolveMs,
        mainWaitMs,
        prefetched ? "true" : "false"
    );
    mDetourAnchors = mAnchors;
    mInitialized   = true;

    if (!mAnchors.mcpeFound) {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: libminecraftpe.so not loaded; runtime hooks disabled"
        );
        return false;
    }

    mMcNewFn.store(resolveMinecraftNewFn(), std::memory_order_release);
    mMcDeleteFn.store(resolveMinecraftDeleteFn(), std::memory_order_release);
    if (!mMcNewFn.load(std::memory_order_acquire) || !mMcDeleteFn.load(std::memory_order_acquire)) {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: failed to resolve Minecraft operator new or delete"
        );
    }
    mCiSceneStackOff = resolveCiSceneStackOff(mDetourAnchors);
    setCachedSceneStackOffsets(mCiSceneStackOff, resolveMgMainSceneStackOff(mDetourAnchors));

#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    if (isCodePtrInImage(mDetourAnchors.ciUpdateVa, mDetourAnchors)) {
        if (mHookOwner->updateHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.ciUpdateVa)),
                hookEntry<&clientInstanceUpdateDetour>(),
                &mOrigUpdate,
                pl::memory::HookPriority::High
            )) {
            mUpdateHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook ClientInstance::update");
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: ClientInstance::update anchor unresolved; update hook skipped"
        );
    }

    // Keep the existing export tick hook for the runtime lifetime. ClientInstance
    // still ticks when level simulation is paused or graphics are suppressed.
    (void)installDetour(
        mDetourAnchors.clientInstanceOnTickVa,
        mDetourAnchors,
        hookEntry<&clientInstanceOnTickDetour>(),
        mOrigClientInstanceOnTick,
        mHookOwner->clientInstanceOnTickHook,
        mClientInstanceOnTickHooked,
        "ClientInstance::onTick"
    );

    if (isCodePtrInImage(mDetourAnchors.levelTickVa, mDetourAnchors)) {
        if (mHookOwner->levelTickHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.levelTickVa)),
                hookEntry<&levelTickDetour>(),
                &mOrigLevelTick,
                pl::memory::HookPriority::Normal
            )) {
            mLevelTickHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook Level::tick");
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: Level::tick anchor unresolved; tick hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.loopbackSendVa, mDetourAnchors)) {
        if (mHookOwner->packetHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.loopbackSendVa)),
                hookEntry<&loopbackSendDetour>(),
                &mOrigLoopbackSend,
                // Match ClientInstance::update so replay packet isolation runs before Normal-priority observers and
                // taps.
                pl::memory::HookPriority::High
            )) {
            mLoopbackSendHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook LoopbackPacketSender::send");
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: LoopbackPacketSender::send anchor unresolved; packet hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.mscTickVa, mDetourAnchors) && mDetourAnchors.mscScreenModelOff >= 0) {
        if (mHookOwner->mscTickHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.mscTickVa)),
                hookEntry<&minecraftScreenControllerTickDetour>(),
                &mOrigMscTick,
                pl::memory::HookPriority::Normal
            )) {
            mMscTickHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: failed to hook MinecraftScreenController::tick"
            );
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: MinecraftScreenController::tick anchor unresolved; mscTick hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.smscTickVa, mDetourAnchors)
        && mc::stripTag(mDetourAnchors.smscTickVa) != mc::stripTag(mDetourAnchors.mscTickVa)
        && mDetourAnchors.mscScreenModelOff >= 0) {
        if (mHookOwner->smscTickHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.smscTickVa)),
                hookEntry<&startMenuScreenControllerTickDetour>(),
                &mOrigSmscTick,
                pl::memory::HookPriority::Normal
            )) {
            mSmscTickHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: failed to hook StartMenuScreenController::tick"
            );
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: StartMenuScreenController::tick anchor unresolved; smscTick hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.serverLevelSubTickVa, mDetourAnchors)) {
        if (mHookOwner->serverSubTickHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.serverLevelSubTickVa)),
                hookEntry<&serverLevelSubTickDetour>(),
                &mOrigServerLevelSubTick,
                pl::memory::HookPriority::Normal
            )) {
            mServerSubTickHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook ServerLevel::_subTick");
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: ServerLevel::_subTick anchor unresolved; serverSubTick hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.mcPacketsCreatePacketVa, mDetourAnchors) && mDetourAnchors.packetHandlerOff >= 0
        && mDetourAnchors.dispatcherHandleSlot == 2) {
        if (mHookOwner->createPacketHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.mcPacketsCreatePacketVa)),
                hookEntry<&createPacketDetour>(),
                &mOrigCreatePacket,
                // Match the desktop createPacket hook so replay wrapping runs before other packet observers.
                pl::memory::HookPriority::Highest
            )) {
            mCreatePacketHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: failed to hook MinecraftPackets::createPacket"
            );
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: MinecraftPackets::createPacket anchor unresolved; createPacket hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.optionsGetHideHudVa, mDetourAnchors)) {
        if (mHookOwner->optionsGetHideHudHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.optionsGetHideHudVa)),
                hookEntry<&optionsGetHideHudDetour>(),
                &mOrigOptionsGetHideHud,
                pl::memory::HookPriority::Normal
            )) {
            mOptionsGetHideHudHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook OptionRegistry::getHideHud");
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: OptionRegistry::getHideHud anchor unresolved; forceHideHud hook skipped"
        );
    }

    auto const touchVisible = mDetourAnchors.hudTouchControlsVisibleVa;
    if (touchVisible && (!isCodePtrInImage(touchVisible, mDetourAnchors)
                         || !mHookOwner->hudTouchControlsVisibleHook.install(
                             reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(touchVisible)),
                             hookEntry<&hudTouchControlsVisibleDetour>(),
                             &mOrigHudTouchControlsVisible,
                             pl::memory::HookPriority::Normal
                         ))) {
        playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook HUD touch controls visibility");
    } else if (!touchVisible) {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: HUD touch controls visibility anchor unresolved; touch controls hide hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.scHandleEventVa, mDetourAnchors)) {
        if (mHookOwner->scHandleEventHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.scHandleEventVa)),
                hookEntry<&screenControllerHandleEventDetour>(),
                &mOrigScHandleEvent,
                pl::memory::HookPriority::Normal
            )) {
            mScHandleEventHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: failed to hook ScreenController::handleEvent"
            );
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: ScreenController::handleEvent anchor unresolved; native UI event hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.scBind4Va, mDetourAnchors)) {
        if (mHookOwner->scBind4Hook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.scBind4Va)),
                hookEntry<&screenControllerBind4Detour>(),
                &mOrigScBind4,
                pl::memory::HookPriority::Normal
            )) {
            mScBindHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook ScreenController::bind");
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: ScreenController::bind anchor unresolved; native UI bind hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.hscTickVa, mDetourAnchors)) {
        if (mHookOwner->hscTickHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.hscTickVa)),
                hookEntry<&hudScreenControllerTickDetour>(),
                &mOrigHscTick,
                pl::memory::HookPriority::Normal
            )) {
            mHscTickHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook HudScreenController::tick");
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: HudScreenController::tick anchor unresolved; native HUD tick hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.hscShowSurvivalUiVa, mDetourAnchors)) {
        if (mHookOwner->hscShowSurvivalUiHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.hscShowSurvivalUiVa)),
                hookEntry<&HookOwner::onHscShowSurvivalUi>(),
                &mHookOwner->mOrigHscShowSurvivalUi,
                pl::memory::HookPriority::High
            )) {
            mHookOwner->mHscShowSurvivalUiHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: failed to hook HudScreenController::_showSurvivalUI"
            );
        }
    } else {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: HudScreenController::_showSurvivalUI anchor unresolved; survival UI hook skipped"
        );
    }

    if (isCodePtrInImage(mDetourAnchors.actorIsSpectatorVa, mDetourAnchors)) {
        if (mHookOwner->actorIsSpectatorHook.install(
                reinterpret_cast<pl::memory::FuncPtr>(mc::stripTag(mDetourAnchors.actorIsSpectatorVa)),
                hookEntry<&HookOwner::onActorIsSpectator>(),
                &mHookOwner->mOrigActorIsSpectator,
                pl::memory::HookPriority::Normal
            )) {
            mHookOwner->mActorIsSpectatorHooked.store(true, std::memory_order_release);
        } else {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to hook Actor::isSpectator");
        }
    } else {
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: Actor::isSpectator anchor unresolved (optional on 1.26.10/1.26.13); hook skipped"
        );
    }

    bool const setBoolReady     = isCodePtrInImage(mDetourAnchors.uiPropertyBagSetBoolVa, mDetourAnchors);
    bool const setStrReady      = isCodePtrInImage(mDetourAnchors.uiPropertyBagSetStringVa, mDetourAnchors);
    bool const leaveScreenReady = isCodePtrInImage(mDetourAnchors.msmLeaveScreenVa, mDetourAnchors);
    bool const pauseUiReady =
        mDetourAnchors.vtablePauseScreenController != 0 && mDetourAnchors.vtableHudScreenController != 0;
    bool const eventHooked = mScHandleEventHooked.load(std::memory_order_acquire);
    bool const nativeUiReady = eventHooked && mScBindHooked.load(std::memory_order_acquire) && setBoolReady
                            && setStrReady && pauseUiReady;
    mNativeUiHooked.store(nativeUiReady, std::memory_order_release);
    // StartMenu only dispatches a button event. Its callback is registered after initialize().
    bool const startMenuEventReady = eventHooked && mDetourAnchors.vtableStartMenuScreenController != 0;
    mc::setStartMenuEventReady(startMenuEventReady);
    playback::log::info(
        game::activeContext(),
        "AndroidGameRuntime: native UI hooks ev={} bind={} hsc_tick={} hsc_show_survival={} actor_is_spectator={} set_bool={} set_str={} leave_screen={} pause_vt={} hud_vt={} ready={} start_menu_event_ready={}",
        eventHooked ? "true" : "false",
        mScBindHooked.load(std::memory_order_acquire) ? "true" : "false",
        mHscTickHooked.load(std::memory_order_acquire) ? "true" : "false",
        mHookOwner->mHscShowSurvivalUiHooked.load(std::memory_order_acquire) ? "true" : "false",
        mHookOwner->mActorIsSpectatorHooked.load(std::memory_order_acquire) ? "true" : "false",
        setBoolReady ? "true" : "false",
        setStrReady ? "true" : "false",
        leaveScreenReady ? "true" : "false",
        mDetourAnchors.vtablePauseScreenController != 0 ? "true" : "false",
        mDetourAnchors.vtableHudScreenController != 0 ? "true" : "false",
        nativeUiReady ? "true" : "false",
        startMenuEventReady ? "true" : "false"
    );

    if (!isCodePtrInImage(mDetourAnchors.lpApplyTurnDeltaVa, mDetourAnchors)) {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: LocalPlayer::applyTurnDelta anchor unresolved; using ActorRotationComponent fallback"
        );
    }

    auto const& viewAnchors = mDetourAnchors;
    auto&       hooks       = presentationHooks;
    hooks.closing           = false;
    if (viewAnchors.hasCameraRollAnchors() && isCodePtrInImage(viewAnchors.matrixStackGetTopVa, viewAnchors)
        && isCodePtrInImage(viewAnchors.cameraUpdateVa, viewAnchors))
        installDetour(
            viewAnchors.lrpSetupCameraVa,
            viewAnchors,
            hookEntry<&setupCameraDetour>(),
            hooks.setupOriginal,
            mHookOwner->setupCameraHook,
            hooks.setup,
            "LevelRendererPlayer::setupCamera"
        );
    if (viewAnchors.inGamePlayScreenShouldRenderItemInHandVa)
        installDetour(
            viewAnchors.inGamePlayScreenShouldRenderItemInHandVa,
            viewAnchors,
            hookEntry<&shouldRenderHandsDetour>(),
            hooks.handsOriginal,
            mHookOwner->handsHook,
            hooks.hands,
            "InGamePlayScreen::_shouldRenderItemInHand"
        );
    if (viewAnchors.itemInHandRendererTickVa)
        installDetour(
            viewAnchors.itemInHandRendererTickVa,
            viewAnchors,
            hookEntry<&itemInHandRendererTickDetour>(),
            hooks.mOrigItemInHandRendererTick,
            mHookOwner->itemInHandRendererTickHook,
            hooks.itemInHandRendererTickHooked,
            "ItemInHandRenderer::tick"
        );
    if (viewAnchors.playerIsScopingVa)
        installDetour(
            viewAnchors.playerIsScopingVa,
            viewAnchors,
            hookEntry<&HookOwner::playerIsScopingDetour>(),
            mHookOwner->origPlayerIsScoping,
            mHookOwner->playerIsScopingHook,
            mHookOwner->playerIsScopingHooked,
            "Player::isScoping"
        );
    if (viewAnchors.actorHasEffectVa)
        installDetour(
            viewAnchors.actorHasEffectVa,
            viewAnchors,
            hookEntry<&HookOwner::actorHasEffectDetour>(),
            mHookOwner->origActorHasEffect,
            mHookOwner->actorHasEffectHook,
            mHookOwner->actorHasEffectHooked,
            "Actor::hasEffect"
        );
    else if (isCodePtrInImage(viewAnchors.actorGetEffectVa, viewAnchors))
        installDetour(
            viewAnchors.actorGetEffectVa,
            viewAnchors,
            hookEntry<&HookOwner::actorGetEffectDetour>(),
            mHookOwner->origActorGetEffect,
            mHookOwner->actorGetEffectHook,
            mHookOwner->actorGetEffectHooked,
            "Actor::getEffect"
        );
    if (viewAnchors.vanillaOffsetGetCameraPosVa)
        installDetour(
            viewAnchors.vanillaOffsetGetCameraPosVa,
            viewAnchors,
            hookEntry<&HookOwner::vanillaOffsetGetCameraPosDetour>(),
            mHookOwner->origVanillaOffsetGetCameraPos,
            mHookOwner->vanillaOffsetGetCameraPosHook,
            mHookOwner->vanillaOffsetGetCameraPosHooked,
            "VanillaOffsetSystem::getCameraPosition"
        );
    if (viewAnchors.actorIsOnFireVa)
        installDetour(
            viewAnchors.actorIsOnFireVa,
            viewAnchors,
            hookEntry<&HookOwner::actorIsOnFireDetour>(),
            mHookOwner->origActorIsOnFire,
            mHookOwner->actorIsOnFireHook,
            mHookOwner->actorIsOnFireHooked,
            "Actor::isOnFire"
        );
    if (viewAnchors.itemInHandRendererOverlayRenderVa) {
        (void)getOrResolveNoClipLayout(viewAnchors.itemInHandRendererOverlayRenderVa, viewAnchors);
        installDetour(
            viewAnchors.itemInHandRendererOverlayRenderVa,
            viewAnchors,
            hookEntry<&HookOwner::itemInHandRendererOverlayDetour>(),
            mHookOwner->origItemInHandRendererOverlay,
            mHookOwner->itemInHandRendererOverlayHook,
            mHookOwner->itemInHandRendererOverlayHooked,
            "ItemInHandRenderer::overlayRender"
        );
    }
    if (viewAnchors.togglePerspectiveVa)
        installDetour(
            viewAnchors.togglePerspectiveVa,
            viewAnchors,
            hookEntry<&HookOwner::togglePerspectiveDetour>(),
            mHookOwner->origTogglePerspective,
            mHookOwner->togglePerspectiveHook,
            mHookOwner->togglePerspectiveHooked,
            "ClientInstance::togglePerspective"
        );
    if (viewAnchors.vanillaCameraApiTryGetPortalDataVa)
        installDetour(
            viewAnchors.vanillaCameraApiTryGetPortalDataVa,
            viewAnchors,
            hookEntry<&HookOwner::vanillaCameraApiTryGetPortalDataDetour>(),
            mHookOwner->origVanillaCameraApiTryGetPortalData,
            mHookOwner->vanillaCameraApiTryGetPortalDataHook,
            mHookOwner->vanillaCameraApiTryGetPortalDataHooked,
            "VanillaCameraAPI::tryGetPortalData"
        );
    if (viewAnchors.hudVignetteRendererRenderVa)
        installDetour(
            viewAnchors.hudVignetteRendererRenderVa,
            viewAnchors,
            hookEntry<&HookOwner::hudVignetteRendererRenderDetour>(),
            mHookOwner->origHudVignetteRendererRender,
            mHookOwner->hudVignetteRendererRenderHook,
            mHookOwner->hudVignetteRendererRenderHooked,
            "HudVignetteRenderer::render"
        );
    if (viewAnchors.particleEngineTickVa)
        hooks.particle = installDetour(
            viewAnchors.particleEngineTickVa,
            viewAnchors,
            hookEntry<&particleEngineTickDetour>(),
            mOrigParticleEngineTick,
            mHookOwner->particleEngineTickHook,
            mParticleEngineTickHooked,
            "ParticleSystemEngine::tick"
        );
    if (viewAnchors.hasParticleRenderHooks()) {
        auto install = [&]<size_t I>(uintptr_t va, std::string_view name) {
            return installDetour(
                va, viewAnchors, hookEntry<&particleRenderDetour<I>>(), hooks.particleRenderOriginal[I],
                mHookOwner->particleRenderHooks[I], hooks.particleRenderInstalled[I], name
            );
        };
        hooks.particleRenderHooked =
            install.operator()<0>(viewAnchors.particleEngineRenderVa, "ParticleEngine::render")
            && install.operator()<1>(viewAnchors.particleSystemEngineRenderVa, "ParticleSystemEngine::render")
            && (!viewAnchors.particleEngineRenderCustomParticlesVa
                || install.operator()<2>(viewAnchors.particleEngineRenderCustomParticlesVa, "ParticleEngine::renderCustomParticles"));
    }
    if (viewAnchors.hasFrameAlphaAnchors()) {
        hooks.frame = installDetour(
            viewAnchors.gameRendererRenderCurrentFrameVa,
            viewAnchors,
            hookEntry<&gameRendererRenderCurrentFrameDetour>(),
            mOrigGameRendererRenderCurrentFrame,
            mHookOwner->gameRendererRenderCurrentFrameHook,
            mGameRendererRenderCurrentFrameHooked,
            "GameRenderer::renderCurrentFrame"
        );
        if (viewAnchors.screenContextFrameAlphaOff >= 0 && viewAnchors.inGamePlayScreenRenderLevelVa)
            installDetour(
                viewAnchors.inGamePlayScreenRenderLevelVa,
                viewAnchors,
                hookEntry<&renderLevelAlphaDetour>(),
                hooks.renderLevelOriginal,
                mHookOwner->renderLevelAlphaHook,
                hooks.renderLevel,
                "InGamePlayScreen::_renderLevel"
            );
        if (viewAnchors.screenContextGetFrameAlphaVa)
            installDetour(
                viewAnchors.screenContextGetFrameAlphaVa,
                viewAnchors,
                hookEntry<&frameAlphaDetour>(),
                hooks.alphaOriginal,
                mHookOwner->frameAlphaHook,
                hooks.alpha,
                "ScreenContext::getFrameAlpha"
            );
    }
    if (installDetour(
            mDetourAnchors.lrcCameraPosUpdaterVa,
            mDetourAnchors,
            hookEntry<&lrcCameraPosUpdaterDetour>(),
            mOrigLrcCameraPosUpdater,
            mHookOwner->lrcCameraPosUpdaterHook,
            mLrcCameraPosUpdaterHooked,
            "LevelRendererCamera pos updater"
        )) {
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: hooked LevelRendererCamera pos updater (posOff={} targetPosOff={})",
            mDetourAnchors.lrcCameraPosOff,
            mDetourAnchors.lrcCameraTargetPosOff
        );
    }

    if (installDetour(
            mDetourAnchors.lrpGetFovVa,
            mDetourAnchors,
            hookEntry<&HookOwner::lrpGetFovDetour>(),
            mOrigLrpGetFov,
            mHookOwner->lrpGetFovHook,
            mLrpGetFovHooked,
            "LevelRendererPlayer::getFov"
        )) {
        playback::log::info(game::activeContext(), "AndroidGameRuntime: hooked LevelRendererPlayer::getFov");
    }

    if (mDetourAnchors.levelRendererPlayerGetFovWithoutGameplayVa != 0
        && installDetour(
            mDetourAnchors.levelRendererPlayerGetFovWithoutGameplayVa,
            mDetourAnchors,
            hookEntry<&HookOwner::lrpGetFovWithoutGameplayDetour>(),
            mHookOwner->origLrpGetFovWithoutGameplay,
            mHookOwner->lrpGetFovWithoutGameplayHook,
            mHookOwner->lrpGetFovWithoutGameplayHooked,
            "LevelRendererPlayer::getFovWithoutGameplay"
        )) {
        playback::log::info(game::activeContext(), "AndroidGameRuntime: hooked LevelRendererPlayer::getFovWithoutGameplay");
    }

    if (installDetour(
            mDetourAnchors.dimensionGetTimeOfDayVa,
            mDetourAnchors,
            hookEntry<&dimensionGetTimeOfDayDetour>(),
            mOrigDimensionGetTimeOfDay,
            mHookOwner->dimensionGetTimeOfDayHook,
            mDimensionGetTimeOfDayHooked,
            "Dimension::getTimeOfDay"
        )) {
        playback::log::info(game::activeContext(), "AndroidGameRuntime: hooked Dimension::getTimeOfDay");
    }

    if (installDetour(
            mDetourAnchors.lrpTickRainVa,
            mDetourAnchors,
            hookEntry<&lrpTickRainDetour>(),
            mOrigLrpTickRain,
            mHookOwner->lrpTickRainHook,
            mLrpTickRainHooked,
            "LevelRendererPlayer::tickRain"
        )) {
        playback::log::info(game::activeContext(), "AndroidGameRuntime: hooked LevelRendererPlayer::tickRain");
    }

    if (installDetour(
            mDetourAnchors.theEndDimensionTickVa,
            mDetourAnchors,
            hookEntry<&theEndDimensionTickDetour>(),
            mOrigTheEndDimensionTick,
            mHookOwner->theEndDimensionTickHook,
            mTheEndDimensionTickHooked,
            "TheEndDimension::tick"
        )) {
        playback::log::info(
            game::activeContext(),
            "AndroidGameRuntime: hooked TheEndDimension::tick (dragonFightOff={})",
            mDetourAnchors.theEndDimensionDragonFightOff
        );
    }

    if (mDetourAnchors.ssfLoadFromMemoryVa && mDetourAnchors.ssfPlayAtVa) {
        installDetour(
            mDetourAnchors.ssfLoadFromMemoryVa,
            mDetourAnchors,
            hookEntry<&ssfLoadFromMemoryDetour>(),
            mOrigSsfLoadFromMemory,
            mHookOwner->ssfLoadFromMemoryHook,
            mSsfLoadFromMemoryHooked,
            "SoundSystemFMOD::loadFromMemory"
        );
        installDetour(
            mDetourAnchors.ssfPlayAtVa,
            mDetourAnchors,
            hookEntry<&ssfPlayAtDetour>(),
            mOrigSsfPlayAt,
            mHookOwner->ssfPlayAtHook,
            mSsfPlayAtHooked,
            "SoundSystemFMOD::playAt"
        );
    }
    if (mDetourAnchors.hasIdleGuardAnchors()) {
        if (installDetour(
                mDetourAnchors.oreUiRouterPushRouteVa,
                mDetourAnchors,
                hookEntry<&HookOwner::oreUiRouterPushRouteDetour>(),
                mHookOwner->origOreUiRouterPushRoute,
                mHookOwner->oreUiRouterPushRouteHook,
                mHookOwner->oreUiRouterPushRouteHooked,
                "OreUI::Router::_pushRoute"
            )) {
            playback::log::info(game::activeContext(), "AndroidGameRuntime: hooked OreUI::Router::_pushRoute");
        }
        if (installDetour(
                mDetourAnchors.openPauseMenuVa,
                mDetourAnchors,
                hookEntry<&HookOwner::openPauseMenuDetour>(),
                mHookOwner->origOpenPauseMenu,
                mHookOwner->openPauseMenuHook,
                mHookOwner->openPauseMenuHooked,
                "openPauseMenu"
            )) {
            playback::log::info(game::activeContext(), "AndroidGameRuntime: hooked openPauseMenu");
        }
        if (mDetourAnchors.appPlatformGetFocusStateSlot >= 0 && mDetourAnchors.appPlatformGetFocusStateVa != 0) {
            auto const entry         = hookEntry<&HookOwner::appPlatformGetFocusStateDetour>();
            auto const replacementVa = reinterpret_cast<uintptr_t>(entry.detour);
            auto const slotOffset    = static_cast<size_t>(mDetourAnchors.appPlatformGetFocusStateSlot)
                                     * sizeof(uintptr_t);
            std::array<uintptr_t, 2> const vtables{
                mDetourAnchors.vtableAppPlatform,
                mDetourAnchors.vtableAppPlatformAndroid,
            };
            int   patchedCount = 0;
            bool  patchFailed  = false;
            void* firstOrig    = nullptr;
            mHookOwner->appPlatformGetFocusStateHooked.store(false, std::memory_order_release);
            {
                std::lock_guard dispatchLock(gDispatch.mutex);
                mHookOwner->appPlatformGetFocusStatePatches = {};
                *entry.route                                = {};
                for (uintptr_t const vtSlot0 : vtables) {
                    if (vtSlot0 == 0) continue;
                    uintptr_t const vtAddr = mc::stripTag(vtSlot0);
                    if (vtAddr > std::numeric_limits<uintptr_t>::max() - slotOffset) {
                        patchFailed = true;
                        break;
                    }
                    auto* const slotAddr = reinterpret_cast<uintptr_t*>(vtAddr + slotOffset);
                    bool        dup      = false;
                    for (int i = 0; i < patchedCount; ++i) {
                        if (mHookOwner->appPlatformGetFocusStatePatches[static_cast<size_t>(i)].slotAddr == slotAddr) {
                            dup = true;
                            break;
                        }
                    }
                    if (dup) continue;
                    uintptr_t origVa = 0;
                    if (!patchVtableSlot(slotAddr, mDetourAnchors.appPlatformGetFocusStateVa, replacementVa, origVa)) {
                        patchFailed = true;
                        break;
                    }
                    if (!firstOrig) firstOrig = reinterpret_cast<void*>(origVa);
                    mHookOwner->appPlatformGetFocusStatePatches[static_cast<size_t>(patchedCount)] = {
                        slotAddr,
                        origVa,
                        true,
                    };
                    ++patchedCount;
                }
                if (patchFailed && patchedCount > 0) {
                    bool anyStillPatched = false;
                    for (int i = 0; i < patchedCount; ++i) {
                        auto& patch = mHookOwner->appPlatformGetFocusStatePatches[static_cast<size_t>(i)];
                        if (patch.patched && writeRelroSlot(patch.slotAddr, patch.origVa)) {
                            patch = {};
                        } else if (patch.patched) {
                            anyStillPatched = true;
                        }
                    }
                    patchedCount = 0;
                    if (anyStillPatched) {
                        __atomic_store_n(&mHookOwner->origAppPlatformGetFocusState, firstOrig, __ATOMIC_RELEASE);
                    } else {
                        clearOrigPtr(mHookOwner->origAppPlatformGetFocusState);
                    }
                } else if (patchedCount > 0) {
                    __atomic_store_n(&mHookOwner->origAppPlatformGetFocusState, firstOrig, __ATOMIC_RELEASE);
                    mHookOwner->appPlatformGetFocusStateHooked.store(true, std::memory_order_release);
                } else {
                    clearOrigPtr(mHookOwner->origAppPlatformGetFocusState);
                }
            }
            if (patchedCount > 0) {
                playback::log::info(
                    game::activeContext(),
                    "AndroidGameRuntime: patched AppPlatform::getFocusState vtable slot {} ({} table(s))",
                    mDetourAnchors.appPlatformGetFocusStateSlot,
                    patchedCount
                );
            } else {
                playback::log::warn(
                    game::activeContext(),
                    "AndroidGameRuntime: failed to patch AppPlatform::getFocusState vtable slot {}",
                    mDetourAnchors.appPlatformGetFocusStateSlot
                );
            }
        }
    }
    mHasWorldLaunchHooks.store(mAnchors.hasWorldLaunchHooks(), std::memory_order_release);
    mHasPacketReplayHooks.store(mAnchors.hasPacketReplayHooks(), std::memory_order_release);
#else
    playback::log::warn(game::activeContext(), "AndroidGameRuntime: preloader hook backend unavailable in this build");
#endif

    bool const updateHookedResult = mUpdateHooked.load(std::memory_order_acquire);
    auto const detourAnchors      = mDetourAnchors;
    // Outstanding proxy packets acquire this flag without taking mLifecycleMutex.
    // Publish anchors and hook state together, before the preview and HUD helpers check it.
    mStopping.store(false, std::memory_order_release);
    lock.unlock();
    // Preview support is queried before the first enable request. Install dormant hooks now.
    if (updateHookedResult && hasScreenPreviewHooks()) {
        std::lock_guard keepOpenLock(mContainerKeepOpenMutex);
        installContainerKeepOpenLocked();
    }
    if (updateHookedResult && observerBindingsReady(detourAnchors)) {
        // Pre-install the dormant hand render detour off the first 1P presentation frame.
        (void)detail::ensureHandRenderHook(detourAnchors);
    }
    if (mHudVisibilityEnabled.load(std::memory_order_acquire)) {
        setHudVisibilityEnabled(true);
    }
    return updateHookedResult;
}

bool AndroidGameRuntime::shutdown() {
    presentationHooks.closing = true;
    // Finish pending detach work while the game-thread gate and native receivers are still live.
    if (!isStopping() && (presentationHooks.active || presentationHooks.restorePending) && !runOnGameThreadSync([] {
            game::restorePresentation(game::activeContext());
            return !presentationHooks.active && !presentationHooks.restorePending;
        }))
        return false;
    // Fence new disables before the final game-thread restore. Once stopping is set, queued
    // work is discarded and ClientInstance::update no longer services the sync gate.
    bool restoreThrottle;
    {
        std::lock_guard lock(mExportThrottleMutex);
        mExportThrottleClosing   = true;
        mExportThrottleRequested = false;
        restoreThrottle          = mSavedExportThrottling.saved;
    }
    if (restoreThrottle) {
        auto restore = [this] {
            applyExportThrottling(mClientInstance.load(std::memory_order_acquire));
            std::lock_guard lock(mExportThrottleMutex);
            return !mSavedExportThrottling.saved;
        };
        if (!runOnGameThreadSync(restore)) {
            // The client may already have stopped pumping updates. The sync gate has cancelled
            // or joined its callback, and the throttle lock serializes any last in-flight update.
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: restoring export throttling during teardown without a client update"
            );
            if (!restore())
                playback::log::warn(
                    game::activeContext(),
                    "AndroidGameRuntime: export throttling restore lost its live client"
                );
        }
    }
    {
        std::queue<GameTask> discarded;
        {
            // Keep the sync gate live for retries, and exclude replacement mounts until stopping is published.
            std::unique_lock packs(mResourcePackMutex, std::try_to_lock);
            if (!packs || !unmountReplayResourcePacksLocked()) {
                playback::log::warn(
                    game::activeContext(),
                    "AndroidGameRuntime: replay pack removal unconfirmed; retaining runtime for retry"
                );
                return false;
            }
            std::scoped_lock lock(mBgfxResizeMutex, mTaskMutex);
            if (presentationHooks.active || presentationHooks.restorePending) return false;
            if (hasPendingExportViewportRestore()) {
                playback::log::warn(
                    game::activeContext(),
                    "AndroidGameRuntime: viewport restore pending; retaining runtime for retry"
                );
                return false;
            }
            mStopping.store(true, std::memory_order_release);
            discarded.swap(mGameTasks);
        }
        while (!discarded.empty()) {
            discarded.front().discard();
            discarded.pop();
        }
    }
    mResourcePackRepoReady.store(false, std::memory_order_release);
    setExportSubjectHidden(false);
    mRecordingPacketsActive.store(false, std::memory_order_release);
    mReplayIsolationActive.store(false, std::memory_order_release);
    mReplayWorldJoined.store(false, std::memory_order_release);
    mSuppressServerSubTick.store(false, std::memory_order_release);
    mForceHideHud.store(false, std::memory_order_release);
    {
        // Fence installers that observed !mStopping, then release feature locks
        // before waiting for any in-flight detour that might need them.
        std::scoped_lock lock(
            mLifecycleMutex,
            mHudVisibilityMutex,
            mBgfxResizeMutex,
            mContainerKeepOpenMutex,
            mOfflineRenderTimeMutex,
            mSolidSkyMutex,
            mExportClockMutex,
            mRenderChunkMutex,
            mFmodNrtMutex,
            mEntityRenderMutex
        );
        mUpdateHooked.store(false, std::memory_order_release);
        mLevelTickHooked.store(false, std::memory_order_release);
        mClientInstanceOnTickHooked.store(false, std::memory_order_release);
        mLoopbackSendHooked.store(false, std::memory_order_release);
        mMscTickHooked.store(false, std::memory_order_release);
        mSmscTickHooked.store(false, std::memory_order_release);
        mServerSubTickHooked.store(false, std::memory_order_release);
        mCreatePacketHooked.store(false, std::memory_order_release);
        mOptionsGetHideHudHooked.store(false, std::memory_order_release);
        mScHandleEventHooked.store(false, std::memory_order_release);
        mc::setStartMenuEventReady(false);
        mScBindHooked.store(false, std::memory_order_release);
        mHscTickHooked.store(false, std::memory_order_release);
        mHookOwner->mHscShowSurvivalUiHooked.store(false, std::memory_order_release);
        mHookOwner->mActorIsSpectatorHooked.store(false, std::memory_order_release);
        mLrcCameraPosUpdaterHooked.store(false, std::memory_order_release);
        presentationHooks.setup = presentationHooks.hands = presentationHooks.particle = false;
        presentationHooks.itemInHandRendererTickHooked = false;
        presentationHooks.particleRenderHooked = false;
        for (auto& installed : presentationHooks.particleRenderInstalled) installed = false;
        presentationHooks.frame = presentationHooks.renderLevel = presentationHooks.alpha = false;
        presentationHooks.reset();
        mGameRendererRenderCurrentFrameHooked = false;
        mParticleEngineTickHooked = false;
        mLrpGetFovHooked.store(false, std::memory_order_release);
        mHookOwner->lrpGetFovWithoutGameplayHooked.store(false, std::memory_order_release);
        mHookOwner->playerIsScopingHooked.store(false, std::memory_order_release);
        mHookOwner->actorHasEffectHooked.store(false, std::memory_order_release);
        mHookOwner->actorGetEffectHooked.store(false, std::memory_order_release);
        mHookOwner->vanillaOffsetGetCameraPosHooked.store(false, std::memory_order_release);
        mHookOwner->actorIsOnFireHooked.store(false, std::memory_order_release);
        mHookOwner->itemInHandRendererOverlayHooked.store(false, std::memory_order_release);
        mHookOwner->togglePerspectiveHooked.store(false, std::memory_order_release);
        mHookOwner->vanillaCameraApiTryGetPortalDataHooked.store(false, std::memory_order_release);
        mHookOwner->hudVignetteRendererRenderHooked.store(false, std::memory_order_release);
        mDimensionGetTimeOfDayHooked.store(false, std::memory_order_release);
        mLrpTickRainHooked.store(false, std::memory_order_release);
        mTheEndDimensionTickHooked.store(false, std::memory_order_release);
        mSsfLoadFromMemoryHooked.store(false, std::memory_order_release);
        mSsfPlayAtHooked.store(false, std::memory_order_release);
        mNativeUiHooked.store(false, std::memory_order_release);
        mPauseScreenSeen.store(false, std::memory_order_release);
        mPauseControlsBound.store(false, std::memory_order_release);
        mHasWorldLaunchHooks.store(false, std::memory_order_release);
        mHasPacketReplayHooks.store(false, std::memory_order_release);
        mNameTagHooked.store(false, std::memory_order_release);
        mBgfxGlContextResizeHooked.store(false, std::memory_order_release);
        mBgfxResizeHooked.store(false, std::memory_order_release);
        mHookOwner->oreUiRouterPushRouteHooked.store(false, std::memory_order_release);
        mHookOwner->openPauseMenuHooked.store(false, std::memory_order_release);
        mHookOwner->appPlatformGetFocusStateHooked.store(false, std::memory_order_release);
    }
    if (!mHookOwner->tryUnhook()) {
        playback::log::error(
            game::activeContext(),
            "AndroidGameRuntime: trampoline drain or unhook failed; retaining hooks for retry"
        );
        return false;
    }
    if (!waitForActiveDetours()) {
        playback::log::error(
            game::activeContext(),
            "AndroidGameRuntime: detour drain timed out; retaining runtime state for shutdown retry"
        );
        return false;
    }

    clearDimensionRuntime(true);
    releaseCapturedItemRegistry();
    gInterruptionUiVisible.store(false, std::memory_order_release);
    gInterruptionGameInputCaptured.store(false, std::memory_order_release);
    mInGameUpdate.store(false, std::memory_order_release);
    mLoggedItemRegistryCapture.store(false, std::memory_order_release);
    cancelAndroidGameAnchorsPrefetch();
    mLoggedFirstSubChunkReqBytes.store(false, std::memory_order_release);
    {
        std::lock_guard lock(mPendingSubChunkRequestsMutex);
        mPendingSubChunkRequests.clear();
    }
    clearCameraOverride(nullptr, game::ClearCameraMode::RestoreAndCancel);
    {
        std::lock_guard lock(mRayMutex);
        mPendingRay.reset();
        mCachedClipDistance.reset();
    }
    clearBlockPickState();
    releaseContainerKeepOpen();
    releaseOfflineRenderTimeHooks();
    (void)setSeekFreezeEnabled(false);
    setSeekFreezeInputProvider({});
    (void)setExportClockHooksEnabled(false);
    (void)setSolidSkyEnabled(false);
    (void)setRenderChunkHooksEnabled(false);
    (void)setFmodNrtHooksEnabled(false);
    (void)setEntityRenderHooksEnabled(false);
    setExportSubjectProvider({});
    setAppliedReplayTickProvider({});
    clearEntityVisibility();

    {
        std::lock_guard lock(mBgfxResizeMutex);
        mExportRenderWidth.store(0u, std::memory_order_release);
        mExportRenderHeight.store(0u, std::memory_order_release);
        mExportFboReleasePending.store(false, std::memory_order_release);
        mExportRestoreSuppressFrames.store(0, std::memory_order_release);
        mSuppressGlContextResize.store(false, std::memory_order_release);
        clearOrigPtr(mOrigBgfxGlSubmit);
        clearOrigPtr(mOrigBgfxGlContextResize);
    }
    setMemorySoundRecordCallback({});

    {
        std::lock_guard clock(mTickCallbackMutex);
        mTickCallback         = {};
        mClientUpdateCallback = {};
    }

    {
        std::lock_guard plock(mPacketRecordCallbackMutex);
        mPacketRecordCallback = {};
    }

    {
        std::lock_guard wlock(mWorldExitCallbackMutex);
        mWorldExitCallback = {};
    }

    {
        std::lock_guard elock(mWorldEntitiesProviderMutex);
        mWorldEntitiesProvider = {};
    }

    setNativeUiCallbacks({});

    clearCapturedNetworkState();

    {
        std::lock_guard lock(mLifecycleMutex);
        if (mStopping.load(std::memory_order_acquire)) {
            clearOrigPtr(mOrigUpdate);
            clearOrigPtr(mOrigLevelTick);
            clearOrigPtr(mOrigServerLevelSubTick);
            clearOrigPtr(mOrigLoopbackSend);
            clearOrigPtr(mOrigMscTick);
            clearOrigPtr(mOrigSmscTick);
            clearOrigPtr(mOrigCreatePacket);
            clearOrigPtr(mOrigOptionsGetHideHud);
            clearOrigPtr(mOrigHudTouchControlsVisible);
            clearOrigPtr(mOrigScHandleEvent);
            clearOrigPtr(mOrigScBind4);
            clearOrigPtr(mOrigHscTick);
            clearOrigPtr(mHookOwner->mOrigHscShowSurvivalUi);
            clearOrigPtr(mHookOwner->mOrigActorIsSpectator);
            clearOrigPtr(mOrigLrcCameraPosUpdater);
            clearOrigPtr(mOrigLrpGetFov);
            clearOrigPtr(mHookOwner->origLrpGetFovWithoutGameplay);
            clearOrigPtr(mHookOwner->origPlayerIsScoping);
            clearOrigPtr(mHookOwner->origActorHasEffect);
            clearOrigPtr(mHookOwner->origActorGetEffect);
            clearOrigPtr(mHookOwner->origItemInHandRendererOverlay);
            clearOrigPtr(mHookOwner->origTogglePerspective);
            clearOrigPtr(mHookOwner->origVanillaCameraApiTryGetPortalData);
            clearOrigPtr(mHookOwner->origHudVignetteRendererRender);
            clearOrigPtr(mOrigDimensionGetTimeOfDay);
            clearOrigPtr(mOrigLrpTickRain);
            clearOrigPtr(mOrigTheEndDimensionTick);
            clearOrigPtr(mOrigSsfLoadFromMemory);
            clearOrigPtr(mOrigSsfPlayAt);
            clearOrigPtr(mOrigExtractRenderTextObjects);
            clearOrigPtr(mOrigSceneClearPassCreate);
            clearOrigPtr(mOrigLrcRenderSky);
            clearOrigPtr(mOrigLrcRenderClouds);
            clearOrigPtr(mOrigMcUpdateGraphics);
            clearOrigPtr(mOrigTimerAdvanceTime);
            clearOrigPtr(mOrigClientInstanceOnTick);
            clearOrigPtr(presentationHooks.mOrigItemInHandRendererTick);
            clearOrigPtr(mOrigGameRendererRenderCurrentFrame);
            clearOrigPtr(mOrigRenderChunkEndRebuild);
            clearOrigPtr(mOrigSsfUpdate);
            clearOrigPtr(mOrigSsfUpdateThunk);
            clearOrigPtr(mOrigSsfStreamPause);
            clearOrigPtr(mOrigActorRenderDispatcherRender6);
            clearOrigPtr(mOrigActorRenderDispatcherRender5);
            clearOrigPtr(mOrigActorRenderDispatcherRender3);
            mGameRenderer.store(nullptr, std::memory_order_release);
            mSoundSystemFmod.store(nullptr, std::memory_order_release);
            mFmodSystem.store(nullptr, std::memory_order_release);
            mRenderChunkRebuildCount.store(0u, std::memory_order_release);
            mUpdateGraphicsDepth.store(0, std::memory_order_release);
            {
                std::lock_guard throttleLock(mExportThrottleMutex);
                mSavedExportThrottling = SavedExportThrottling{};
            }
            mMcNewFn.store(nullptr, std::memory_order_release);
            mMcDeleteFn.store(nullptr, std::memory_order_release);
            mInjectingPacket.store(nullptr, std::memory_order_release);
            mGameThreadId.store(std::thread::id{}, std::memory_order_release);
            mInGameUpdate.store(false, std::memory_order_release);
            mInClientInstanceUpdate.store(false, std::memory_order_release);
            mInWorld.store(false, std::memory_order_release);
            mInServer.store(false, std::memory_order_release);
            mIsLeaveGameDone.store(true, std::memory_order_release);
            mWorldsPathCaptured.store(false, std::memory_order_release);
            mClientInstance.store(nullptr, std::memory_order_release);
            game::activeContext().clientInstance.store(nullptr);
            mLocalDimensionId.store(-1, std::memory_order_release);
            mLocalGameType.store(-1, std::memory_order_release);
            setLevelDefaultGameType(-1);
            setReplayDefaultGameType(0);
            mLocalDimensionReadLatch.reset();
            mLoggedDimensionId.store(false, std::memory_order_release);
            mLoggedDimensionProbe.store(false, std::memory_order_release);
            mLoggedDimensionProbeBase = false;
            mDimensionProbeLogTick    = 0;
            mDimensionTransitionScreen.store(false, std::memory_order_release);
            mScreenModel.store(nullptr, std::memory_order_release);
            mPacketsSinceTick.store(0u, std::memory_order_release);
            mInjectReadFailCount.store(0u, std::memory_order_release);
            mCiSceneStackOff = -1;
            setCachedSceneStackOffsets(-1, -1);
            mAnchors         = AndroidGameAnchors{};
            mDetourAnchors   = AndroidGameAnchors{};
            mInitialized     = false;
        }
    }

    {
        std::lock_guard poseLock(mPoseMutex);
        mLivePose = AndroidLivePose{};
    }
    {
        std::lock_guard camLock(mCameraProjectionMutex);
        mRendererCameraState.reset();
        mProjectionQueue.reset();
    }
    mLastEffectiveFov.store(core::camera::kDefaultCameraFov, std::memory_order_release);
    {
        std::lock_guard slock(mScreenMutex);
        mTopScreen.clear();
        mTopScreenFlags.store(0, std::memory_order_release);
    }
    {
        std::lock_guard wlock(mWorldsPathMutex);
        mWorldsBasePath.clear();
    }
    return true;
}

bool AndroidGameRuntime::isInitialized() const {
    std::lock_guard lock(mLifecycleMutex);
    return mInitialized;
}

bool AndroidGameRuntime::isStopping() const { return mStopping.load(std::memory_order_acquire); }

bool AndroidGameRuntime::isMcUpdateGraphicsHooked() const {
    return mMcUpdateGraphicsHooked.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::hasRetainedState() const noexcept {
    if (hasPendingExportViewportRestore() || mActiveDetours.load() || gDispatch.active.load()) return true;
    std::unique_lock packs(mResourcePackMutex, std::try_to_lock);
    if (!packs || mPackOwnership || !mActivePackMountDir.empty()) return true;
    std::lock_guard lock(gDispatch.mutex);
    return gDispatch.installed || gDispatch.leases || gDispatch.active.load() || mActiveDetours.load();
}

bool AndroidGameRuntime::waitForActiveDetours(int timeoutMs) const noexcept {
    auto idle = [this] { return !mActiveDetours.load() && !gDispatch.active.load(); };
    if (idle()) return true;
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (idle()) {
            return std::chrono::steady_clock::now() < deadline;
        }
    }
    return false;
}

void AndroidGameRuntime::setTickCallback(TickCallback cb) {
    std::lock_guard lock(mTickCallbackMutex);
    mTickCallback = std::move(cb);
}

void AndroidGameRuntime::setClientUpdateCallback(std::function<void()> cb) {
    std::lock_guard lock(mTickCallbackMutex);
    mClientUpdateCallback = std::move(cb);
}

bool AndroidGameRuntime::setMemorySoundRecordCallback(MemorySoundRecordCallback cb) {
    std::lock_guard lock(mMemorySoundRecordMutex);
    if (cb && (mStopping.load() || !mSsfLoadFromMemoryHooked.load() || !mSsfPlayAtHooked.load()
               || !loadOrigPtr(mOrigSsfLoadFromMemory) || !loadOrigPtr(mOrigSsfPlayAt))) return false;
    mPendingMemorySounds.clear();
    mMemorySoundRecordCallback.swap(cb);
    return true;
}

void AndroidGameRuntime::setWorldExitCallback(WorldExitCallback cb) {
    std::lock_guard lock(mWorldExitCallbackMutex);
    mWorldExitCallback = std::move(cb);
}

AndroidRuntimeStatus AndroidGameRuntime::status() const {
    AndroidRuntimeStatus out;
    {
        std::lock_guard lock(mLifecycleMutex);
        out.anchorsResolved = mAnchors.mcpeFound;
        out.majorLine       = mAnchors.majorLine;
        out.buildIdHex      = mAnchors.buildIdHex;
        out.anchorResolveMs = mAnchors.resolveMs;
    }
    out.updateHooked                = mUpdateHooked.load(std::memory_order_acquire);
    out.levelTickHooked             = mLevelTickHooked.load(std::memory_order_acquire);
    out.packetHooked                = mLoopbackSendHooked.load(std::memory_order_acquire);
    out.mscTickHooked               = mMscTickHooked.load(std::memory_order_acquire);
    out.serverSubTickHooked         = mServerSubTickHooked.load(std::memory_order_acquire);
    out.createPacketHooked          = mCreatePacketHooked.load(std::memory_order_acquire);
    out.optionsGetHideHudHooked     = mOptionsGetHideHudHooked.load(std::memory_order_acquire);
    out.scHandleEventHooked         = mScHandleEventHooked.load(std::memory_order_acquire);
    out.scBindHooked                = mScBindHooked.load(std::memory_order_acquire);
    out.hscTickHooked               = mHscTickHooked.load(std::memory_order_acquire);
    out.dimensionGetTimeOfDayHooked = mDimensionGetTimeOfDayHooked.load(std::memory_order_acquire);
    out.lrpTickRainHooked           = mLrpTickRainHooked.load(std::memory_order_acquire);
    out.theEndDimensionTickHooked   = mTheEndDimensionTickHooked.load(std::memory_order_acquire);
    out.solidSkyHooked              = mSolidSkyHooked.load(std::memory_order_acquire);
    out.exportClockHooked           = mExportClockHooked.load(std::memory_order_acquire);
    out.bgfxExportResizeHooked      = mBgfxResizeHooked.load(std::memory_order_acquire);
    out.renderChunkHooked           = mRenderChunkHooked.load(std::memory_order_acquire);
    out.fmodNrtHooked               = isFmodNrtHooksInstalled();
    out.entityRenderHooked          = isEntityRenderHooksInstalled();
    out.resourcePackRepoReady       = areResourcePacksReady();
    out.nativeUiHooked              = mNativeUiHooked.load(std::memory_order_acquire);
    out.hasClient                   = isSanePtr(mClientInstance.load(std::memory_order_acquire));
    out.hasScreenModel              = isSanePtr(mScreenModel.load(std::memory_order_acquire));
    out.worldLaunchReady            = canLaunchReplayWorld();
    out.inWorld                     = mInWorld.load(std::memory_order_acquire);
    out.topScreen                   = currentTopScreen();
    out.updateTicks                 = mUpdateTicks.load(std::memory_order_relaxed);
    out.levelTicks                  = mLevelTicks.load(std::memory_order_relaxed);
    out.observedPackets             = mObservedPackets.load(std::memory_order_relaxed);
    return out;
}

void AndroidGameRuntime::setInterruptionInputState(bool uiVisible, bool gameInputCaptured) noexcept {
    gInterruptionUiVisible.store(uiVisible, std::memory_order_release);
    gInterruptionGameInputCaptured.store(gameInputCaptured, std::memory_order_release);
}

void AndroidGameRuntime::allowNextPauseMenu() noexcept {
    gInterruptionPolicy.allowNextPauseMenu(isExportActiveNow());
}

void AndroidGameRuntime::clearAllowNextPauseMenu() noexcept {
    gInterruptionPolicy.clearAllowNextPauseMenu();
}

void AndroidGameRuntime::requestNativePauseMenuOpen() noexcept {
    gInterruptionPolicy.requestNativePauseMenuOpen(isExportActiveNow());
}

void AndroidGameRuntime::flushPendingNativePauseMenu(void* ci) noexcept {
    bool const exportActive = isExportActiveNow();
    if (!gInterruptionPolicy.takePendingNativePauseMenu(exportActive)) return;
    if (!isSanePtr(ci) || mStopping.load(std::memory_order_acquire)) return;

    bool const  hasLevel    = isSanePtr(mClientLevel.load(std::memory_order_acquire));
    bool const  worldActive = mInWorld.load(std::memory_order_acquire);
    std::string topScreen;
    try {
        topScreen = currentTopScreen();
    } catch (...) {
        return;
    }
    bool const loadingScreen = isDimensionTransitionScreenVisible() || topScreen == "progress_screen"
                            || topScreen == "world_loading_progress_screen";
    if (!core::ui::InterruptionPolicy::shouldOpenPendingPause(
            exportActive, loadingScreen, hasLevel, worldActive, topScreen
        )) {
        return;
    }

    void* const rawInvoke = mHookOwner ? loadOrigPtr(mHookOwner->origOpenPauseMenu) : nullptr;
    auto const  invokeFn  = reinterpret_cast<OpenPauseMenuInvokeFn>(
        rawInvoke ? rawInvoke
                  : (isCodePtrInImage(mDetourAnchors.openPauseMenuVa, mDetourAnchors)
                         ? reinterpret_cast<void*>(mc::stripTag(mDetourAnchors.openPauseMenuVa))
                         : nullptr)
    );
    if (!invokeFn) return;

    struct AllowPauseGuard {
        explicit AllowPauseGuard(AndroidGameRuntime& runtime) noexcept { runtime.allowNextPauseMenu(); }
        ~AllowPauseGuard() noexcept { gInterruptionPolicy.clearAllowFlagOnly(); }
    } guard(*this);

    if (isExportActiveNow()) return;
    try {
        invokeFn(nullptr, ci);
    } catch (...) {
        try {
            playback::log::warn(game::activeContext(), "AndroidGameRuntime: openPauseMenu invocation threw");
        } catch (...) {}
    }
}

void AndroidGameRuntime::applyExportEcoMode(bool active) noexcept {
    if (!active && !gEcoModeController.isSuspended()) return;
    if (mStopping.load(std::memory_order_acquire)) return;
    if (!isOnGameThread()) {
        try {
            enqueueGameThreadCallback([this, active] { applyExportEcoMode(active); });
        } catch (...) {}
        return;
    }
    void* const ci = mClientInstance.load(std::memory_order_acquire);
    if (!isSanePtr(ci)) return;
    AndroidEcoModePort port(ci, mDetourAnchors);
    gEcoModeController.apply(active, port, true);
}

void AndroidGameRuntime::recoverEcoModeAfterInterruptedExport() noexcept {
    if (gEcoModeController.isRecoveryChecked()) return;
    void* const ci = mClientInstance.load(std::memory_order_acquire);
    if (!isSanePtr(ci) || mStopping.load(std::memory_order_acquire)) return;
    AndroidEcoModePort port(ci, mDetourAnchors);
    gEcoModeController.recoverInterrupted(port, true);
}

bool AndroidGameRuntime::hasIdleGuardHooks() const noexcept {
    return mHookOwner && mHookOwner->oreUiRouterPushRouteHooked.load(std::memory_order_acquire)
        && mHookOwner->openPauseMenuHooked.load(std::memory_order_acquire)
        && mHookOwner->appPlatformGetFocusStateHooked.load(std::memory_order_acquire);
}

AndroidGameAnchors const& AndroidGameRuntime::anchors() const noexcept { return mAnchors; }

} // namespace playback::platform::android
