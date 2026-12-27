#include "playback/platform/android/runtime/AndroidGameRuntime.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/core/replay/BlockOverridePolicy.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/platform/android/drivers/WorldInternal.h"
#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/mc/RuntimeInternal.h"
#include "playback/utils/Log.h"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playback::platform::android {

using namespace detail;

namespace {

// BlockType::mNameInfo layout (verified on 1.26.10.4 and 1.26.66.1):
//   +0x00 mRawName   (HashedString, 0x28B)
//   +0x28 mNamespace (std::string,  0x18B)
//   +0x40 mFullName  (HashedString, 0x28B -> libc++ 24B std::string at +0x48)
constexpr int32_t kBlockTypeFullNameStrDelta = 0x48;
constexpr size_t  kMaxBlockProperties        = 16384u;
constexpr size_t  kMaxBdgListNodes           = 65536u;
constexpr size_t  kMaxBlockPermutations      = 65536u;

using BtrForEachCbFn             = bool (*)(void* ctx, void const* bt);
using BtrForEachBlockTypeFn      = void (*)(void* btr, BtrForEachCbFn cb, void* ctx);
using DigestServerBlockPropsFn   = void (*)(void* bdg, void const* vec);
using BdgRegisterDataDrivenOneFn = void (*)(void* bdg, void* def, bool);
using BlockTypeCreatePermsFn     = void (*)(void* bt, uint32_t updaterVersion);
using BdgInitFromDefOneFn        = void (*)(void* bdg, void* def, void* level);
using BtrFinalizeStorageFn       = void (*)(void* btr);
using BlockPaletteVoidFn         = void (*)(void* palette);
using BlockVoidFn                = void (*)(void* block);
using LevelPtrFn                 = void* (*)(void* level);

struct RegisterOutcome {
    bool        ok{false};
    bool        retryable{false};
    std::string reason;
};

[[nodiscard]] std::optional<int32_t> scanCompoundIntVersion(std::string_view binaryNbt) noexcept {
    constexpr uint8_t kTagEnd      = 0x00u;
    constexpr uint8_t kTagInt      = 0x03u;
    constexpr uint8_t kTagCompound = 0x0au;

    std::string_view cursor = binaryNbt;
    uint8_t          root   = 0;
    std::string_view rootKey;
    if (!core::replay::detail::readLeU8(cursor, root) || root != kTagCompound) return std::nullopt;
    if (!core::replay::detail::readNbtStringPayload(cursor, rootKey)) return std::nullopt;

    while (true) {
        uint8_t          tagType = 0;
        std::string_view key;
        if (!core::replay::detail::readLeU8(cursor, tagType)) return std::nullopt;
        if (tagType == kTagEnd) return std::nullopt;
        if (!core::replay::detail::readNbtStringPayload(cursor, key)) return std::nullopt;
        if (key == "version" && tagType == kTagInt) {
            int32_t ver = 0;
            if (!core::replay::detail::readLeI32(cursor, ver)) return std::nullopt;
            return ver;
        }
        if (!core::replay::detail::skipNbtPayload(cursor, tagType, 1u)) return std::nullopt;
    }
}

[[nodiscard]] std::optional<uint32_t> readBlockUpdaterVersion(
    AndroidGameRuntime&       rt,
    AndroidGameAnchors const& a,
    void const*               block
) noexcept {
    if (!isSanePtr(block) || a.blockSerializationIdOff < 0) return std::nullopt;
    try {
        auto const nbt = game::world::internal::saveCompound(
            rt, static_cast<uint8_t const*>(block) + a.blockSerializationIdOff
        );
        if (nbt.empty()) return std::nullopt;
        if (auto const ver = scanCompoundIntVersion(nbt)) return static_cast<uint32_t>(*ver);
        return std::nullopt;
    } catch (...) {
        return std::nullopt;
    }
}

[[nodiscard]] std::string_view readBlockTypeFullName(void const* bt, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(bt) || a.blockTypeNameOff < 0) return {};
    return viewMcLibcxxString(static_cast<uint8_t const*>(bt) + a.blockTypeNameOff + kBlockTypeFullNameStrDelta);
}

[[nodiscard]] bool hasCustomBlockAnchors(AndroidGameRuntime const& rt, AndroidGameAnchors const& a) noexcept {
    return a.hasCustomBlockRegistrationAnchors()
        && a.startGamePayloadOff >= 0
        && a.startGameBlockPropertiesOff >= 0
        && a.blockSerializationIdOff >= 0
        && isCodePtrInImage(a.digestServerBlockPropertiesVa, a)
        && isCodePtrInImage(a.bdgRegisterDataDrivenOneVa, a)
        && isCodePtrInImage(a.bdgInitFromDefOneVa, a)
        && isCodePtrInImage(a.btrForEachBlockTypeVa, a)
        && isCodePtrInImage(a.btrFinalizeStorageVa, a)
        && isCodePtrInImage(a.blockTypeCreatePermsVa, a)
        && isSaneAddr(a.btrSingletonVa)
        && (a.levelBlockDefinitionsOff >= 0 || isCodePtrInImage(a.levelGetBlockDefinitionsVa, a))
        && (a.levelBlockPaletteOff >= 0 || isCodePtrInImage(a.levelGetBlockPaletteVa, a))
        && (isCodePtrInImage(a.compoundTagWriteVa, a) || isCodePtrInImage(a.nbtIoWriteVa, a))
        && isSaneAddr(a.vtableCompoundTag)
        && isSaneAddr(a.vtableVarIntDataOutput)
        && isSaneAddr(a.vtableBinaryStream)
        && rt.mcDeleteFn() != nullptr
        && rt.isPacketCodecReady();
}

[[nodiscard]] void* resolveBlockDefinitionGroup(void* level, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(level)) return nullptr;
    void* bdg = nullptr;
    if (isCodePtrInImage(a.levelGetBlockDefinitionsVa, a)) {
        try {
            bdg = reinterpret_cast<LevelPtrFn>(mc::stripTag(a.levelGetBlockDefinitionsVa))(level);
        } catch (...) {
            bdg = nullptr;
        }
    }
    if (!isSanePtr(bdg) && a.levelBlockDefinitionsOff >= 0) {
        bdg = readField<void*>(level, a.levelBlockDefinitionsOff);
    }
    return isSanePtr(bdg) ? bdg : nullptr;
}

[[nodiscard]] void* resolveBlockPalette(void* level, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(level)) return nullptr;
    void* palette = nullptr;
    if (auto const fn = resolveInstanceVtableFn(level, a.levelGetBlockPaletteSlot, a.levelGetBlockPaletteVa, a)) {
        try {
            palette = reinterpret_cast<LevelPtrFn>(fn)(level);
        } catch (...) {
            palette = nullptr;
        }
    }
    if (!isSanePtr(palette) && a.levelBlockPaletteOff >= 0) {
        palette = readField<void*>(level, a.levelBlockPaletteOff);
    }
    return isSanePtr(palette) ? palette : nullptr;
}

struct BtrInitialScanCtx {
    AndroidGameRuntime*                     rt{nullptr};
    AndroidGameAnchors const*               anchors{nullptr};
    std::unordered_set<std::string> const*  requestedSet{nullptr};
    std::unordered_set<std::string>         existingNames;
    std::unordered_map<std::string, void*>  matchedBlockTypes;
    std::optional<uint32_t>                 updaterVersion;
    bool                                    tooManyPermutations{false};
};

bool btrInitialScanCb(void* rawCtx, void const* bt) noexcept {
    auto* const ctx = static_cast<BtrInitialScanCtx*>(rawCtx);
    if (!ctx || !ctx->rt || !ctx->anchors || !isSanePtr(bt)) return true;
    auto const& a = *ctx->anchors;
    try {
        std::string_view const fullName = readBlockTypeFullName(bt, a);
        if (!fullName.empty()) {
            std::string nameStr(fullName);
            if (ctx->requestedSet && ctx->requestedSet->contains(nameStr)) {
                ctx->matchedBlockTypes.emplace(nameStr, const_cast<void*>(bt));
            }
            ctx->existingNames.emplace(std::move(nameStr));
        }

        if (!ctx->updaterVersion) {
            auto const* const permsVec      = static_cast<uint8_t const*>(bt) + a.blockTypePermsOff;
            auto const* const permsBeginPtr = readField<void* const*>(permsVec, 0);
            auto const* const permsEndPtr =
                readField<void* const*>(permsVec, static_cast<int32_t>(sizeof(uintptr_t)));
            auto const permsBegin = mc::stripTag(permsBeginPtr);
            auto const permsEnd   = mc::stripTag(permsEndPtr);
            if (isSaneAddr(permsBegin) && isSaneAddr(permsEnd) && permsEnd > permsBegin
                && ((permsEnd - permsBegin) % sizeof(void*)) == 0u) {
                auto const count = (permsEnd - permsBegin) / sizeof(void*);
                if (count > kMaxBlockPermutations) {
                    ctx->tooManyPermutations = true;
                    return false;
                }
                for (size_t i = 0; i < count; ++i) {
                    void const* const block = permsBeginPtr[i];
                    if (!isSanePtr(block)) continue;
                    if (auto const ver = readBlockUpdaterVersion(*ctx->rt, a, block)) {
                        ctx->updaterVersion = *ver;
                        break;
                    }
                }
            }
        }
    } catch (...) {
    }
    return true;
}

struct BtrLookupScanCtx {
    AndroidGameAnchors const*              anchors{nullptr};
    std::unordered_set<std::string> const* wantedSet{nullptr};
    std::unordered_map<std::string, void*> found;
};

bool btrLookupScanCb(void* rawCtx, void const* bt) noexcept {
    auto* const ctx = static_cast<BtrLookupScanCtx*>(rawCtx);
    if (!ctx || !ctx->anchors || !ctx->wantedSet || !isSanePtr(bt)) return true;
    try {
        std::string_view const fullName = readBlockTypeFullName(bt, *ctx->anchors);
        if (!fullName.empty()) {
            std::string nameStr(fullName);
            if (ctx->wantedSet->contains(nameStr)) {
                ctx->found.emplace(std::move(nameStr), const_cast<void*>(bt));
            }
        }
    } catch (...) {
    }
    return true;
}

[[nodiscard]] std::unordered_map<std::string, void*> collectBdgDefinitions(
    void*                     bdg,
    AndroidGameAnchors const& a
) {
    std::unordered_map<std::string, void*> defs;
    if (!isSanePtr(bdg) || a.bdgBlockDefsListHeadOff < 0) return defs;
    uint8_t const* node = readField<uint8_t const*>(bdg, a.bdgBlockDefsListHeadOff);
    for (size_t steps = 0; isSanePtr(node) && steps < kMaxBdgListNodes; ++steps) {
        std::string_view const key = viewMcLibcxxString(node + 0x10);
        void* const            val = readField<void*>(node, 0x28);
        if (!key.empty() && isSanePtr(val)) {
            defs.emplace(std::string(key), val);
        }
        node = readField<uint8_t const*>(node, 0x00);
    }
    return defs;
}

} // namespace

void AndroidGameRuntime::beginRecordedCustomBlocks() noexcept {
    try {
        std::lock_guard registryLock(mRegistryMutex);
        std::lock_guard lock(mReplayLaunchMutex);
        if (!mReplayLaunchActive || !mReplayStartGame || mStartGameDispatchBlocked) return;
        if (mReplayStartGame->generation != mReplayLaunchGeneration) return;
        if (mBlockPhase != BlockPhase::Idle) return;
        mBlockPhase = BlockPhase::Pending;
        mHasPendingCustomBlocks.store(true, std::memory_order_release);
    } catch (...) {
    }
}

void AndroidGameRuntime::applyRecordedCustomBlocks(void* level) noexcept {
    try {
        std::lock_guard registryLock(mRegistryMutex);
        if (mStopping.load(std::memory_order_acquire)) return;
        if (mBlockPhase != BlockPhase::Pending) return;

        std::shared_ptr<ReplayStartGameSnapshot const> startGame;
        {
            std::lock_guard lock(mReplayLaunchMutex);
            if (!mReplayLaunchActive || !mReplayStartGame || mStartGameDispatchBlocked
                || mReplayStartGame->generation != mReplayLaunchGeneration) return;
            startGame   = mReplayStartGame;
            mBlockPhase = BlockPhase::Applying;
        }
        uint64_t const generation = startGame->generation;
        auto const& a = mDetourAnchors;

        // A native callback can replace the launch recursively. Check generation before
        // dereferencing the old Level, and release all snapshot locks before calling MC.
        auto ownsLevel = [&]() -> bool {
            {
                std::lock_guard lock(mReplayLaunchMutex);
                if (!mReplayLaunchActive || mReplayLaunchGeneration != generation || mStartGameDispatchBlocked
                    || mStopping.load(std::memory_order_acquire)) return false;
            }
            if (!isSanePtr(level)) return false;
            auto& progress = *game::activeContext().progress;
            std::scoped_lock lock(mDimensionMutex, progress.mutex);
            auto const& launch = progress.launch;
            return (launch.progress == game::NativeProgress::Pending || launch.progress == game::NativeProgress::Ready)
                && core::replay::isReplayWorldId(mObservedLevelId) && mObservedLevelId == launch.levelId
                && (a.levelIdOff < 0
                    || viewMcLibcxxString(static_cast<uint8_t const*>(level) + a.levelIdOff) == mObservedLevelId);
        };

        if (!isSanePtr(level)) {
            void* const ci = mClientInstance.load(std::memory_order_acquire);
            if (isSanePtr(ci) && isCodePtrInImage(a.ciGetLevelVa, a)) {
                try {
                    level = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetLevelVa))(ci);
                } catch (...) {
                    level = nullptr;
                }
            }
        }

        bool   mutated            = false;
        size_t registeredCount    = 0;
        size_t uniquePropCount    = 0;
        uint32_t loggedUpdaterVer = 0;

        auto run = [&]() -> RegisterOutcome {
            if (!hasCustomBlockAnchors(*this, a)) {
                return {false, false, "Custom block registration anchors or packet codec unavailable"};
            }
            if (startGame->bytes.empty()) return {false, false, "Empty recorded StartGame payload"};
            if (!ownsLevel()) return {false, true, "Replay Level not ready"};

            // 1. Decode recorded StartGamePacket.
            ScopedMcSharedPtr startPkt{createNativePacket(core::protocol::PacketIds::StartGame)};
            if (!isSanePtr(startPkt.sp.ptr)) {
                return {false, false, "Failed to allocate native StartGamePacket"};
            }
            if (!readNativePacket(startPkt.sp.ptr, startGame->bytes)) {
                return {false, false, "Failed to decode recorded StartGamePacket"};
            }

            // 2. Read StartGamePacket::mBlockProperties.
            auto const* const propVec =
                static_cast<uint8_t const*>(startPkt.sp.ptr) + a.startGamePayloadOff + a.startGameBlockPropertiesOff;
            auto const* const propBeginPtr = readField<uint8_t const*>(propVec, 0);
            auto const* const propEndPtr =
                readField<uint8_t const*>(propVec, static_cast<int32_t>(sizeof(uintptr_t)));
            auto const propBegin = mc::stripTag(propBeginPtr);
            auto const propEnd   = mc::stripTag(propEndPtr);
            if (propBegin == propEnd) {
                return {false, false, "Empty StartGamePacket::mBlockProperties vector"};
            }
            if (!isSaneAddr(propBegin) || !isSaneAddr(propEnd) || propEnd < propBegin) {
                return {false, false, "Invalid StartGamePacket::mBlockProperties bounds"};
            }
            auto const stride = static_cast<size_t>(a.blockPropertyStride);
            auto const span   = static_cast<size_t>(propEnd - propBegin);
            if (stride < 24u || (span % stride) != 0u) {
                return {false, false, "Misaligned StartGamePacket::mBlockProperties vector"};
            }
            auto const propCount = span / stride;
            if (propCount > kMaxBlockProperties) {
                return {false, false, "StartGamePacket::mBlockProperties count exceeds sanity cap"};
            }

            std::vector<std::string>        uniqueRequestedNames;
            std::unordered_set<std::string> requestedNameSet;
            uniqueRequestedNames.reserve(propCount);
            requestedNameSet.reserve(propCount);
            for (size_t i = 0; i < propCount; ++i) {
                std::string_view const name = viewMcLibcxxString(propBeginPtr + i * stride);
                if (name.empty()) return {false, false, "Invalid StartGame block property name"};
                std::string nameStr(name);
                if (requestedNameSet.insert(nameStr).second) {
                    uniqueRequestedNames.push_back(std::move(nameStr));
                }
            }
            uniquePropCount = uniqueRequestedNames.size();

            // 3. Resolve BlockDefinitionGroup and BlockTypeRegistry.
            if (!ownsLevel()) return {false, true, "Replay Level changed during decode"};
            void* const bdg = resolveBlockDefinitionGroup(level, a);
            if (!isSanePtr(bdg)) {
                return {false, true, "BlockDefinitionGroup unavailable"};
            }
            void* const btr = reinterpret_cast<void*>(mc::stripTag(a.btrSingletonVa));
            if (!isSanePtr(btr)) {
                return {false, false, "BlockTypeRegistry singleton pointer invalid"};
            }

            // 4. Scan BTR for existing full names and the first Block::mSerializationId "version" IntTag.
            auto const forEachBlockType =
                reinterpret_cast<BtrForEachBlockTypeFn>(mc::stripTag(a.btrForEachBlockTypeVa));
            BtrInitialScanCtx initialScan{this, &a, &requestedNameSet, {}, {}, std::nullopt};
            forEachBlockType(btr, &btrInitialScanCb, &initialScan);
            if (initialScan.tooManyPermutations) {
                return {false, false, "Block permutation count exceeds 65536 during updater scan"};
            }
            if (!initialScan.updaterVersion) {
                return {false, true, "Could not determine runtime block updaterVersion"};
            }
            loggedUpdaterVer = *initialScan.updaterVersion;

            // 5. Digest recorded server block properties into the live BlockDefinitionGroup.
            auto const digestProps =
                reinterpret_cast<DigestServerBlockPropsFn>(mc::stripTag(a.digestServerBlockPropertiesVa));
            if (!ownsLevel()) return {false, true, "Replay Level changed before digest"};
            mutated = true;
            digestProps(bdg, propVec);
            if (!ownsLevel()) return {false, false, "Replay Level changed during digest"};

            // 6. Deduplicate missing names and locate their BlockDefinition* in BDG::mBlockDefinitions.
            struct AddedBlock {
                std::string name;
                void*       def{nullptr};
                void*       blockType{nullptr};
            };
            std::vector<AddedBlock> added;
            auto const              bdgDefs = collectBdgDefinitions(bdg, a);
            for (auto const& name : uniqueRequestedNames) {
                if (initialScan.existingNames.contains(name)) continue;
                auto const it = bdgDefs.find(name);
                if (it == bdgDefs.end() || !isSanePtr(it->second)) {
                    return {false, false, "Missing recorded block definition: " + name};
                }
                added.push_back({name, it->second, nullptr});
            }

            // 7. Register missing data-driven blocks in BlockTypeRegistry.
            std::unordered_map<std::string, void*> blockTypesByName = std::move(initialScan.matchedBlockTypes);
            if (!added.empty()) {
                auto const registerOne =
                    reinterpret_cast<BdgRegisterDataDrivenOneFn>(mc::stripTag(a.bdgRegisterDataDrivenOneVa));
                for (auto const& item : added) {
                    if (!ownsLevel()) return {false, false, "Replay Level changed before registration"};
                    registerOne(bdg, item.def, false);
                }

                // 8. Re-scan BTR once to grab newly registered BlockType* pointers by mFullName.
                BtrLookupScanCtx rescan{&a, &requestedNameSet, {}};
                if (!ownsLevel()) return {false, false, "Replay Level changed before registry rescan"};
                forEachBlockType(btr, &btrLookupScanCb, &rescan);
                blockTypesByName = std::move(rescan.found);

                for (auto& item : added) {
                    auto const it = blockTypesByName.find(item.name);
                    if (it == blockTypesByName.end() || !isSanePtr(it->second)) {
                        return {false, false, "Could not find newly registered BlockType: " + item.name};
                    }
                    item.blockType = it->second;
                }

                // 9. Create permutations for each newly registered BlockType.
                auto const createPerms =
                    reinterpret_cast<BlockTypeCreatePermsFn>(mc::stripTag(a.blockTypeCreatePermsVa));
                for (auto const& item : added) {
                    if (!ownsLevel()) return {false, false, "Replay Level changed before permutation creation"};
                    createPerms(item.blockType, *initialScan.updaterVersion);
                }

                // Note: Legacy blocks.json-only visual synthesis and preloadRecordedBlockGeometry
                // (ClientInstance::getGeometryGroup / ResourcePackManager::load slots) are a separate
                // follow-up enrichment; server-provided data-driven block components are initialized below.

                // 10. Initialize each newly added block from its BlockDefinition against the live Level.
                auto const initFromDef =
                    reinterpret_cast<BdgInitFromDefOneFn>(mc::stripTag(a.bdgInitFromDefOneVa));
                for (auto const& item : added) {
                    if (!ownsLevel()) return {false, false, "Replay Level changed before block initialization"};
                    initFromDef(bdg, item.def, level);
                }
                registeredCount = added.size();
            }

            // 11. Finalize BlockTypeRegistry component storage.
            if (!ownsLevel()) return {false, false, "Replay Level changed before registry finalization"};
            reinterpret_cast<BtrFinalizeStorageFn>(mc::stripTag(a.btrFinalizeStorageVa))(btr);

            // 12. Rebuild BlockPalette (optional anchors: 0 on 1.26.10.4–1.26.30.5).
            bool const hasPaletteInit  = isCodePtrInImage(a.blockPaletteInitFromDefsVa, a);
            bool const hasPaletteCache = isCodePtrInImage(a.blockPaletteCacheCompDataVa, a);
            if (hasPaletteInit || hasPaletteCache) {
                if (!ownsLevel()) return {false, false, "Replay Level changed before palette lookup"};
                void* const palette = resolveBlockPalette(level, a);
                if (!isSanePtr(palette)) {
                    return {false, false, "Level BlockPalette unavailable during custom block rebuild"};
                }
                if (hasPaletteInit) {
                    if (!ownsLevel()) return {false, false, "Replay Level changed before palette initialization"};
                    reinterpret_cast<BlockPaletteVoidFn>(mc::stripTag(a.blockPaletteInitFromDefsVa))(palette);
                }
                if (hasPaletteCache) {
                    if (!ownsLevel()) return {false, false, "Replay Level changed before palette caching"};
                    reinterpret_cast<BlockPaletteVoidFn>(mc::stripTag(a.blockPaletteCacheCompDataVa))(palette);
                }
            }
            {
                auto const cacheCompData = isCodePtrInImage(a.blockCacheCompDataVa, a)
                    ? reinterpret_cast<BlockVoidFn>(mc::stripTag(a.blockCacheCompDataVa))
                    : nullptr;
                for (auto const& name : uniqueRequestedNames) {
                    if (!ownsLevel()) return {false, false, "Replay Level changed before block caching"};
                    auto const it = blockTypesByName.find(name);
                    if (it == blockTypesByName.end() || !isSanePtr(it->second)) continue;
                    auto const* const permsVec      = static_cast<uint8_t const*>(it->second) + a.blockTypePermsOff;
                    auto const* const permsBeginPtr = readField<void* const*>(permsVec, 0);
                    auto const* const permsEndPtr =
                        readField<void* const*>(permsVec, static_cast<int32_t>(sizeof(uintptr_t)));
                    auto const permsBegin = mc::stripTag(permsBeginPtr);
                    auto const permsEnd   = mc::stripTag(permsEndPtr);
                    if (!isSaneAddr(permsBegin) || !isSaneAddr(permsEnd) || permsEnd <= permsBegin
                        || ((permsEnd - permsBegin) % sizeof(void*)) != 0u) {
                        continue;
                    }
                    auto const permCount = (permsEnd - permsBegin) / sizeof(void*);
                    if (permCount > kMaxBlockPermutations) {
                        return {false, false, "Block permutation count exceeds 65536: " + name};
                    }
                    if (!cacheCompData) continue;
                    for (size_t i = 0; i < permCount; ++i) {
                        if (!ownsLevel()) return {false, false, "Replay Level changed during block caching"};
                        void* const block = permsBeginPtr[i];
                        if (isSanePtr(block)) cacheCompData(block);
                    }
                }
            }
            return {true, false, {}};
        };

        RegisterOutcome outcome{};
        try {
            outcome = run();
        } catch (std::exception const& e) {
            outcome = {false, false, e.what()};
        } catch (...) {
            outcome = {false, false, "Unexpected exception during custom block registration"};
        }

        bool const retry = !outcome.ok && outcome.retryable && !mutated;
        {
            std::lock_guard lock(mReplayLaunchMutex);
            if (!mReplayLaunchActive || mReplayLaunchGeneration != generation) return;
            mBlockPhase = outcome.ok ? BlockPhase::Applied : (retry ? BlockPhase::Pending : BlockPhase::Failed);
            mHasPendingCustomBlocks.store(retry, std::memory_order_release);
        }
        if (retry) return;
        if (!outcome.ok) {
            log::warn(
                game::activeContext(),
                "AndroidGameRuntime: custom block registration failed (retry disabled): {}",
                outcome.reason
            );
        } else if (uniquePropCount > 0u) {
            log::info(
                game::activeContext(),
                "AndroidGameRuntime: applied recorded custom blocks (registered={}, total={}, updaterVersion={})",
                registeredCount,
                uniquePropCount,
                loggedUpdaterVer
            );
        }
    } catch (...) {
    }
}

} // namespace playback::platform::android
