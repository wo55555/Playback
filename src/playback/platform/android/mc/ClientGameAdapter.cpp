#include "playback/platform/android/mc/ClientInternal.h"

#include "playback/audio/AudioHooks.h"
#include "playback/configuration/ConfigStore.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/platform/android/mc/AndroidCapabilityProbe.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/mc/anchors/AnchorReport.h"
#include "playback/platform/android/renderer/AndroidEglOverlay.h"
#include "playback/utils/Log.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace playback::platform::android {
RuntimeCapabilityFlags AndroidGameRuntime::capabilityFlags() const {
    RuntimeCapabilityFlags out;
    {
        std::lock_guard lock(mLifecycleMutex);
        out.anchorsResolved = mAnchors.mcpeFound;
    }
    out.updateHooked                = mUpdateHooked.load(std::memory_order_acquire);
    out.levelTickHooked             = mLevelTickHooked.load(std::memory_order_acquire);
    out.packetHooked                = mLoopbackSendHooked.load(std::memory_order_acquire);
    out.serverSubTickHooked         = mServerSubTickHooked.load(std::memory_order_acquire);
    out.createPacketHooked          = mCreatePacketHooked.load(std::memory_order_acquire);
    out.dimensionGetTimeOfDayHooked = mDimensionGetTimeOfDayHooked.load(std::memory_order_acquire);
    out.lrpTickRainHooked           = mLrpTickRainHooked.load(std::memory_order_acquire);
    out.solidSkyHooked              = mSolidSkyHooked.load(std::memory_order_acquire);
    out.exportClockHooked           = mExportClockHooked.load(std::memory_order_acquire);
    out.fmodNrtHooked               = isFmodNrtHooksInstalled();
    out.entityRenderHooked          = isEntityRenderHooksInstalled();
    out.resourcePackRepoReady       = areResourcePacksReady();
    out.hasClient                   = detail::isSanePtr(mClientInstance.load(std::memory_order_acquire));
    out.hasScreenModel              = detail::isSanePtr(mScreenModel.load(std::memory_order_acquire));
    out.worldLaunchReady            = canLaunchReplayWorld();
    out.inWorld                     = mInWorld.load(std::memory_order_acquire);
    return out;
}
} // namespace playback::platform::android

namespace playback::platform::android::mc {
bool cameraRollAvailable() noexcept {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    auto const& rt = AndroidGameRuntime::instance();
    // UI traits run on the render thread; avoid taking the runtime lifecycle mutex here.
    if (rt.isStopping() || !detail::presentationHooks.setup || !rt.isCameraRenderInstalled()) return false;
    auto const& a = rt.anchors();
    return a.hasCameraRollAnchors() && a.cameraUpdateVa;
#else
    return false;
#endif
}

bool particleSuppressionAvailable() noexcept {
    return detail::presentationHooks.particleRenderHooked && !AndroidGameRuntime::instance().isStopping();
}

namespace {
const char* chunkPrerequisite(auto& rt) {
    if (!rt.hasChunkSourceBinding()) return "Chunk source unavailable";
    if (!rt.hasChunkDirtyBinding()) return "Chunk dirty notification unavailable";
    if (!rt.hasSubChunkRequestBinding()) return "Subchunk request manager unavailable";
    if (!rt.isPacketReplayReady()) return "Packet replay not ready";
    return nullptr;
}

const char* snapshotPrerequisite(auto& rt) {
    if (auto error = rt.anchors().worldSnapshotAnchorError()) return error;
    if (!rt.mcDeleteFn()) return "mcDeleteFn unavailable";
    if (!rt.mcNewFn()) return "mcNewFn unavailable";
    if (!rt.isPacketCodecReady()) return "packetCodec unavailable";
    if (!rt.hasChunkSourceBinding()) return "Chunk source unavailable";
    if (!rt.hasRegistryBinding()) return "Registry capture unavailable";
    if (!rt.hasDimensionProfileBinding()) return "Dimension profiles unavailable";
    if (!rt.hasActorEnumerationBinding()) return "Actor enumeration unavailable";
    if (!rt.hasWorldSnapshotBinding()) return "World snapshot serialization unavailable";
    return nullptr;
}

RuntimeCapabilityFlags capabilityStatus() {
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    return game::runtime().capabilityFlags();
#else
    return {};
#endif
}

// The probe uses individual hooks even when a combined readiness check stays false.
// Share the same string-free snapshot with the probe on cache misses.
auto capabilityKey(game::Context& ctx, [[maybe_unused]] RuntimeCapabilityFlags const& st) {
    game::PacketCaptureMode mode;
    {
        std::lock_guard lock(ctx.mutex);
        mode = ctx.mode;
    }
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    auto const& rt    = game::runtime();
    auto const& live  = game::activeContext();
    auto const& hooks = platform::android::detail::presentationHooks;
    return std::tuple{
        game::currentGuard(ctx),
        mode,
        rt.connectionId(),
        live.levelSession.load(),
        live.level.load(),
        live.clientInstance.load(),
        live.networkHandler.load(),
        rt.mcNewFn(),
        rt.mcDeleteFn(),
        // Audio bindings are installed together; the live system generation changes on release or replacement.
        playback::audio::hooks::currentSystemSnapshot().generation,
        std::array{
            rt.isInitialized(),
            rt.isStopping(),
            st.anchorsResolved,
            st.inWorld,
            st.hasClient,
            st.hasScreenModel,
            st.updateHooked,
            st.levelTickHooked,
            st.serverSubTickHooked,
            st.packetHooked,
            st.createPacketHooked,
            st.worldLaunchReady,
            rt.canChangeDimension(),
            rt.isPacketCaptureReady(),
            rt.isPacketCodecReady(),
            rt.isPacketReplayReady(),
            st.resourcePackRepoReady,
            platform::android::AndroidEglOverlay::instance().isEglReady(),
            st.exportClockHooked,
            rt.isMcUpdateGraphicsHooked(),
            rt.isCameraRenderInstalled(),
            st.solidSkyHooked,
            st.dimensionGetTimeOfDayHooked,
            st.lrpTickRainHooked,
            rt.isSeekFreezeHooked(),
            st.entityRenderHooked,
            rt.isContainerKeepOpenInstalled(),
            rt.isContainerKeepOpenAvailable(),
            hooks.setup.load(),
            hooks.hands.load(),
            hooks.particle.load(),
            hooks.particleRenderHooked.load(),
            st.fmodNrtHooked,
        },
    };
#else
    return std::tuple{ctx.generation, mode};
#endif
}

mc::AndroidStartupProbeInput measureCapabilities(
    [[maybe_unused]] game::PacketCaptureMode mode,
    [[maybe_unused]] RuntimeCapabilityFlags const& st,
    mc::RefreshReason reason
) {
    mc::AndroidStartupProbeInput input;
    input.reason      = reason;
    input.gameVersion = game::Version;
#if defined(__ANDROID__) && defined(PLAYBACK_ANDROID_PRELOADER)
    input.preloaderBackendAvailable = true;
    const auto& rt                  = platform::android::AndroidGameRuntime::instance();
    const auto& anchors             = rt.anchors();
    input.majorLine                 = anchors.majorLine;
    input.buildIdHex                = anchors.buildIdHex;

    input.initialized           = rt.isInitialized();
    input.stopping              = rt.isStopping();
    input.anchorsResolved       = st.anchorsResolved;
    input.hasClientInstance     = st.hasClient;
    input.hasScreenModel        = st.hasScreenModel;
    input.eglReady              = platform::android::AndroidEglOverlay::instance().isEglReady();
    input.resourcePackRepoReady = st.resourcePackRepoReady;
    input.fmodMixerAvailable    = game::audioCaptureAvailable();
    input.hasLevel = rt.isInWorld() && rt.worldSessionId() && game::activeContext().levelSession == rt.worldSessionId()
                  && game::activeContext().level.load();
    input.hasColumnStateAnchors = input.readColumnStateBound = game::columnStateReady(rt);
    input.hasPersistentChunkAnchors = anchors.hasChunkSerializationAnchors() && anchors.vtableBinaryStream;
    input.persistentChunkCodecReady = mc::persistentChunkCodecReady(rt);
    input.persistentChunksBound     = input.hasLevel && mc::persistentChunksBound(rt);
    input.hasItemRegistryAnchors = input.serializeItemRegistryBound = game::itemRegistryReady(rt);
    input.hasDefinitionInsertAnchors = game::definitionInsertReady(rt);
    input.hasRegistrationAnchors = game::registrationAnchorsReady(rt);
    input.installDimensionDefinitionBound = input.hasDefinitionInsertAnchors && rt.isPacketReplayReady()
                                         && game::activeContext().networkHandler.load();
    input.registerDimensionBound =
        input.hasRegistrationAnchors && input.installDimensionDefinitionBound && st.updateHooked && input.hasLevel;
    input.readDimensionDefinitionsBound = rt.isPacketCaptureReady();
    input.inventoryAndHudBound = rt.hasActorEnumerationBinding() && rt.isPacketCaptureReady();
    input.columnRetentionBound =
        rt.hasChunkSourceBinding() && input.readColumnStateBound && input.hasColumnStateAnchors;
    input.serverObserverFeetBound = rt.canChangeDimension();
    input.frameCaptureBound       = input.eglReady && rt.isExportClockHooksInstalled();
    input.exportClockBound        = rt.isOfflineRenderClockAvailable();
    input.offlineRenderBound      = input.exportClockBound && input.frameCaptureBound;
    input.fmodCaptureBound        = input.fmodMixerAvailable;
    input.nativeSpatialAudioReady = input.nativeSpatialAudioBound = game::spatialAudioAvailable();
    input.blockRaycastBound                                       = rt.hasBlockRaycastHooks();
    input.screenPreviewBound                                      = rt.hasScreenPreviewHooks();
    input.hasHideParticlesAnchors = anchors.hasParticleRenderHooks();
    input.particleRenderHooked    = platform::android::detail::presentationHooks.particleRenderHooked;
    input.hideParticlesBound      = input.particleRenderHooked;
    input.packetCaptureReady                                      = rt.isPacketCaptureReady();
    input.packetCodecReady                                        = rt.isPacketCodecReady();
    input.packEmbeddingReady                                      = rt.isPackEmbeddingReady();
    input.asyncExportBound = true;
    input.asyncExportReady = input.initialized && !input.stopping;
    input.packEmbeddingBound = input.packEmbeddingReady;
    input.packetReplayReady                                       = rt.isPacketReplayReady();
    input.persistentBlocksReady                                   = rt.hasPersistentBlockHooks();
    input.persistentItemsReady                                    = rt.hasPersistentItemHooks();
    input.hasPacketReplayAnchors                                  = anchors.hasPacketReplayHooks();
    input.hasPersistentBlockAnchors                               = anchors.hasPersistentBlockHooks();
    input.hasPersistentItemAnchors                                = anchors.hasPersistentItemHooks();
    input.hasParticleAgingAnchors = anchors.particleEngineTickVa != 0 && anchors.particleEngineInitializedOff >= 0
                                 && anchors.particleEngineLastTickTimeOff >= 0;
    auto const& hooks                                             = platform::android::detail::presentationHooks;
    input.hasCameraRollAnchors       = anchors.hasCameraRollAnchors() && anchors.cameraUpdateVa != 0;
    input.cameraRollBound            = mc::cameraRollAvailable();
    input.hasFirstPersonHandsAnchors = anchors.hasFirstPersonHandsAnchors();
    input.firstPersonHandsBound      = input.hasFirstPersonHandsAnchors && hooks.hands;
    input.hasObserverSkinHudAnchors = anchors.hasObserverSkinHudAnchors() && anchors.hasActorEnumerationAnchors()
                                   && anchors.hasItemInUseComponentAnchors() && anchors.levelGetRuntimeEntityVa != 0;
    input.observerSkinHudBound = st.updateHooked && rt.hasActorEnumerationBinding() && input.hasObserverSkinHudAnchors
                              && platform::android::detail::observerBindingsReady(anchors);
    input.particleTickHooked         = hooks.particle;
    input.particleAgingBound         = input.hasParticleAgingAnchors && input.particleTickHooked;
    input.particleAgingReady         = input.particleAgingBound && input.initialized && !input.stopping;
    input.createPacketHooked                                      = st.createPacketHooked;

    input.hasClientTickAnchors       = anchors.ciUpdateVa != 0 && anchors.levelTickVa != 0;
    input.hasWorldLaunchAnchors      = anchors.hasWorldLaunchHooks();
    input.hasDimensionChangeAnchors  = anchors.hasDimensionTeleportHooks() && anchors.hasDimensionAckHooks();
    input.hasSubChunkDirectAnchors   = anchors.hasSubChunkDirectHooks();
    input.hasCoreCameraAnchors       = anchors.hasCoreCameraHooks();
    input.hasSolidSkyAnchors         = anchors.hasSolidSkyHooks();
    input.hasSeekFreezeAnchors       = anchors.hasSeekFreezeHooks();
    input.hasEntityRenderAnchors     = anchors.hasEntityRenderHooks();
    input.hasResourcePackRepoAnchors = anchors.hasResourcePackRepoHooks();
    input.hasFmodCaptureAnchors      = anchors.hasFullFmodExportHooks();
    input.hasExportClockAnchors      = anchors.hasExportFrameHooks();
    input.hasScreenPreviewAnchors    = anchors.hasScreenPreviewHooks();
    input.hasBlockRaycastAnchors     = anchors.hasBlockRaycastHooks();
    input.hasPacketCaptureAnchors    = anchors.hasPacketHooks();
    input.hasPacketCodecAnchors      = anchors.packets.hasAllPacketLayouts() && anchors.vtableBinaryStream != 0
                               && anchors.vtableReadOnlyBinaryStream != 0 && anchors.packetGetIdSlot >= 0
                               && anchors.packetReadSlot >= 0 && anchors.packetWriteSlot >= 0
                               && anchors.mcPacketsCreatePacketVa != 0;
    input.hasPackEmbeddingAnchors = anchors.hasResourcePackRepoHooks();

    input.updateHooked        = st.updateHooked;
    input.levelTickHooked     = st.levelTickHooked;
    input.serverSubTickHooked = st.serverSubTickHooked;
    input.loopbackSendHooked  = st.packetHooked;
    // World launch dispatches through update; session objects are checked separately.
    input.worldLaunchHooksInstalled =
        st.updateHooked && input.hasWorldLaunchAnchors && (!st.hasClient || !st.hasScreenModel || st.worldLaunchReady);
    input.cameraPosHooked            = rt.isCameraRenderInstalled();
    input.fovHooked                  = input.cameraPosHooked;
    input.solidSkyHooked             = rt.isSolidSkyHooked() && rt.isWorldEnvHooked();
    input.seekFreezeHooked           = rt.isSeekFreezeHooked();
    input.entityRenderHooksInstalled = rt.isEntityRenderHooksInstalled();
    input.containerKeepOpenAvailable = rt.isContainerKeepOpenAvailable();
    input.fmodHooksInstalled         = st.fmodNrtHooked;
    input.exportClockHooksInstalled  = rt.isExportClockHooksInstalled();
    input.mcUpdateGraphicsHooked     = rt.isMcUpdateGraphicsHooked();
    input.clientTickBound            = true;
    input.packetCaptureBound         = true;
    input.packetReplayBound          = true;
    input.worldLaunchBound           = true;
    input.dimensionChangeBound       = true;
    if (auto error = chunkPrerequisite(rt)) input.chunkInjectionPrereqError = error;
    else if (!rt.hasSubChunkDirectHooks()) input.chunkInjectionPrereqError = "Direct subchunk hooks unavailable";
    input.chunkInjectionBound     = input.chunkInjectionPrereqError.empty();
    input.hasWorldSnapshotAnchors = !anchors.worldSnapshotAnchorError();
    if (auto error = snapshotPrerequisite(rt)) input.worldSnapshotPrereqError = error;
    input.worldSnapshotBound            = input.hasWorldSnapshotAnchors && input.worldSnapshotPrereqError.empty();
    const bool actorTransform           = anchors.actorStateVectorOff >= 0 && anchors.actorRotationOff >= 0;
    input.hasEntityInterpolationAnchors = anchors.hasActorEnumerationAnchors() && anchors.levelFetchEntityVa
                                       && anchors.levelGetRuntimeEntityVa && actorTransform;
    if (!input.hasEntityInterpolationAnchors) input.entityInterpolationPrereqError = "Actor lookup anchors missing";
    else if (!rt.hasActorEnumerationBinding()) input.entityInterpolationPrereqError = "Actor enumeration unavailable";
    input.entityInterpolationBound = input.entityInterpolationPrereqError.empty();
    input.seekFreezeBound          = input.seekFreezeHooked;
    if (!input.hasCoreCameraAnchors) input.observerPosePrereqError = "Core camera anchors missing";
    else if (!actorTransform || !anchors.ciGetLocalPlayerVa)
        input.observerPosePrereqError = "Observer transform unavailable";
    else if (!input.cameraPosHooked) input.observerPosePrereqError = "Camera render hooks unavailable";
    input.observerPoseBound     = input.observerPosePrereqError.empty();
    bool const recording = mode == game::PacketCaptureMode::Recording || mode == game::PacketCaptureMode::Passive
                        || mode == game::PacketCaptureMode::Paused;
    if (recording) {
        input.hasPersistentBlockAnchors = input.hasPersistentItemAnchors = anchors.hasPersistentNbtExtractAnchors();
        // WorldCapture requests both packet families whenever either flag is set.
        bool const extract = mc::persistentItemExtractionReady(rt); // Includes the block palette and NBT writer.
        input.persistentBlocksReady = input.persistentBlocksBound = extract;
        input.persistentItemsReady = input.persistentItemsBound = extract;
    } else {
        input.persistentBlocksBound = input.persistentItemsBound = true;
    }
    input.solidSkyBound         = true;
    input.resourcePacksBound    = true;
    input.subjectHiddenBound    = rt.isSubjectHidingInstalled();
    input.memoryAudioReady      = game::memoryAudioAvailable();
    input.memoryAudioBound = input.memoryAudioReady;
    input.packetCodecBound = rt.isPacketCodecReady();
#else
    input.preloaderBackendAvailable = false;
#endif
    return input;
}

} // namespace

std::shared_ptr<game::CapabilitySnapshot const> cachedCapabilities(game::Context& c, game::CapabilityBits* bits) {
    // One runtime, one bounded slot. The context generation prevents reuse after a restart.
    auto const st = capabilityStatus();
    using Key = decltype(capabilityKey(c, st));
    struct Cache {
        std::mutex                                mutex;
        std::optional<Key>                        inputs;
        std::shared_ptr<game::CapabilitySnapshot const> snapshot;
        game::CapabilityBits                            cachedBits{};

        std::shared_ptr<game::CapabilitySnapshot const> read(game::CapabilityBits* out) const noexcept {
            if (!out) return snapshot;
            *out = cachedBits;
            return {};
        }
    };
    static Cache cache;
    auto const   inputs = capabilityKey(c, st);
    {
        std::lock_guard lock(cache.mutex);
        if (cache.inputs == inputs) return cache.read(bits);
    }

    // No cache lock across runtime probes or callbacks.
    auto input        = measureCapabilities(std::get<game::PacketCaptureMode>(inputs), st, mc::RefreshReason::Manual);
    input.gameVersion = game::system::gameVersion(c);
    auto report       = mc::evaluateAndroidCapabilities(input);
    auto const stable = inputs == capabilityKey(c, capabilityStatus());
    std::shared_ptr<game::CapabilitySnapshot const> snapshot;
    {
        std::lock_guard lock(cache.mutex);
        if (stable && cache.inputs == inputs) return cache.read(bits);
        report.snapshot.revision = ++c.revision;
        snapshot = std::make_shared<game::CapabilitySnapshot const>(report.snapshot);
        auto const measuredBits = game::capabilityBitsOf(*snapshot);
        if (bits) *bits = measuredBits;
        if (stable) {
            cache.inputs     = inputs;
            cache.snapshot   = snapshot;
            cache.cachedBits = measuredBits;
        }
    }
    auto key = report.snapshot.gameVersion + '\0' + report.majorLine + '\0' + report.buildIdHex + '\0'
             + std::to_string(report.availableCount()) + '\0' + std::to_string(report.unavailableCount());
    for (auto const& entry : report.entries) {
        if (!entry.state.available) key += '\0' + entry.primitive + '\0' + entry.state.reason;
    }
    bool changed;
    {
        std::lock_guard lock(c.mutex);
        changed = c.lastCapabilitiesLogKey != key;
        if (changed) c.lastCapabilitiesLogKey = std::move(key);
    }
    if (changed) {
        const auto formatted = mc::formatAndroidStartupReport(report);
        std::size_t pos      = 0;
        while (pos < formatted.size()) {
            const auto next = formatted.find('\n', pos);
            const auto end  = next == std::string::npos ? formatted.size() : next;
            if (end > pos) {
                playback::log::info(c, "{}", std::string_view(formatted).substr(pos, end - pos));
            }
            pos = next == std::string::npos ? formatted.size() : next + 1;
        }
    }
    return snapshot;
}

template <class F, class T>
static bool deliver(game::Context& c, F game::Events::* member, T const& value) {
    std::shared_ptr<game::Events>        events;
    std::shared_ptr<game::CallbackFence> fence;
    {
        std::lock_guard lock(c.mutex);
        events = c.events;
        fence  = c.fence;
    }
    game::CallbackLease lease(fence);
    if (!lease.owner || !events || !((*events).*member)) return false;
    try {
        ((*events).*member)(value);
        return true;
    } catch (...) {
        return false;
    }
}
bool dispatchClientTick(game::Context& c, game::TickSample const& sample) {
    auto tick = sample;
    {
        std::lock_guard lock(c.mutex);
        if (c.simulation.gateClientTicks && !c.claimedGrant) return false;
        tick.offlineTick = c.claimedGrant;
    }
    return deliver(c, &game::Events::tick, tick);
}
void dispatchClientUpdate(game::Context& c, game::ClientUpdateSample const& sample) {
    (void)game::audio::drainReceipts(c);
    deliver(c, &game::Events::update, sample);
}
void dispatchPacket(game::Context& c, game::PacketView const& packet) {
    namespace ids = core::protocol::PacketIds;
    constexpr uint16_t playerHotbar = 48, inventoryContent = 49, inventorySlot = 50;
    std::optional<int32_t> target;
    core::protocol::ActorSpawnIds removed{};
    if (packet.packetId == ids::RemoveActor && !packet.synthetic && packet.direction == game::PacketDirection::Inbound)
        removed = game::resolveEquipmentRemoval(c, packet.guard, packet.payload);
    {
        std::lock_guard lock(c.mutex);
        if (c.mode == game::PacketCaptureMode::Off) return;
        if (c.mode == game::PacketCaptureMode::ReplayRequests
            && (packet.direction != game::PacketDirection::Outbound
                || packet.packetId != core::protocol::PacketIds::SubChunkRequestPacket))
            return;
        if (!packet.synthetic && packet.direction == game::PacketDirection::Inbound
            && packet.guard.generation == c.generation && packet.guard.sessionId == game::runtime().worldSessionId()) {
            auto& state = c.observed;
            if (state.session != packet.guard.sessionId || packet.packetId == ids::StartGame) {
                state = {};
                state.session = packet.guard.sessionId;
            }
            auto bytes = packet.payload;
            switch (packet.packetId) {
            case ids::SetActorData: {
                // Retrying a truncated 26.6x packet as legacy can turn the second type tag into air.
                bool const duplicate = anchors_detail::detectMajorLine(game::runtime().anchors()) == "26.6x";
                auto update = core::protocol::parseActorAir(bytes, duplicate);
                if (update && update->runtimeId) {
                    // Flags-only packets can change BREATHING without either air short changing.
                    state.air[update->runtimeId].merge(update->air);
                }
                break;
            }
            case ids::StartGame: {
                core::protocol::StartGameEnvironmentValues env;
                if (core::protocol::parseStartGameEnvironment(bytes, env)) {
                    state.daylightCycle = env.gameRuleDoDaylightCycle && !env.daylightLocked;
                    state.weatherCycle = env.gameRuleDoWeatherCycle;
                }
                break;
            }
            case ids::SetTime:
                if (auto t = core::protocol::parseSetTime(bytes)) state.time = t->time;
                break;
            case ids::GameRulesChanged:
                if (auto rules = core::protocol::parseGameRulesChanged(bytes)) {
                    for (auto const& rule : rules->rules) {
                        if (rule.type != core::protocol::GameRuleType::Bool) continue;
                        if (rule.name == "dodaylightcycle" || rule.name == "doDaylightCycle") state.daylightCycle = rule.boolValue;
                        if (rule.name == "doweathercycle" || rule.name == "doWeatherCycle") state.weatherCycle = rule.boolValue;
                    }
                }
                break;
            case ids::DimensionDataPacket: {
                std::vector<game::DimensionProfile> profiles;
                if (core::protocol::parseDimensionDataPacket(bytes, profiles)) state.definitions.emplace(bytes);
                break;
            }
            case ids::ChangeDimension:
                if (auto change = core::protocol::parseChangeDimension(bytes); change && change->dimensionId >= 0)
                    target = change->dimensionId;
                break;
            case playerHotbar:
                if (!bytes.empty() && bytes.size() <= 16) state.hotbar = game::Packet{playerHotbar, std::string(bytes)};
                break;
            case inventoryContent:
            case inventorySlot: {
                // Keep the native full-container image followed by the last update per slot.
                // Other container IDs describe transient screens, not the player's inventory.
                auto container = core::protocol::readVarUInt(bytes);
                if (!container || (*container != 0 && *container != 119 && *container != 120)) break;
                uint32_t base = static_cast<uint32_t>(*container) << 8;
                uint32_t key = base;
                if (packet.packetId == inventoryContent) {
                    if (bytes.empty() || bytes.size() > 4 * 1024 * 1024) break;
                    state.inventory.erase(state.inventory.lower_bound(base), state.inventory.lower_bound(base + 256));
                } else {
                    auto slot = core::protocol::readVarUInt(bytes);
                    if (!slot || *slot >= (*container == 0 ? 36u : *container == 119 ? 1u : 4u)
                        || bytes.empty() || bytes.size() > 256 * 1024) break;
                    key += 1 + static_cast<uint32_t>(*slot);
                }
                state.inventory[key] = {static_cast<uint16_t>(packet.packetId), std::string(packet.payload)};
                break;
            }
            default:
                if (packet.packetId <= UINT16_MAX) {
                    auto const id = static_cast<uint16_t>(packet.packetId);
                    if (id == ids::RemoveActor && removed.runtimeId) state.air.erase(removed.runtimeId);
                    if (id == ids::AddPlayer) {
                        if (auto player = core::protocol::parseAddPlayerHeader(bytes)) state.air.erase(player->runtimeId);
                    }
                    core::protocol::observeActorEquipment(state.equipment, id, bytes, removed);
                }
                break;
            }
        }
    }
    if (target) dispatchDimensionTransitionPending(c, *target);
    deliver(c, &game::Events::packet, packet);
}
void dispatchSessionChanged(game::Context& c, game::SessionState const& state) {
    if (state.guard != game::currentGuard(c)) return;
    if (c.presentationGuard && *c.presentationGuard != state.guard)
        game::restorePresentation(c, /*dimensionChangeOnly=*/true);
    decltype(c.leases)                expired;
    std::function<void(game::Status)> cancelled;
    std::shared_ptr<std::atomic_bool> observerCancel;
    {
        std::lock_guard lock(c.mutex);
        if (c.session.guard != state.guard) {
            expired.swap(c.leases);
            observerCancel.swap(c.observerCancel);
            cancelled = std::move(c.observerDone);
        }
        c.session = state;
    }
    game::runtime().cancelObserverServerTeleport(observerCancel);
    if (cancelled) try {
            cancelled(game::failure(game::ErrorCode::StaleSession, "setServerObserverFeet", "World changed"));
        } catch (...) {}
    deliver(c, &game::Events::capabilitiesChanged, *cachedCapabilities(c));
    deliver(c, &game::Events::sessionChanged, state);
}
void dispatchMemorySound(game::Context& c, game::MemorySoundEvent const& event) {
    deliver(c, &game::Events::memorySound, event);
}
void dispatchDimensionTransitionPending(game::Context& c, int32_t id) {
    deliver(c, &game::Events::dimensionPending, id);
}
void dispatchLocalViewFrame(game::Context& c, float dt) { deliver(c, &game::Events::localViewSample, dt); }
std::string resolveStartupLocale(game::Context& c) {
    std::string activeLocale = game::system::activeLocale(c);
    auto        preference   = game::system::readPreference(c, game::PreferenceFile::Config);
    if (auto* text = std::get_if<0>(&preference)) {
        if (*text) {
            configuration::Config config;
            config.locale.clear();
            if (configuration::parseConfigJson(**text, config)) {
                if (!config.locale.empty() && config.locale != "auto") activeLocale = std::move(config.locale);
            } else {
                playback::log::warn(c, "Android config.json is malformed; using system locale");
            }
        }
    } else if (auto* error = game::errorOf(preference)) {
        playback::log::warn(c, "Android config.json unavailable ({}); using system locale", error->reason);
    }
    return activeLocale;
}
bool dispatchClientTickWithSync(game::Context& c, int delta, game::WorldGuard& tickGuard, int64_t& tickStartNs) {
    auto const       guard = game::currentGuard(c);
    game::WorldGuard published;
    {
        std::lock_guard lock(c.mutex);
        published = c.session.guard;
    }
    if (guard != published) dispatchSessionChanged(c, game::client::sessionState(c));
    tickGuard   = guard;
    tickStartNs = game::system::steadyNowNs(c);
    return dispatchClientTick(c, {++c.clientTick, delta * .05, tickStartNs, guard, {}});
}
int64_t syncSessionBeforeUpdate(
    game::Context&            c,
    game::SessionState const& previous,
    game::SessionState const& current,
    bool&                     eglReady,
    bool&                     launchReady,
    game::WorldGuard const&   tickGuard,
    int64_t                   tickStartNs
) {
    bool const ready  = AndroidEglOverlay::instance().isEglReady();
    bool const launch = game::runtime().canLaunchReplayWorld();
    if (game::hasSessionStateChanged(previous, current) || ready != eglReady || launch != launchReady) {
        dispatchSessionChanged(c, current);
        eglReady    = ready;
        launchReady = launch;
    }
    bool recordFormClose = false;
    if (current.guard == previous.guard && current.inWorld && previous.screenName == "third_party_server_screen"
        && current.screenName != previous.screenName) {
        std::lock_guard lock(c.mutex);
        recordFormClose = c.mode == game::PacketCaptureMode::Recording;
    }
    if (recordFormClose) {
        // Local form responses have no server echo. ClientboundCloseScreen has an empty body.
        game::PacketView close{};
        close.guard        = current.guard;
        close.connectionId = current.connectionId;
        close.packetId     = core::protocol::PacketIds::ClientboundCloseScreen;
        dispatchPacket(c, close);
    }
    auto const now = game::system::steadyNowNs(c);
    if (tickStartNs && current.guard == tickGuard && now > tickStartNs) {
        constexpr float tickNs   = 50'000'000.f;
        auto const      fraction = static_cast<float>(now - tickStartNs) / tickNs;
        dispatchLocalViewFrame(c, std::clamp(fraction, 0.f, 1.f));
    }
    return now;
}
} // namespace playback::platform::android::mc
