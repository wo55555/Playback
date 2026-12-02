// Minecraft 26.10 SDK compatibility layer.

#include "mc/client/options/IOptions.h"

#include "playback/game/variants/sdk/McSdkCommon.h"

#include "playback/game/sym/GameSymbols.h"

#include "ll/api/utils/HashUtils.h"

#include "mc/client/network/ClientNetworkHandler.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/entity/components/InsideBlockComponent.h"
#include "mc/network/packet/CorrectPlayerMovePredictionPacket.h"
#include "mc/network/packet/MovePlayerPacket.h"
#include "mc/world/actor/player/SerializedSkinImpl.h"
#include "mc/world/actor/player/TrustedSkinFlag.h"
#include "mc/world/level/BlockSourceListener.h"
#include "mc/world/level/block/VanillaBlockTypeIds.h"
#include "mc/world/level/block/components/BlockRendererDescription.h"
#include "mc/world/level/block/components/BlockRendererName.h"
#include "mc/world/level/block/components/BlockTransformationComponent.h"
#include "mc/world/level/chunk/SubChunkStorage.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <set>
#include <variant>

namespace playback::game::compat {

namespace {

namespace sdk = playback::game::variants::sdk;

static_assert(
    playback::packet::hashCustomPacketId("levilamina:register", 0) == ll::hash_utils::doHash("levilamina:register")
);
static_assert(
    playback::packet::hashCustomPacketId("compat:test", 3)
    == static_cast<uint64_t>(
        ll::hash_utils::HashCombiner{ll::hash_utils::doHash("compat:test")}.add(uint32_t{3}).hash()
    )
);

PacketReadHooksCallbacks gPacketReadCallbacks{};

LL_TYPE_INSTANCE_HOOK(
    PlaybackCorrectPlayerMovePredictionHook,
    ll::memory::HookPriority::Normal,
    ClientNetworkHandler,
    &ClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const&                 source,
    CorrectPlayerMovePredictionPacket const& packet
) {
    auto& replaySession = playback::replay::ReplaySession::getInstance();
    if (replaySession.isIsolatingReplayWorld() && !replaySession.isInjectingPacket(&packet)) return;
    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackMovePlayerHook,
    ll::memory::HookPriority::Normal,
    LegacyClientNetworkHandler,
    &LegacyClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const& source,
    MovePlayerPacket const&  packet
) {
    auto& replaySession = playback::replay::ReplaySession::getInstance();
    if (replaySession.isIsolatingReplayWorld() && replaySession.hasJoinedReplayWorld()
        && !replaySession.isDimensionTransitionPending() && !replaySession.isInjectingPacket(&packet)) {
        return;
    }
    origin(source, packet);
}

LL_TYPE_INSTANCE_HOOK(
    PlaybackPacketReadHook,
    ll::memory::HookPriority::Highest,
    Packet,
    &Packet::readNoHeader,
    Bedrock::Result<void>,
    ReadOnlyBinaryStream&        stream,
    cereal::ReflectionCtx const& reflectionCtx,
    SubClientId const&           subId
) {
    if (gPacketReadCallbacks.wrapDispatcher) gPacketReadCallbacks.wrapDispatcher(mHandler);
    auto const begin  = stream.mReadPointer;
    auto       result = origin(stream, reflectionCtx, subId);
    if (gPacketReadCallbacks.onPacketRead) {
        gPacketReadCallbacks.onPacketRead(
            this,
            stream.mView.data() + begin,
            stream.mReadPointer - begin,
            static_cast<bool>(result)
        );
    }
    return result;
}

} // namespace

// --- ClientLevelCompat ---

bool isDaylightCycleLocked(LevelData const& levelData) {
    if (sdk::isDaylightCycleLockedFromValues(levelData)) return true;
    return levelData.isAlwaysDay();
}

// --- EntityCompat ---

void setActorStatusFlag(Actor& actor, ActorFlags flag, bool value) { actor.setStatusFlag(flag, value); }

bool isActorInsidePortal(Actor const& actor) {
    auto const*  inside = actor.getEntityContext().tryGetComponent<InsideBlockComponent>().as_ptr();
    Block const* block  = inside ? inside->mInsideBlock : nullptr;
    if (!block) return false;
    auto const& name = block->getBlockType().mNameInfo->mFullName.get();
    return name == VanillaBlockTypeIds::Portal() || name == VanillaBlockTypeIds::EndPortal();
}

MobEffect* confusionMobEffect() { return MobEffect::CONFUSION(); }

bool hasFinishedDimensionLoading(EntityContext const& context) {
    if (auto const fn =
            game::sym::resolveOptionalFunction<bool (*)(EntityContext const&)>(game::sym::keys::HasFinishedLoading)) {
        return fn(context);
    }
    auto const* loadingState = context.tryGetComponent<LoadingStateComponent>().as_ptr();
    return !loadingState || loadingState->mLoadingState == LoadingState::Done;
}

// --- OptionsCompat ---

bool isViewBobbingEnabled(ClientInstance const& client) { return sdk::isViewBobbingEnabledImpl(client); }

void forceFirstPersonViewPerspective(ClientInstance& client) { sdk::forceFirstPersonViewPerspectiveImpl(client); }

void wrapOptionsHideHud(ClientInstance& client, bool (*shouldForceHideHud)()) {
    sdk::HideHudVtableHook<IOptions>::wrap(client.getOptions(), shouldForceHideHud);
}

void unwrapOptionsHideHud() { sdk::HideHudVtableHook<IOptions>::unwrap(); }

EcoModeOptionState queryEcoModeOption(ClientInstance& client) { return sdk::queryEcoModeOptionImpl(client); }

bool setEcoModeOption(ClientInstance& client, bool enabled) { return sdk::setEcoModeOptionImpl(client, enabled); }

// --- RenderCompat ---

::glm::mat4x4 cameraProjectionMatrix(mce::Camera& camera) noexcept {
    return detail::readMatrixStackTop(*camera.projectionMatrixStack);
}

void setUiSizeForExport(IMinecraftGame& game, int width, int height) { game.setUISizeAndScale(width, height, 0.0f); }

void restoreUiSizeFromExport(IMinecraftGame& game, int width, int height, float guiScale) {
    game.setUISizeAndScale(width, height, guiScale);
}

// --- SubChunkCompat ---

void clearBlockEntitiesInSubChunk(::LevelChunk& chunk, short absY, ::BlockSource& region) {
    chunk.clearBlockEntitiesInSubChunk(static_cast<schar>(absY), nullptr, &region);
}

bool subChunkNeedsAirReset(::SubChunk const& sc, ::Block const& airBlock) {
    auto const* extraLayer = sc.mBlocksReadPtr[static_cast<std::size_t>(::SubChunk::BlockLayer::Extra)];
    return !sc.isUniform(airBlock) || (extraLayer && !extraLayer->isUniform(airBlock));
}

void resetSubChunkToAir(::SubChunk* sc, ::Block const* airBlock) {
    if (!sc || !airBlock) return;
    sc->reset(airBlock, true, false);
}

void touchSubChunkDirtyTicks(::SubChunk& sc) { sdk::touchSubChunkDirtyTicksManual(sc); }

void fireBlockSourceAreaChanged(::BlockSource& region, ::BlockPos const& minPos, ::BlockPos const& maxPos) {
    sdk::fireBlockSourceAreaChangedViaListeners(region, minPos, maxPos);
}

// --- SdkCompat ---

std::string currentGameVersionString() { return Common::getGameVersionString(); }

bool hookClientMoveIsolation(bool enable) {
    static bool correctMoveInstalled = false;
    static bool movePlayerInstalled  = false;
    if (enable) {
        if (!correctMoveInstalled) {
            correctMoveInstalled = PlaybackCorrectPlayerMovePredictionHook::hook() == 0;
        }
        if (correctMoveInstalled && !movePlayerInstalled) {
            movePlayerInstalled = PlaybackMovePlayerHook::hook() == 0;
        }
        if (correctMoveInstalled && movePlayerInstalled) return true;
        if (movePlayerInstalled && PlaybackMovePlayerHook::unhook()) movePlayerInstalled = false;
        if (correctMoveInstalled && PlaybackCorrectPlayerMovePredictionHook::unhook()) correctMoveInstalled = false;
        return false;
    }
    if (movePlayerInstalled && PlaybackMovePlayerHook::unhook()) movePlayerInstalled = false;
    if (correctMoveInstalled && PlaybackCorrectPlayerMovePredictionHook::unhook()) correctMoveInstalled = false;
    return !correctMoveInstalled && !movePlayerInstalled;
}

bool shouldFilterMovePacketsInDispatcher() noexcept { return false; }

bool hookPacketReadCapture(bool enable, PacketReadHooksCallbacks const& callbacks) {
    static bool installed = false;
    if (enable) {
        gPacketReadCallbacks = callbacks;
        if (!installed) installed = PlaybackPacketReadHook::hook() == 0;
        return installed;
    }
    if (installed && PlaybackPacketReadHook::unhook()) installed = false;
    return !installed;
}

void inspectAndRemoveCachePacks(
    ResourcePackRepository&                         repo,
    std::function<bool(ResourcePack const&)> const& predicate
) {
    repo.forEachPack([&](ResourcePack const& pack) { (void)predicate(pack); });
}

void finalizeCachePackRemoval(ResourcePackRepository& repo) { sdk::finalizeCachePackRemovalFromCache(repo); }

bool isValidAttributeInstance(AttributeInstance const* ptr) {
    return sdk::isValidAttributeInstanceWithSentinel<BaseAttributeMap>(ptr);
}

AttributeInstance const* findActorAttributeInstance(Actor& actor, Attribute const& attribute) {
    return sdk::findActorAttributeInstanceWithSentinel<Actor, BaseAttributeMap>(actor, attribute);
}

SerializedSkinRef createTrustedDefaultSkin() {
    SerializedSkinRef skin{};
    if (skin.mSkinImpl) skin.mSkinImpl->mObject.mIsTrustedSkin = TrustedSkinFlag::True;
    return skin;
}

ItemStack itemFromDescriptor(NetworkItemStackDescriptor const& descriptor, BlockPalette& palette) {
    return ItemStack::fromDescriptor(descriptor, palette, true);
}

void forEachBlocksJsonResource(ClientInstance& client, std::function<void(std::string const&)> const& onContent) {
    client.getResourcePackRepository().forEachPack([&](ResourcePack const& pack) {
        std::string content;
        if (pack.getResource(Core::Path{"blocks.json"}, content, 0)) onContent(content);
    });
}

void setupDirectAccessBlocksIfSupported(BlockTypeRegistry& registry) { registry.setupDirectAccessBlocks(); }

void rebuildBlockPaletteFromDefinitions(Level&, BlockTypeRegistry&, std::vector<std::string> const&) {}

BlockVisualInjectCounts injectBlockVisualComponents(std::vector<BlockVisualInjectItem> const& items) {
    // Geometry-less blocks fall back to BlockGraphics on 26.10, so legacy cubes get full_block geometry.
    alignas(16) std::array<std::byte, 512> fullBlockGeometryStorage{};
    auto& fullBlockGeometry = *reinterpret_cast<BlockGeometryDescription*>(fullBlockGeometryStorage.data());
    HashedString const                               noCullingName;
    std::variant<bool, std::set<HashedString>> const uvLock{false};
    BlockRendererDescription const                   renderer{
        BlockRendererName::Default,
        Vec3{},
        BlockTransformationComponent::RotationType{0, 0, 0, Vec3{0.5f}},
        Vec3::ONE()
    };
    fullBlockGeometry.$ctor(
        BlockGeometryDescription::FULL_BLOCK_GEO_NAME(),
        noCullingName,
        BlockGeometryDescription::CULLING_SHAPE_DEFAULT(),
        BlockGeometryDescription::CULLING_LAYER_UNDEFINED(),
        uvLock,
        renderer,
        false
    );
    struct FullBlockGeometryGuard {
        BlockGeometryDescription& desc;
        ~FullBlockGeometryGuard() { desc.$dtor(); }
    } guard{fullBlockGeometry};

    return sdk::injectBlockVisualComponentsDirect<BlockGeometryDescription, BlockMaterialInstancesDescription>(
        items,
        &fullBlockGeometry
    );
}

void lockReplayWorldGameRules(GameRules& gameRules) { sdk::lockReplayWorldGameRulesDirect(gameRules); }

} // namespace playback::game::compat
