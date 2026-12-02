// Minecraft 26.50 SDK compatibility layer.

#include "mc/client/options/IOptionRegistry.h"

#include "playback/game/variants/sdk/McSdkCommon.h"

#include "ll/api/utils/HashUtils.h"

#include "mc/client/network/ClientNetworkHandler.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/common/StringConstants.h"
#include "mc/deps/ecs/gamerefs_entity/GameRefsEntity.h"
#include "mc/entity/systems/ClientLoadingProgressTickingSystem.h"
#include "mc/network/packet/CorrectPlayerMovePredictionPacket.h"
#include "mc/network/packet/MovePlayerPacket.h"
#include "mc/network/packet/PlayerInputTick.h"
#include "mc/resources/PackInstance.h"
#include "mc/world/effect/MobEffectIds.h"
#include "mc/world/item/NetworkItemStackDescriptor.h"
#include "mc/world/level/BlockSourceListener.h"

#include <cstdint>

NetworkItemStackDescriptor& NetworkItemStackDescriptor::operator=(class NetworkItemStackDescriptor const&) = default;

PlayerInputTick::PlayerInputTick() { mValue = 0; }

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

bool isDaylightCycleLocked(LevelData const& levelData) { return sdk::isDaylightCycleLockedFromValues(levelData); }

// --- EntityCompat ---

void setActorStatusFlag(Actor& actor, ActorFlags flag, bool value) {
    SynchedActorDataAccess::setActorFlag(actor.getEntityContext(), flag, value);
}

bool isActorInsidePortal(Actor const& actor) { return actor.isInsidePortal(); }

MobEffect* confusionMobEffect() { return MobEffect::mMobEffects()[MobEffectIds::Confusion].get(); }

bool hasFinishedDimensionLoading(EntityContext const& context) {
    return ClientLoadingProgressTickingSystem::hasFinishedLoading(context);
}

// --- OptionsCompat ---

bool isViewBobbingEnabled(ClientInstance const& client) { return sdk::isViewBobbingEnabledImpl(client); }

void forceFirstPersonViewPerspective(ClientInstance& client) { sdk::forceFirstPersonViewPerspectiveImpl(client); }

void wrapOptionsHideHud(ClientInstance& client, bool (*shouldForceHideHud)()) {
    sdk::HideHudVtableHook<IOptionRegistry>::wrap(client.getOptions(), shouldForceHideHud);
}

void unwrapOptionsHideHud() { sdk::HideHudVtableHook<IOptionRegistry>::unwrap(); }

EcoModeOptionState queryEcoModeOption(ClientInstance& client) { return sdk::queryEcoModeOptionImpl(client); }

bool setEcoModeOption(ClientInstance& client, bool enabled) { return sdk::setEcoModeOptionImpl(client, enabled); }

// --- RenderCompat ---

::glm::mat4x4 cameraProjectionMatrix(mce::Camera& camera) noexcept {
    return detail::readMatrixStackTop(*camera.projectionMatrixStack);
}

void setUiSizeForExport(IMinecraftGame& game, int width, int height) {
    exporting::clearForcedGuiScale();
    game.setUISize(width, height);
}

void restoreUiSizeFromExport(IMinecraftGame& game, int width, int height, float guiScale) {
    exporting::forceGuiScale(guiScale);
    game.setUISize(width, height);
}

// --- SubChunkCompat ---

void clearBlockEntitiesInSubChunk(::LevelChunk& chunk, short absY, ::BlockSource& region) {
    chunk.clearBlockEntitiesInSubChunk(static_cast<schar>(absY), nullptr, &region);
}

bool subChunkNeedsAirReset(::SubChunk const& sc, ::Block const& airBlock) {
    return sc.mBlocksReadPtr[0] == nullptr || !sc.isUniform(airBlock) || sc.mBlocksReadPtr[1] != nullptr;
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

std::string currentGameVersionString() { return Common::_buildStringConstants().mGameVersionString; }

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
    repo._removePacksIf(predicate);
}

void finalizeCachePackRemoval(ResourcePackRepository&) {}

bool isValidAttributeInstance(AttributeInstance const* ptr) {
    return sdk::isValidAttributeInstanceWithSentinel<BaseAttributeMap>(ptr);
}

AttributeInstance const* findActorAttributeInstance(Actor& actor, Attribute const& attribute) {
    return sdk::findActorAttributeInstanceWithSentinel<Actor, BaseAttributeMap>(actor, attribute);
}

SerializedSkinRef createTrustedDefaultSkin() { return SerializedSkinRef::createTrustedDefaultSerializedSkin(); }

ItemStack itemFromDescriptor(NetworkItemStackDescriptor const& descriptor, BlockPalette& palette) {
    return ItemStack::fromDescriptor(descriptor, palette, true);
}

void forEachBlocksJsonResource(ClientInstance& client, std::function<void(std::string const&)> const& onContent) {
    client.getResourcePackManager().iteratePacks([&](PackInstance const& pack) {
        std::string content;
        if (pack.getResource(Core::Path{"blocks.json"}, content)) onContent(content);
    });
}

void setupDirectAccessBlocksIfSupported(BlockTypeRegistry&) {}

void rebuildBlockPaletteFromDefinitions(
    Level&                          level,
    BlockTypeRegistry&              registry,
    std::vector<std::string> const& blockNames
) {
    sdk::rebuildBlockPaletteFromDefinitionsImpl(level, registry, blockNames);
}

BlockVisualInjectCounts injectBlockVisualComponents(std::vector<BlockVisualInjectItem> const& items) {
    return sdk::injectBlockVisualComponentsWithContext<BlockComponentDescription>(items);
}

void lockReplayWorldGameRules(GameRules& gameRules) { sdk::lockReplayWorldGameRulesDirect(gameRules); }

} // namespace playback::game::compat
