#include "playback/platform/android/runtime/AndroidGameRuntime.h"

#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/RuntimeInternal.h"
#include "playback/platform/android/mc/WorldConfiguration.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/platform/android/mc/TerrainReconstruction.h"
#include "playback/ports/PlatformHost.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace playback::platform::android {

using namespace detail;

namespace {
// Reads and dispatches can interleave across threads. Never hold this mutex across a native call.
struct PacketReads {
    std::mutex                                         mutex;
    std::unordered_map<void const*, ReadPacketCapture> entries;
    std::deque<void const*>                            fifo;

    ReadPacketCapture take(void const* pkt) {
        std::lock_guard lock(mutex);
        auto            node = entries.extract(pkt);
        if (node.empty()) return {};
        std::erase(fifo, pkt);
        return std::move(node.mapped());
    }
};
auto& packetReads = *new PacketReads;
} // namespace

namespace detail {
void storePacketRead(void const* pkt, ReadPacketCapture read) {
    auto&           cache = packetReads;
    std::lock_guard lock(cache.mutex);
    if (cache.entries.erase(pkt)) std::erase(cache.fifo, pkt);
    if (!read.valid && !read.decodedWithoutCapture) return;
    if (cache.fifo.size() >= 64) {
        cache.entries.erase(cache.fifo.front());
        cache.fifo.pop_front();
    }
    cache.fifo.push_back(pkt);
    cache.entries.emplace(pkt, std::move(read));
}
} // namespace detail

void AndroidGameRuntime::setPacketRecordCallback(PacketRecordCallback cb) {
    std::lock_guard lock(mPacketRecordCallbackMutex);
    mPacketRecordCallback = std::move(cb);
}

void AndroidGameRuntime::setRecordingPacketsActive(bool active) {
    mRecordingPacketsActive.store(active, std::memory_order_release);
}

void AndroidGameRuntime::setReplayIsolation(bool active, bool worldJoined, bool suppressServerSubTick) {
    bool const wasActive = mReplayIsolationActive.load(std::memory_order_acquire);
    if (!active) {
        mReplayIsolationActive.store(false, std::memory_order_release);
        mReplayWorldJoined.store(false, std::memory_order_release);
        mSuppressServerSubTick.store(false, std::memory_order_release);
        mSubChunkRequestCount.store(0u, std::memory_order_release);
        mDroppedLocalFullChunkCount.store(0u, std::memory_order_release);
        mLoggedFirstInjectFullChunk.store(false, std::memory_order_release);
        mLoggedFirstInjectSubChunk.store(false, std::memory_order_release);
        mLoggedFirstSubChunkReqBytes.store(false, std::memory_order_release);
        {
            std::lock_guard lock(mPendingSubChunkRequestsMutex);
            mPendingSubChunkRequests.clear();
        }
        return;
    }
    if (!wasActive) {
        mSubChunkRequestCount.store(0u, std::memory_order_release);
        mDroppedLocalFullChunkCount.store(0u, std::memory_order_release);
        mLoggedFirstInjectFullChunk.store(false, std::memory_order_release);
        mLoggedFirstInjectSubChunk.store(false, std::memory_order_release);
        mLoggedFirstSubChunkReqBytes.store(false, std::memory_order_release);
        {
            std::lock_guard lock(mPendingSubChunkRequestsMutex);
            mPendingSubChunkRequests.clear();
        }
    }
    mReplayWorldJoined.store(worldJoined, std::memory_order_release);
    mSuppressServerSubTick.store(suppressServerSubTick, std::memory_order_release);
    mReplayIsolationActive.store(true, std::memory_order_release);
}

std::vector<std::string> AndroidGameRuntime::takePendingSubChunkRequests() {
    std::vector<std::string> out;
    std::lock_guard          lock(mPendingSubChunkRequestsMutex);
    out.swap(mPendingSubChunkRequests);
    return out;
}

bool AndroidGameRuntime::isPacketCaptureReady() const noexcept {
    return mHasPacketReplayHooks.load(std::memory_order_acquire) && mCreatePacketHooked.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::hasRegistryBinding() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mDetourAnchors.hasRegistryAnchors() && isPacketCaptureReady();
}

std::optional<game::SerializedPacketData> AndroidGameRuntime::latestStartGamePacket() const {
    std::lock_guard lock(mConfigPacketCacheMutex);
    return mLatestStartGamePacket;
}

std::optional<game::SerializedPacketData> AndroidGameRuntime::latestItemRegistryPacket() const {
    std::lock_guard lock(mConfigPacketCacheMutex);
    return mLatestItemRegistryPacket;
}

std::optional<game::SerializedPacketData> AndroidGameRuntime::latestDimensionDataPacket() const {
    std::lock_guard lock(mConfigPacketCacheMutex);
    return mLatestDimensionDataPacket;
}

bool AndroidGameRuntime::applyDimensionDataPacketOnGameThread(std::string_view payload) {
    if (!isOnGameThread() || !hasDimensionProfileBinding() || !isPacketReplayReady()) return false;
    std::vector<mc::DimensionProfile> profiles;
    return mc::parseDimensionDataPacket(payload, profiles)
        && injectPacketOnGameThread(core::protocol::PacketIds::DimensionDataPacket, payload);
}

bool AndroidGameRuntime::isPacketReplayReady() const noexcept {
    return isPacketCaptureReady() && isSanePtr(mClientNetworkHandler.load(std::memory_order_acquire))
        && mHasServerNetId.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::isPacketCodecReady() const noexcept {
    auto const& a = mDetourAnchors;
    return !mStopping.load(std::memory_order_acquire) && a.packets.hasAllPacketLayouts()
        && isSaneAddr(a.vtableBinaryStream) && isSaneAddr(a.vtableReadOnlyBinaryStream) && a.packetGetIdSlot >= 0
        && a.packetReadSlot >= 0 && a.packetWriteSlot >= 0
        && (loadOrigPtr(mOrigCreatePacket) != nullptr || isCodePtrInImage(a.mcPacketsCreatePacketVa, a));
}

AndroidGameRuntime::RawSharedPtr AndroidGameRuntime::createNativePacket(uint16_t packetId) const noexcept {
    TrampolineLease lease;
    if (mStopping.load(std::memory_order_acquire)) return {};
    auto const& a      = mDetourAnchors;
    auto        create = reinterpret_cast<CreatePacketFn>(loadOrigPtr(mOrigCreatePacket));
    if (!create) {
        if (!isCodePtrInImage(a.mcPacketsCreatePacketVa, a)) return {};
        create = reinterpret_cast<CreatePacketFn>(mc::stripTag(a.mcPacketsCreatePacketVa));
    }
    auto sp = create(static_cast<int>(packetId));
    if (getPacketId(sp.ptr, a) != static_cast<int>(packetId)) {
        releaseMcSharedPtr(sp);
        return {};
    }
    return sp;
}

void AndroidGameRuntime::releaseNativeSharedPtr(RawSharedPtr& sp) noexcept { releaseMcSharedPtr(sp); }

namespace {
// AAPCS64 passes the result storage in x8. Weak ownership is released explicitly via MC.
struct McWeakPtrSret {
    void* ptr{nullptr};
    void* ctrl{nullptr};
    ~McWeakPtrSret() noexcept {}
};
static_assert(sizeof(McWeakPtrSret) == 16 && !std::is_trivially_destructible_v<McWeakPtrSret>);

bool isLiveItemRegistry(void* ptr, void* ctrl) noexcept {
    if (!isSanePtr(ptr) || !isSanePtr(ctrl)) return false;
    // libc++ stores the strong count minus one after the control block's vptr.
    auto const* owners = reinterpret_cast<int64_t const*>(static_cast<uint8_t*>(ctrl) + 8);
    return __atomic_load_n(owners, __ATOMIC_ACQUIRE) >= 0;
}

void releaseRegistryWeak(void* ctrl, uintptr_t releaseVa) noexcept {
    if (isSanePtr(ctrl)) reinterpret_cast<void (*)(void*)>(mc::stripTag(releaseVa))(ctrl);
}
} // namespace

void AndroidGameRuntime::captureItemRegistryOnGameThread() noexcept {
    auto const& a = mDetourAnchors;
    if (!a.hasItemRegistryScopeAnchors()) return;
    auto const weak       = reinterpret_cast<McWeakPtrSret (*)()>(mc::stripTag(a.itemRegistryGetVa))();
    void*      release    = weak.ctrl;
    bool       logCapture = false;
    if (isLiveItemRegistry(weak.ptr, weak.ctrl)) {
        std::lock_guard lock(mItemRegistryMutex);
        if (!mStopping.load(std::memory_order_acquire)) {
            auto& current = mCapturedItemRegistry;
            if (current.ptr != weak.ptr || current.ctrl != weak.ctrl) {
                release = current.ctrl;
                current = {weak.ptr, weak.ctrl};
            }
            logCapture = !mLoggedItemRegistryCapture.exchange(true, std::memory_order_relaxed);
        }
    }
    releaseRegistryWeak(release, a.weakPtrReleaseWeakVa);
    if (logCapture) ports::logInfo("AndroidGameRuntime: captured ItemRegistry on game thread");
}

void AndroidGameRuntime::releaseCapturedItemRegistry() noexcept {
    RawWeakPtr old;
    {
        std::lock_guard lock(mItemRegistryMutex);
        old = std::exchange(mCapturedItemRegistry, RawWeakPtr{});
    }
    releaseRegistryWeak(old.ctrl, mDetourAnchors.weakPtrReleaseWeakVa);
}

class AndroidGameRuntime::ScopedCapturedItemRegistry {
public:
    explicit ScopedCapturedItemRegistry(AndroidGameRuntime const& runtime) noexcept {
        if (runtime.isOnGameThread() && runtime.mInGameUpdate.load(std::memory_order_acquire)) return;
        std::lock_guard lock(runtime.mItemRegistryMutex);
        auto const&     weak = runtime.mCapturedItemRegistry;
        if (!isLiveItemRegistry(weak.ptr, weak.ctrl)) return;
        auto const& a = runtime.mDetourAnchors;
        using Ctor    = void (*)(void*, RawWeakPtr const*);
        reinterpret_cast<Ctor>(mc::stripTag(a.scopedItemRegistryCtorVa))(mScopeBuf, &weak);
        mDtor = reinterpret_cast<void (*)(void*)>(mc::stripTag(a.scopedItemRegistryDtorVa));
    }
    ScopedCapturedItemRegistry(ScopedCapturedItemRegistry const&)            = delete;
    ScopedCapturedItemRegistry& operator=(ScopedCapturedItemRegistry const&) = delete;
    ~ScopedCapturedItemRegistry() noexcept {
        if (mDtor) mDtor(mScopeBuf);
    }

private:
    alignas(8) uint8_t mScopeBuf[0x18]{};
    void (*mDtor)(void*){nullptr};
};

bool AndroidGameRuntime::readNativePacket(void* pkt, std::string_view payload) const noexcept {
    ScopedCapturedItemRegistry registry(*this);
    auto const&                a = mDetourAnchors;
    if (mStopping.load(std::memory_order_acquire) || !isSaneAddr(a.vtableReadOnlyBinaryStream)) return false;
    auto const readFnVa = resolveInstanceVtableFn(pkt, a.packetReadSlot, 0, a);
    if (!readFnVa) return false;
    McReadOnlyBinaryStream robs{};
    robs.vptr           = mc::stripTag(a.vtableReadOnlyBinaryStream);
    robs.mView          = payload.empty() ? std::string_view("", 0) : payload;
    RawResult const res = reinterpret_cast<PacketReadFn>(readFnVa)(pkt, &robs);
    return ((res.bytes[0x40] & 1u) != 0u) && !robs.mHasOverflowed && robs.mReadPointer == payload.size();
}

std::string AndroidGameRuntime::writeNativePacket(void const* pkt) const {
    ScopedCapturedItemRegistry registry(*this);
    return serializePacket(pkt, mDetourAnchors, mMcDeleteFn.load(std::memory_order_acquire));
}

void* AndroidGameRuntime::mcNewFn() const noexcept { return mMcNewFn.load(std::memory_order_acquire); }
void* AndroidGameRuntime::mcDeleteFn() const noexcept { return mMcDeleteFn.load(std::memory_order_acquire); }

bool AndroidGameRuntime::injectPacketOnGameThread(uint16_t packetId, std::string_view payload) {
    TrampolineLease lease;
    if (mStopping.load(std::memory_order_acquire) || !isPacketReplayReady()) {
        return false;
    }

    auto origCreatePacket = reinterpret_cast<CreatePacketFn>(loadOrigPtr(mOrigCreatePacket));
    if (!origCreatePacket) {
        return false;
    }

    void*                                        clientNetHandler = nullptr;
    std::array<uint8_t, kNetworkIdentifierBytes> netIdBuf{};
    {
        std::lock_guard lock(mNetCaptureMutex);
        if (!mHasServerNetId.load(std::memory_order_acquire)) {
            return false;
        }
        clientNetHandler = mClientNetworkHandler.load(std::memory_order_acquire);
        if (!isSanePtr(clientNetHandler)) {
            return false;
        }
        netIdBuf = mCapturedServerNetId;
    }

    AndroidGameAnchors const& a = mDetourAnchors;
    if (a.packetHandlerOff < 0 || a.packetReadSlot < 0 || a.dispatcherHandleSlot < 0
        || !isSaneAddr(a.vtableReadOnlyBinaryStream)) {
        return false;
    }

    ScopedMcSharedPtr pktGuard(origCreatePacket(static_cast<int>(packetId)));
    void*             pkt = pktGuard.sp.ptr;
    if (!isSanePtr(pkt)) {
        return false;
    }

    void const* origHandler = readField<void const*>(pkt, a.packetHandlerOff);
    if (!isSanePtr(origHandler)) {
        return false;
    }
    if (readField<void const*>(origHandler, 0) == static_cast<void const*>(kProxyDispatcherVtable)) {
        auto const* proxy = static_cast<ProxyDispatcher const*>(origHandler);
        origHandler       = proxy->origHandler;
        writeField<void const*>(pkt, a.packetHandlerOff, origHandler);
        if (!isSanePtr(origHandler)) {
            return false;
        }
    }

    uintptr_t const pktVt = readField<uintptr_t>(pkt, 0);
    if (!isSaneAddr(pktVt)) {
        return false;
    }
    uintptr_t const readFnVa =
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(pktVt)), a.packetReadSlot * 8);
    if (!isCodePtrInImage(readFnVa, a)) {
        return false;
    }

    uintptr_t const handlerVt = readField<uintptr_t>(origHandler, 0);
    if (!isSaneAddr(handlerVt)) {
        return false;
    }
    uintptr_t const handleFnVa =
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(handlerVt)), a.dispatcherHandleSlot * 8);
    if (!isCodePtrInImage(handleFnVa, a)) {
        return false;
    }

    McReadOnlyBinaryStream robs{};
    robs.vptr           = mc::stripTag(a.vtableReadOnlyBinaryStream);
    robs.mView          = payload.empty() ? std::string_view("", 0) : payload;
    robs.mReadPointer   = 0;
    robs.mHasOverflowed = false;

    RawResult const res = reinterpret_cast<PacketReadFn>(mc::stripTag(readFnVa))(pkt, &robs);
    bool const readOk   = ((res.bytes[0x40] & 1u) != 0u) && !robs.mHasOverflowed && robs.mReadPointer == payload.size();
    if (packetId == core::protocol::PacketIds::FullChunkData
        && !mLoggedFirstInjectFullChunk.exchange(true, std::memory_order_acq_rel)) {
        if (auto* host = ports::tryPlatformHost()) {
            host->log(
                ports::LogLevel::Info,
                "AndroidGameRuntime: first inject FullChunkData id=" + std::to_string(packetId) + " payload="
                    + std::to_string(payload.size()) + " readOk=" + (readOk ? "true" : "false") + " readPtr="
                    + std::to_string(robs.mReadPointer) + " overflow=" + (robs.mHasOverflowed ? "true" : "false")
            );
        }
    } else if (packetId == core::protocol::PacketIds::SubChunkPacket
               && !mLoggedFirstInjectSubChunk.exchange(true, std::memory_order_acq_rel)) {
        if (auto* host = ports::tryPlatformHost()) {
            host->log(
                ports::LogLevel::Info,
                "AndroidGameRuntime: first inject SubChunkPacket id=" + std::to_string(packetId) + " payload="
                    + std::to_string(payload.size()) + " readOk=" + (readOk ? "true" : "false") + " readPtr="
                    + std::to_string(robs.mReadPointer) + " overflow=" + (robs.mHasOverflowed ? "true" : "false")
            );
        }
    }
    if (!readOk) {
        uint64_t const failCount = mInjectReadFailCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (failCount <= 8u || (failCount % 100u) == 0u) {
            if (auto* host = ports::tryPlatformHost()) {
                host->log(
                    ports::LogLevel::Warn,
                    "AndroidGameRuntime: injectPacket read failed id=" + std::to_string(packetId)
                        + " bytes=" + std::to_string(payload.size()) + " readPtr=" + std::to_string(robs.mReadPointer)
                        + " overflow=" + (robs.mHasOverflowed ? "true" : "false")
                        + " count=" + std::to_string(failCount)
                );
            }
        }
        return false;
    }

    ScopedAtomicPtr injectingGuard(mInjectingPacket, pkt);
    reinterpret_cast<DispatcherHandleFn>(mc::stripTag(handleFnVa))(
        origHandler,
        netIdBuf.data(),
        clientNetHandler,
        &pktGuard.sp
    );
    return true;
}

bool AndroidGameRuntime::injectPacket(uint16_t packetId, std::string_view payload) {
    if (mStopping.load(std::memory_order_acquire) || !isPacketReplayReady()) {
        return false;
    }
    if (std::this_thread::get_id() == mGameThreadId.load(std::memory_order_acquire)
        && mInClientInstanceUpdate.load(std::memory_order_acquire)) {
        return injectPacketOnGameThread(packetId, payload);
    }
    if (!mUpdateHooked.load(std::memory_order_acquire)) {
        return false;
    }
    enqueueGameTask([this, packetId, copy = std::string(payload)](void*) {
        (void)injectPacketOnGameThread(packetId, copy);
    });
    return true;
}

void AndroidGameRuntime::onLoopbackSend(void* sender, void* packet) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!mStopping.load(std::memory_order_acquire)) {
        {
            std::lock_guard lock(mDimensionMutex);
            if (!mStopping.load()) mLoopbackSender = sender;
        }
        mObservedPackets.fetch_add(1u, std::memory_order_relaxed);
        mPacketsSinceTick.fetch_add(1u, std::memory_order_relaxed);

        if (mReplayIsolationActive.load(std::memory_order_acquire) && isSanePtr(packet)) {
            int const rawPacketId = getPacketId(packet, mDetourAnchors);
            if (rawPacketId >= 0 && rawPacketId <= 0xFFFF) {
                auto const packetId = static_cast<uint16_t>(rawPacketId);
                if (packetId == core::protocol::PacketIds::SubChunkRequestPacket) {
                    uint64_t const n         = mSubChunkRequestCount.fetch_add(1u, std::memory_order_acq_rel) + 1u;
                    bool           oversized = false;
                    std::string    payload   = serializePacket(
                        packet,
                        mDetourAnchors,
                        mMcDeleteFn.load(std::memory_order_acquire),
                        &oversized
                    );
                    if (oversized) {
                        warnOversizedPacket(packetId);
                        return;
                    }
                    if (!payload.empty()) {
                        if (!mLoggedFirstSubChunkReqBytes.exchange(true, std::memory_order_acq_rel)) {
                            static constexpr char kHex[]     = "0123456789abcdef";
                            std::size_t const     previewLen = std::min<std::size_t>(payload.size(), 20u);
                            std::string           hexPreview;
                            hexPreview.reserve(previewLen * 3u);
                            for (std::size_t i = 0; i < previewLen; ++i) {
                                if (i > 0) {
                                    hexPreview.push_back(' ');
                                }
                                auto const b = static_cast<uint8_t>(payload[i]);
                                hexPreview.push_back(kHex[(b >> 4) & 0x0Fu]);
                                hexPreview.push_back(kHex[b & 0x0Fu]);
                            }
                            if (auto* host = ports::tryPlatformHost()) {
                                host->log(
                                    ports::LogLevel::Info,
                                    "AndroidGameRuntime: first SubChunkRequestPacket bytes="
                                        + std::to_string(payload.size()) + " head=[" + hexPreview + "]"
                                );
                            }
                        }
                        std::lock_guard lock(mPendingSubChunkRequestsMutex);
                        if (mPendingSubChunkRequests.size() < 256u) {
                            mPendingSubChunkRequests.push_back(std::move(payload));
                        }
                    }
                    if (n <= 5u || (n % 25u) == 0u) {
                        if (auto* host = ports::tryPlatformHost()) {
                            host->log(
                                ports::LogLevel::Info,
                                "AndroidGameRuntime: intercepted SubChunkRequestPacket #" + std::to_string(n)
                                    + " during replay"
                            );
                        }
                    }
                    return;
                }
                if (core::protocol::shouldDropClientToServerPacketDuringReplay(packetId)) {
                    return;
                }
            }
        }
    }

    auto orig = reinterpret_cast<LoopbackSendFn>(loadOrigPtr(mOrigLoopbackSend));
    if (orig) {
        orig(sender, packet);
    }
}

void const* AndroidGameRuntime::getOrCreateProxyDispatcher(void const* origHandler) {
    if (!mProxyRegistry || !isSanePtr(origHandler)) {
        return nullptr;
    }

    {
        std::shared_lock readLock(mProxyRegistry->mutex);
        auto const       it = mProxyRegistry->byOriginal.find(origHandler);
        if (it != mProxyRegistry->byOriginal.end()) {
            return it->second;
        }
    }

    AndroidGameAnchors const& a = mDetourAnchors;
    if (a.packetHandlerOff < 0 || a.dispatcherHandleSlot < 0) {
        return nullptr;
    }
    uintptr_t const vt = readField<uintptr_t>(origHandler, 0);
    if (!isSaneAddr(vt)) {
        return nullptr;
    }
    uintptr_t const handleFnVa =
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(vt)), a.dispatcherHandleSlot * 8);
    if (!isCodePtrInImage(handleFnVa, a)) {
        return nullptr;
    }

    std::unique_lock writeLock(mProxyRegistry->mutex);
    auto const       it = mProxyRegistry->byOriginal.find(origHandler);
    if (it != mProxyRegistry->byOriginal.end()) {
        return it->second;
    }

    ProxyDispatcher& created = mProxyRegistry->storage.emplace_back(
        ProxyDispatcher{
            kProxyDispatcherVtable,
            origHandler,
            reinterpret_cast<DispatcherHandleFn>(mc::stripTag(handleFnVa)),
            a.packetHandlerOff,
        }
    );
    mProxyRegistry->byOriginal.emplace(origHandler, &created);
    return &created;
}

uintptr_t AndroidGameRuntime::getOrCreateProxyPacketVtable(uintptr_t origVtable) {
    auto const& a    = mDetourAnchors;
    int const   slot = a.packetReadWithCtxSlot;
    if (!mProxyRegistry || slot < 0 || slot >= ProxyPacketVtable::kCapacity || !isSaneAddr(origVtable)) return 0;

    auto& registry = *mProxyRegistry;
    {
        std::shared_lock lock(registry.mutex);
        auto const       it = registry.packetByOriginal.find(origVtable);
        if (it != registry.packetByOriginal.end()) return reinterpret_cast<uintptr_t>(it->second->slots);
        if (registry.packetVtables.contains(origVtable)) return 0;
    }

    auto const* origSlots = reinterpret_cast<uintptr_t const*>(mc::stripTag(origVtable));
    int         count     = 0;
    while (count < ProxyPacketVtable::kCapacity && isCodePtrInImage(origSlots[count], a)) ++count;
    if (count <= slot) return 0;

    std::unique_lock lock(registry.mutex);
    auto const       it = registry.packetByOriginal.find(origVtable);
    if (it != registry.packetByOriginal.end()) return reinterpret_cast<uintptr_t>(it->second->slots);

    auto& created             = registry.packetTables.emplace_back();
    created.origVtable        = origVtable;
    created.origReadWithCtxFn = reinterpret_cast<PacketReadWithCtxFn>(mc::stripTag(origSlots[slot]));
    created.offsetToTop       = origSlots[-2];
    created.typeInfo          = origSlots[-1];
    std::copy_n(origSlots, count, created.slots);
    created.slots[slot] = reinterpret_cast<uintptr_t>(&ProxyRegistry::proxyPacketReadWithCtx);
    auto const vt       = reinterpret_cast<uintptr_t>(created.slots);
    registry.packetByOriginal.emplace(origVtable, &created);
    registry.packetVtables.emplace(vt);
    return vt;
}

void AndroidGameRuntime::clearCapturedNetworkState() {
    {
        std::lock_guard lock(packetReads.mutex);
        packetReads.entries.clear();
        packetReads.fifo.clear();
    }
    {
        std::lock_guard lock(mConfigPacketCacheMutex);
        mLatestStartGamePacket.reset();
        mLatestItemRegistryPacket.reset();
        mLatestDimensionDataPacket.reset();
    }
    {
        std::lock_guard lock(mObservedChunksMutex);
        mObservedChunks.clear();
    }
    {
        std::lock_guard lock(mNetCaptureMutex);
        mHasServerNetId.store(false, std::memory_order_release);
        mClientNetworkHandler.store(nullptr, std::memory_order_release);
        mCapturedServerNetId.fill(0);
    }
    clearBlockPickState();
}

AndroidGameRuntime::RawSharedPtr AndroidGameRuntime::onCreatePacket(int packetId) {
    DetourDepthGuard depthGuard(mActiveDetours);

    auto orig = reinterpret_cast<CreatePacketFn>(loadOrigPtr(mOrigCreatePacket));
    if (!orig) {
        return {};
    }

    RawSharedPtr sp = orig(packetId);
    if (mStopping.load(std::memory_order_acquire) || !isSanePtr(sp.ptr)) {
        return sp;
    }

    // A new allocation may reuse the address of an abandoned read.
    packetReads.take(sp.ptr);
    int32_t const handlerOff = mDetourAnchors.packetHandlerOff;
    if (handlerOff < 0) {
        return sp;
    }

    void const* origHandler = readField<void const*>(sp.ptr, handlerOff);
    if (!isSanePtr(origHandler)) {
        return sp;
    }
    if (readField<void const*>(origHandler, 0) == static_cast<void const*>(kProxyDispatcherVtable)) {
        return sp;
    }

    void const* proxy = getOrCreateProxyDispatcher(origHandler);
    if (proxy != nullptr) {
        writeField<void const*>(sp.ptr, handlerOff, proxy);
        // Install even before recording: the reader caches config and chunk packets for late starts.
        if (auto const proxyVt = getOrCreateProxyPacketVtable(readField<uintptr_t>(sp.ptr, 0))) {
            writeField(sp.ptr, 0, proxyVt);
        }
    }
    return sp;
}

void AndroidGameRuntime::onProxyHandle(void const* dispatcher, void const* netId, void* callback, RawSharedPtr* pktSp) {
    DetourDepthGuard depthGuard(mActiveDetours);

    if (!isSanePtr(dispatcher)) {
        return;
    }
    auto const* self = static_cast<ProxyDispatcher const*>(dispatcher);
    void*       pkt  = (isSanePtr(pktSp) && isSanePtr(pktSp->ptr)) ? pktSp->ptr : nullptr;

    // Packets dispatched without a read still have the temporary vtable.
    if (pkt && mProxyRegistry) {
        auto const       vt = readField<uintptr_t>(pkt, 0);
        std::shared_lock lock(mProxyRegistry->mutex);
        if (mProxyRegistry->packetVtables.contains(vt)) {
            if (auto const* proxy = ProxyRegistry::fromSlots(vt)) writeField(pkt, 0, proxy->origVtable);
        }
    }
    auto read = packetReads.take(pkt);

    // Always restore the original handler first so downstream code observes the real singleton.
    if (pkt != nullptr && self->handlerOff >= 0) {
        writeField<void const*>(pkt, self->handlerOff, self->origHandler);
    }

    auto forward = [&]() {
        if (self->origHandleFn != nullptr) {
            self->origHandleFn(self->origHandler, netId, callback, pktSp);
        }
    };

    if (mStopping.load(std::memory_order_acquire) || pkt == nullptr || !isSanePtr(callback)) {
        forward();
        return;
    }

    AndroidGameAnchors const& a        = mDetourAnchors;
    uintptr_t const           cbVtable = readField<uintptr_t>(callback, 0);
    bool const                isClientHandler =
        (a.vtableClientNetworkHandler != 0) && (mc::stripTag(cbVtable) == mc::stripTag(a.vtableClientNetworkHandler));
    if (!isClientHandler) {
        forward();
        return;
    }

    if (isSanePtr(netId)
        && (mClientNetworkHandler.load(std::memory_order_acquire) != callback
            || !mHasServerNetId.load(std::memory_order_acquire))) {
        std::lock_guard lock(mNetCaptureMutex);
        std::memcpy(mCapturedServerNetId.data(), netId, kNetworkIdentifierBytes);
        mClientNetworkHandler.store(callback, std::memory_order_release);
        mHasServerNetId.store(true, std::memory_order_release);
    }

    bool const isInjected = (pkt == mInjectingPacket.load(std::memory_order_acquire));
    bool const isolating  = mReplayIsolationActive.load(std::memory_order_acquire);
    bool const recording  = mRecordingPacketsActive.load(std::memory_order_acquire);

    bool const observeIdentity = a.packets.hasStartGameWorldIdentity();
    if (!isInjected) {
        int const rawPacketId = getPacketId(pkt, a);
        if (rawPacketId >= 0 && rawPacketId <= 0xFFFF) {
            auto const packetId = static_cast<uint16_t>(rawPacketId);

            namespace ids     = core::protocol::PacketIds;
            bool const config = packetId == ids::StartGame || packetId == ids::ItemRegistryPacket
                             || packetId == ids::DimensionDataPacket;
            if (config && read.bytes.empty() && isPacketCodecReady()) {
                read.bytes = writeNativePacket(pkt);
                if (!read.bytes.empty()) {
                    read.valid                 = true;
                    read.oversized             = false;
                    read.decodedWithoutCapture = false;
                }
            }
            if (read.valid && !read.oversized && !read.bytes.empty()) {
                if (config) {
                    game::SerializedPacketData data{packetId, read.bytes, getPacketSerializationMode(pkt, a)};
                    std::lock_guard            lock(mConfigPacketCacheMutex);
                    if (packetId == ids::StartGame) mLatestStartGamePacket = std::move(data);
                    else if (packetId == ids::ItemRegistryPacket) mLatestItemRegistryPacket = std::move(data);
                    else mLatestDimensionDataPacket = std::move(data);
                } else if (packetId == ids::FullChunkData || packetId == ids::SubChunkPacket) {
                    auto const decoded = mc::decodeTerrainPacket(packetId, read.bytes);
                    if (decoded && decoded->summary.dimensionId >= 0) {
                        std::lock_guard lock(mObservedChunksMutex);
                        auto&           columns = mObservedChunks[decoded->summary.dimensionId];
                        for (auto const& [dim, x, z] : decoded->columns) {
                            if (columns.size() >= 4096) break;
                            columns.emplace(x, z);
                        }
                    }
                }
            }

            // StartGame can arrive before recording or replay isolation is enabled.
            if (observeIdentity && packetId == core::protocol::PacketIds::StartGame) {
                auto const*     bytes     = static_cast<uint8_t const*>(pkt);
                auto const      levelId   = viewMcLibcxxString(bytes + a.packets.startGameLevelIdOff);
                auto const      worldName = viewMcLibcxxString(bytes + a.packets.startGameLevelNameOff);
                std::lock_guard lock(mDimensionMutex);
                mObservedLevelId   = levelId.substr(0, 256);
                mObservedWorldName = worldName.substr(0, 256);
            }

            if (isolating) {
                core::protocol::ReplayPacketIsolationContext context;
                context.replayActive                = isolating;
                context.worldJoined                 = mReplayWorldJoined.load(std::memory_order_acquire);
                context.dimensionTransitionPending  = mDimensionTransitionScreen.load(std::memory_order_acquire);
                context.injected                    = isInjected;
                context.filterMovementPackets       = true;
                context.dropLocalServerWorldPackets = true;
                if (core::protocol::decideReplayPacketIsolation(context, packetId)
                    == core::protocol::ReplayPacketIsolation::Drop) {
                    if (packetId == core::protocol::PacketIds::FullChunkData) {
                        uint64_t const n = mDroppedLocalFullChunkCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
                        if (n <= 3u) {
                            if (auto* host = ports::tryPlatformHost()) {
                                host->log(
                                    ports::LogLevel::Info,
                                    "AndroidGameRuntime: dropped local server FullChunkData #" + std::to_string(n)
                                        + " during replay"
                                );
                            }
                        }
                    }
                    return;
                }
            }

            if (recording && !read.decodedWithoutCapture) {
                auto const semantics = packet::describePacketLifecycle(packetId);
                if (semantics.lifecycle != packet::PacketLifecycle::Ignore
                    || packet::isEntityMovementPacket(packetId)) {
                    PacketRecordCallback cb;
                    {
                        std::lock_guard lock(mPacketRecordCallbackMutex);
                        cb = mPacketRecordCallback;
                    }
                    if (cb) {
                        // Decoding can consume recipe state required by write(). Prefer the original wire bytes.
                        if (!read.valid) {
                            read.bytes =
                                serializePacket(pkt, a, mMcDeleteFn.load(std::memory_order_acquire), &read.oversized);
                        }
                        if (read.oversized) {
                            warnOversizedPacket(packetId);
                        } else if (mRecordingPacketsActive.load(std::memory_order_acquire)) {
                            cb(ports::ObservedInboundPacket{
                                packetId,
                                std::move(read.bytes),
                                getPacketSerializationMode(pkt, a),
                            });
                        }
                    }
                }
            }
        }
    }

    forward();
}

} // namespace playback::platform::android
