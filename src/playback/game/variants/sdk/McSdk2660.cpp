// Minecraft 26.60 SDK compatibility layer.

#include "mc/client/options/IOptionRegistry.h"

#include "playback/game/variants/sdk/McSdkCommon.h"

#include "playback/game/sym/GameSymbols.h"

#include "ll/api/memory/Signature.h"
#include "ll/api/network/packet/Packet.h"

#include "mc/common/StringConstants.h"
#include "mc/deps/ecs/gamerefs_entity/GameRefsEntity.h"
#include "mc/entity/systems/ClientLoadingProgressTickingSystem.h"
#include "mc/network/packet/GameRulesChangedPacket.h"
#include "mc/network/packet/PlayerInputTick.h"
#include "mc/resources/PackInstance.h"
#include "mc/world/effect/MobEffectIds.h"
#include "mc/world/item/NetworkItemStackDescriptor.h"
#include "mc/world/level/BlockSourceListener.h"
#include "mc/world/level/block/actor/BlockActor.h"

#include <cstddef>
#include <memory>
#include <variant>

NetworkItemStackDescriptor& NetworkItemStackDescriptor::operator=(class NetworkItemStackDescriptor const&) = default;

PlayerInputTick::PlayerInputTick() { mValue = 0; }

namespace playback::game::compat {

namespace {

namespace sdk = playback::game::variants::sdk;

static_assert(
    playback::packet::hashCustomPacketId("levilamina:register", 0)
    == ll::network::makePacketRuntimeId("levilamina:register", 0)
);
static_assert(
    playback::packet::hashCustomPacketId("compat:test", 3) == ll::network::makePacketRuntimeId("compat:test", 3)
);

PacketReadHooksCallbacks gPacketReadCallbacks{};

LL_STATIC_HOOK(
    PlaybackCreatePacketHook,
    ll::memory::HookPriority::Highest,
    &MinecraftPackets::createPacket,
    std::shared_ptr<Packet>,
    MinecraftPacketIds id
) {
    auto packet = origin(id);
    if (packet) {
        if (gPacketReadCallbacks.wrapDispatcher) gPacketReadCallbacks.wrapDispatcher(packet->mHandler);
        sdk::PacketReadVtableCapture<Packet>::wrap(*packet);
    }
    return packet;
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
    sdk::clearBlockEntitiesInSubChunkManual<::BlockActor>(chunk, absY, region);
}

bool subChunkNeedsAirReset(::SubChunk const& sc, ::Block const& airBlock) {
    return sc.mBlocksReadPtr[0] == nullptr || !sc.isUniform(airBlock) || sc.mBlocksReadPtr[1] != nullptr;
}

void resetSubChunkToAir(::SubChunk* sc, ::Block const* airBlock) {
    if (!sc || !airBlock) return;
    using ll::memory_literals::operator""_sig;
    using SubChunkResetFn                = void (*)(::SubChunk*, ::Block const*, bool, bool);
    static SubChunkResetFn const resetFn = reinterpret_cast<SubChunkResetFn>(
        "55 41 57 41 56 41 55 41 54 56 57 53 48 83 EC 48 48 8D 6C 24 40 48 C7 45 00 FE FF FF FF 44 89 CB 44 89 C7"_sig
            .resolve(true)
    );
    if (resetFn != nullptr) {
        resetFn(sc, airBlock, true, false);
    } else {
        sc->setBlocksToUniform(*airBlock, true, false);
    }
    sc->mHashDirty = true;
}

void touchSubChunkDirtyTicks(::SubChunk& sc) { sdk::touchSubChunkDirtyTicksManual(sc); }

void fireBlockSourceAreaChanged(::BlockSource& region, ::BlockPos const& minPos, ::BlockPos const& maxPos) {
    sdk::fireBlockSourceAreaChangedViaListeners(region, minPos, maxPos);
}

// --- SdkCompat ---

std::string currentGameVersionString() { return Common::_buildStringConstants().mGameVersionString; }

bool hookClientMoveIsolation(bool) { return true; }

bool shouldFilterMovePacketsInDispatcher() noexcept { return true; }

bool hookPacketReadCapture(bool enable, PacketReadHooksCallbacks const& callbacks) {
    static bool installed = false;
    if (enable) {
        gPacketReadCallbacks = callbacks;
        sdk::PacketReadVtableCapture<Packet>::setCallback(callbacks.onPacketRead);
        if (!installed) installed = PlaybackCreatePacketHook::hook() == 0;
        return installed;
    }
    if (installed && PlaybackCreatePacketHook::unhook()) installed = false;
    if (!installed) sdk::PacketReadVtableCapture<Packet>::unwrap();
    return !installed;
}

void inspectAndRemoveCachePacks(
    ResourcePackRepository&                         repo,
    std::function<bool(ResourcePack const&)> const& predicate
) {
    repo.forEachPack([&](ResourcePack const& pack) { (void)predicate(pack); });
}

void finalizeCachePackRemoval(ResourcePackRepository& repo) { sdk::finalizeCachePackRemovalFromCache(repo); }

bool isValidAttributeInstance(AttributeInstance const* ptr) { return ptr != nullptr; }

AttributeInstance const* findActorAttributeInstance(Actor& actor, Attribute const& attribute) {
    auto const instance = actor.getAttributes()->getMutableInstance(attribute);
    return instance.mPtr;
}

SerializedSkinRef createTrustedDefaultSkin() { return SerializedSkinRef::createTrustedDefaultSerializedSkin(); }

ItemStack itemFromDescriptor(NetworkItemStackDescriptor const& descriptor, BlockPalette& palette) {
    static auto const getItemStack =
        game::sym::resolveMember<ItemStack (NetworkItemStackDescriptor::*)(BlockPalette const&) const>(
            game::sym::keys::NetworkItemStackDescriptorGetItemStack
        );
    return getItemStack ? (descriptor.*getItemStack)(palette) : ItemStack{};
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

void lockReplayWorldGameRules(GameRules& gameRules) {
    auto&             rulesVec      = *gameRules.mGameRules;
    static auto const setGameRuleFn = game::sym::resolveMember<std::unique_ptr<GameRulesChangedPacket> (GameRules::*)(
        GameRule*,
        std::variant<cereal::NullType, bool, int, float>,
        GameRule::Type,
        bool,
        bool*,
        bool*,
        GameRule::ValidationError*
    )>(game::sym::keys::GameRulesSetGameRule);
    for (auto const index : {GameRules::GameRulesIndex::DoDaylightCycle, GameRules::GameRulesIndex::DoWeatherCycle}) {
        if (auto const idx = static_cast<std::size_t>(index); idx < rulesVec.size()) {
            if (setGameRuleFn) {
                (gameRules.*setGameRuleFn)(
                    &rulesVec[idx],
                    false,
                    GameRule::Type::Bool,
                    false,
                    nullptr,
                    nullptr,
                    nullptr
                );
            } else {
                rulesVec[idx].mValue = false;
            }
        }
    }
}

} // namespace playback::game::compat
