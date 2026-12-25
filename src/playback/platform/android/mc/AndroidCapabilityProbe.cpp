#include "playback/platform/android/mc/AndroidCapabilityProbe.h"
#include "playback/FeatureHost.h"

#include <sstream>
#include <string_view>

namespace playback::platform::android::mc {
namespace {

std::string_view refreshName(RefreshReason reason) {
    switch (reason) {
    case RefreshReason::Startup:
        return "Startup";
    case RefreshReason::WorldEnter:
        return "WorldEnter";
    case RefreshReason::WorldLeave:
        return "WorldLeave";
    case RefreshReason::DimensionChange:
        return "DimensionChange";
    case RefreshReason::ResourcePackMount:
        return "ResourcePackMount";
    case RefreshReason::Manual:
        return "Manual";
    }
    return "unknown";
}

std::string_view globalError(const AndroidStartupProbeInput& input) {
    if (input.stopping) return "Android runtime is stopping";
    if (!input.preloaderBackendAvailable) return "Android preloader hook backend unavailable";
    if (!input.initialized) return "Android runtime not initialized";
    if (!input.anchorsResolved) return "libminecraftpe.so runtime anchors not resolved";
    return {};
}

struct Hooks {
    bool        installed;
    const char* name;
};

} // namespace

std::size_t AndroidStartupProbeReport::availableCount() const noexcept {
    std::size_t count = 0;
    for (const auto& entry : entries) {
        if (entry.state.available) ++count;
    }
    return count;
}

std::size_t AndroidStartupProbeReport::unavailableCount() const noexcept { return entries.size() - availableCount(); }

AndroidStartupProbeReport evaluateAndroidCapabilities(const AndroidStartupProbeInput& input) {
    AndroidStartupProbeReport report;
    auto&                     snapshot = report.snapshot;
    snapshot.revision                  = input.revision;
    snapshot.gameVersion               = input.gameVersion.empty() ? "unknown" : input.gameVersion;
    report.majorLine                   = input.majorLine;
    report.buildIdHex                  = input.buildIdHex;
    report.reason                      = input.reason;
    report.entries.reserve(40);

    const auto error = globalError(input);
    const auto add   = [&](game::CapabilityState& field,
                         const char*            primitive,
                         bool                   anchors,
                         Hooks                  hooks,
                         bool                   bound,
                         std::string_view       prerequisite = {},
                         std::string_view       anchorError  = {}) {
        auto& entry        = report.entries.emplace_back();
        entry.primitive    = primitive;
        entry.resolved     = input.anchorsResolved && anchors;
        entry.installed    = hooks.installed;
        entry.runtimeReady = prerequisite.empty();
        auto& state        = entry.state;
        state.version      = snapshot.gameVersion;
        state.primitive    = entry.primitive;
        if (!error.empty()) {
            state.reason = error;
        } else if (!entry.resolved) {
            if (!anchorError.empty()) state.reason = anchorError;
            else state.reason = "Required anchor unresolved for " + entry.primitive;
        } else if (!entry.installed) {
            state.reason = "Required hook not installed for " + entry.primitive + " (" + hooks.name + ")";
        } else if (!entry.runtimeReady) {
            state.reason = prerequisite;
        } else if (!bound) {
            state.reason = "Android game boundary primitive not yet bound: " + entry.primitive;
        } else {
            state.available = true;
        }
        field = state;
    };

    const auto&            p = input;
    const std::string_view session =
        p.hasClientInstance && p.hasScreenModel ? "" : "ClientInstance or MinecraftScreenModel not observed";
    const std::string_view egl   = p.eglReady ? "" : "EGL surface not ready";
    const std::string_view codec = p.persistentChunkCodecReady ? "" : "Persistent chunk codec not ready";
    const std::string_view mixer = p.fmodMixerAvailable ? "" : "FMOD live mixer unavailable";
    std::string_view       packs = p.lastResourcePackMountError;
    if (packs.empty() && !p.resourcePackRepoReady) packs = "ResourcePackRepository not ready";

    // Direct game-thread operations depend on the update hook that dispatches them.
    const Hooks update{p.updateHooked, "ciUpdate"};
    const Hooks loopback{p.loopbackSendHooked, "loopbackSend"};
    const Hooks noHookRequired{true, ""};
    const Hooks tick{p.levelTickHooked && p.updateHooked, "levelTick/ciUpdate"};
    const Hooks launch{p.worldLaunchHooksInstalled, "worldLaunch"};
    const Hooks dimension{p.serverSubTickHooked && p.loopbackSendHooked, "serverSubTick/loopbackSend"};
    const Hooks camera{p.cameraPosHooked && p.fovHooked, "cameraPos/fov"};
    const Hooks entities{p.entityRenderHooksInstalled, "entityRender3/5/6"};
    const Hooks sky{p.solidSkyHooked, "sceneClearPass/sky/clouds"};
    const Hooks freeze{p.seekFreezeHooked && p.mcUpdateGraphicsHooked, "seekFreeze/mcUpdateGraphics"};
    const Hooks preview{p.updateHooked && p.containerKeepOpenAvailable, "ciUpdate/containerKeepOpen"};
    const Hooks container{p.containerKeepOpenAvailable, "containerKeepOpen"};
    const Hooks audio{p.fmodHooksInstalled, "fmod"};
    const Hooks clock{p.exportClockHooksInstalled && p.mcUpdateGraphicsHooked, "exportClock/mcUpdateGraphics"};
    const std::string_view previewError = !egl.empty() || p.hasClientInstance ? egl : "ClientInstance not observed";

    add(snapshot.clientTick, "clientTick", p.hasClientTickAnchors, tick, p.clientTickBound);
    add(snapshot.worldLaunch, "launchReplayWorld", p.hasWorldLaunchAnchors, launch, p.worldLaunchBound, session);
    add(snapshot.dimensionChange, "changeDimension", p.hasDimensionChangeAnchors, dimension, p.dimensionChangeBound);
    const auto level = p.hasLevel ? "" : "No active Level";
    add(snapshot.readColumnState, "readColumnState", p.hasColumnStateAnchors, update, p.readColumnStateBound, level);
    add(snapshot.serializeItemRegistry,
        "serializeItemRegistry",
        p.hasItemRegistryAnchors,
        update,
        p.serializeItemRegistryBound,
        level);
    add(snapshot.installDimensionDefinition,
        "installDimensionDefinition",
        p.hasDefinitionInsertAnchors,
        update,
        p.installDimensionDefinitionBound,
        level);
    add(snapshot.registerDimension,
        "registerDimension",
        p.hasRegistrationAnchors,
        update,
        p.registerDimensionBound,
        level);
    add(snapshot.readDimensionDefinitions,
        "readDimensionDefinitions",
        true,
        update,
        p.readDimensionDefinitionsBound,
        level);
    add(snapshot.columnRetention, "retainColumn", true, update, p.columnRetentionBound, level);
    add(snapshot.inventoryAndHud, "readInventoryAndHud", true, update, p.inventoryAndHudBound, level);
    add(snapshot.serverObserverFeet,
        "setServerObserverFeet",
        p.hasDimensionChangeAnchors,
        dimension,
        p.serverObserverFeetBound,
        level);
    add(snapshot.frameCapture, "requestFrameCapture", true, noHookRequired, p.frameCaptureBound, egl);
    add(snapshot.offlineRender, "renderSample", p.hasExportClockAnchors, clock, p.offlineRenderBound, egl);
    add(snapshot.chunkInjection,
        "applySubChunk",
        p.hasSubChunkDirectAnchors,
        update,
        p.chunkInjectionBound,
        p.chunkInjectionPrereqError);
    add(snapshot.persistentChunks,
        "writePersistentChunk",
        p.hasPersistentChunkAnchors,
        update,
        p.persistentChunksBound,
        codec);
    std::string_view snapshotError = p.worldSnapshotPrereqError;
    if (snapshotError.empty() && !p.packetCodecReady) snapshotError = "packetCodec unavailable";
    add(snapshot.worldSnapshot,
        "captureLiveWorldSnapshot",
        p.hasWorldSnapshotAnchors,
        update,
        p.worldSnapshotBound,
        snapshotError,
        p.worldSnapshotPrereqError);
    add(snapshot.observerPose,
        "setCameraOverride",
        p.hasCoreCameraAnchors,
        camera,
        p.observerPoseBound,
        p.observerPosePrereqError);
    add(snapshot.cameraRoll, "cameraRoll", p.hasCameraRollAnchors, camera, p.cameraRollBound);
    add(snapshot.hideParticles,
        "hideParticles",
        p.hasHideParticlesAnchors,
        {p.particleRenderHooked, "particleRender"},
        p.hideParticlesBound);
    add(snapshot.solidSky, "solidSky", p.hasSolidSkyAnchors, sky, p.solidSkyBound);
    add(snapshot.seekFreeze, "seekFreeze", p.hasSeekFreezeAnchors, freeze, p.seekFreezeBound, egl);
    add(snapshot.subjectHidden, "setSubjectHidden", p.hasEntityRenderAnchors, entities, p.subjectHiddenBound);
    add(snapshot.entityInterpolation,
        "resetEntityInterpolation",
        p.hasEntityInterpolationAnchors,
        update,
        p.entityInterpolationBound,
        p.entityInterpolationPrereqError);
    add(snapshot.observerSkinHud,
        "setObserverSkinAndHud",
        p.hasObserverSkinHudAnchors,
        container,
        p.observerSkinHudBound);
    add(snapshot.firstPersonHands,
        "setFirstPersonHandsVisible",
        p.hasFirstPersonHandsAnchors,
        entities,
        p.firstPersonHandsBound);
    add(snapshot.resourcePacks,
        "mountReplayArchivePacks",
        p.hasResourcePackRepoAnchors,
        update,
        p.resourcePacksBound,
        packs);
    add(snapshot.fmodCapture, "startCapture", p.hasFmodCaptureAnchors, audio, p.fmodCaptureBound, mixer);
    add(snapshot.exportClock, "setExportClockOverride", p.hasExportClockAnchors, clock, p.exportClockBound, egl);
    add(snapshot.screenPreview,
        "requestFrameCapture",
        p.hasScreenPreviewAnchors,
        preview,
        p.screenPreviewBound,
        previewError);
    add(snapshot.blockRaycast, "requestBlockPick", p.hasBlockRaycastAnchors, update, p.blockRaycastBound);
    add(snapshot.packetCapture,
        "packetCapture",
        p.hasPacketCaptureAnchors,
        loopback,
        p.packetCaptureBound,
        p.packetCaptureReady ? "" : "Packet capture not ready");
    add(snapshot.packetCodec,
        "packetCodec",
        p.hasPacketCodecAnchors,
        noHookRequired,
        p.packetCodecBound,
        p.packetCodecReady ? "" : "Packet codec not ready");
    const std::string_view embedding = !p.resourcePackRepoReady ? "ResourcePackRepository not ready"
                                     : p.packEmbeddingReady     ? ""
                                                                : "Pack embedding not ready";
    add(snapshot.packEmbedding, "packEmbedding", p.hasPackEmbeddingAnchors, update, p.packEmbeddingBound, embedding);
    // Archive writing uses the recorder worker, independently of EGL and video rendering.
    add(snapshot.asyncExport,
        "asyncExport",
        true,
        noHookRequired,
        p.asyncExportBound,
        p.asyncExportReady ? "" : "Async export pipeline not ready");
    add(snapshot.packetReplay,
        "sendPacketToClient",
        p.hasPacketReplayAnchors,
        {p.updateHooked && p.createPacketHooked, "ciUpdate/createPacket"},
        p.packetReplayBound,
        p.packetReplayReady ? "" : "Packet replay not ready");
    add(snapshot.persistentBlocks,
        "applyPersistentBlockUpdates",
        p.hasPersistentBlockAnchors,
        update,
        p.persistentBlocksBound,
        p.persistentBlocksReady ? "" : "Persistent block writes not ready");
    add(snapshot.persistentItems,
        "applyPersistentItemUpdate",
        p.hasPersistentItemAnchors,
        update,
        p.persistentItemsBound,
        p.persistentItemsReady ? "" : "Persistent item writes not ready");
    add(snapshot.memoryAudio,
        "playMemorySound",
        true,
        noHookRequired,
        p.memoryAudioBound,
        p.memoryAudioReady ? "" : "Memory audio not ready");
    add(snapshot.nativeSpatialAudio,
        "setListener",
        true,
        noHookRequired,
        p.nativeSpatialAudioBound,
        p.nativeSpatialAudioReady ? "" : "Spatial audio not ready");
    add(snapshot.particleAging,
        "setParticleAgingPaused",
        p.hasParticleAgingAnchors,
        {p.particleTickHooked, "particleTick"},
        p.particleAgingBound,
        p.particleAgingReady ? "" : "Particle aging not ready");
    auto require = [&](game::CapabilityState& aggregate, std::initializer_list<game::CapabilityState const*> leaves) {
        for (auto leaf : leaves) {
            if (leaf->available) continue;
            for (auto& item : report.entries)
                if (item.primitive == aggregate.primitive) item.state = *leaf;
            aggregate = *leaf;
            break;
        }
    };
    require(
        snapshot.worldSnapshot,
        {&snapshot.readColumnState,
         &snapshot.serializeItemRegistry,
         &snapshot.inventoryAndHud,
         &snapshot.packetCodec}
    );
    require(snapshot.registerDimension, {&snapshot.installDimensionDefinition});
    require(snapshot.chunkInjection, {&snapshot.readColumnState, &snapshot.columnRetention, &snapshot.packetReplay});
    require(snapshot.offlineRender, {&snapshot.exportClock, &snapshot.frameCapture});
    return report;
}

std::string formatAndroidStartupReport(const AndroidStartupProbeReport& report) {
    std::ostringstream out;
    out << "Android capabilities version=" << report.snapshot.gameVersion << " majorLine=" << report.majorLine
        << " buildId=" << report.buildIdHex << " reason=" << refreshName(report.reason)
        << " revision=" << report.snapshot.revision << " available=" << report.availableCount()
        << " unavailable=" << report.unavailableCount();
    // Primitive names can be shared; use the same unique IDs as the feature change log.
    for (const auto& feature : FeatureHost::evaluate(report.snapshot)) {
        out << ' ' << feature.id << '=' << (feature.status == FeatureStatus::Enabled ? "true" : "false");
    }
    for (const auto& entry : report.entries) {
        if (entry.state.available) continue;
        out << '\n'
            << entry.primitive << " [resolved=" << entry.resolved << "/installed=" << entry.installed
            << "/ready=" << entry.runtimeReady << "] " << entry.state.reason;
    }
    return out.str();
}

} // namespace playback::platform::android::mc
