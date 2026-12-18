#pragma once

#include "playback/game/Client.h"
#include "playback/game/System.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace playback::platform::android {
class AndroidGameRuntime;
}

namespace playback::platform::android::mc {

[[nodiscard]] bool persistentChunkCodecReady(AndroidGameRuntime const&);
[[nodiscard]] bool persistentChunksBound(AndroidGameRuntime const&);
[[nodiscard]] bool persistentBlockExtractionReady(AndroidGameRuntime const&);
[[nodiscard]] bool persistentItemExtractionReady(AndroidGameRuntime const&);
[[nodiscard]] bool cameraRollAvailable() noexcept;
[[nodiscard]] bool particleSuppressionAvailable() noexcept;

enum class RefreshReason { Startup, WorldEnter, WorldLeave, DimensionChange, ResourcePackMount, Manual };

struct AndroidStartupProbeInput {
    std::string   gameVersion;
    std::string   majorLine;
    std::string   buildIdHex;
    std::uint64_t revision{0};
    RefreshReason reason{RefreshReason::Startup};

    bool preloaderBackendAvailable{false};
    bool initialized{false};
    bool stopping{false};
    bool anchorsResolved{false};
    bool hasLevel{}, hasColumnStateAnchors{}, hasItemRegistryAnchors{}, hasDefinitionInsertAnchors{},
        hasRegistrationAnchors{};
    bool readColumnStateBound{}, serializeItemRegistryBound{}, installDimensionDefinitionBound{},
        registerDimensionBound{};
    bool readDimensionDefinitionsBound{}, columnRetentionBound{}, inventoryAndHudBound{}, serverObserverFeetBound{};
    bool frameCaptureBound{}, offlineRenderBound{};

    bool        hasClientInstance{false};
    bool        hasScreenModel{false};
    bool        eglReady{false};
    bool        resourcePackRepoReady{false};
    bool        fmodMixerAvailable{false};
    bool        persistentChunkCodecReady{false};
    bool        packetCaptureReady{false};
    bool        packetCodecReady{false};
    bool        packEmbeddingReady{false};
    bool        asyncExportReady{false}; // Recorder archive worker; independent of the offline video clock.
    bool        packetReplayReady{false};
    bool        persistentBlocksReady{false};
    bool        persistentItemsReady{false};
    bool        memoryAudioReady{false};
    bool        nativeSpatialAudioReady{false};
    bool        particleAgingReady{false};
    std::string lastResourcePackMountError;

    bool hasClientTickAnchors{false};
    bool hasWorldLaunchAnchors{false};
    bool hasDimensionChangeAnchors{false};
    bool hasSubChunkDirectAnchors{false};
    bool hasPersistentChunkAnchors{false};
    bool hasWorldSnapshotAnchors{false};
    bool hasCoreCameraAnchors{false};
    bool hasCameraRollAnchors{false};
    bool hasHideParticlesAnchors{false};
    bool hasSolidSkyAnchors{false};
    bool hasSeekFreezeAnchors{false};
    bool hasEntityRenderAnchors{false};
    bool hasEntityInterpolationAnchors{false};
    bool hasObserverSkinHudAnchors{false};
    bool hasFirstPersonHandsAnchors{false};
    bool hasResourcePackRepoAnchors{false};
    bool hasFmodCaptureAnchors{false};
    bool hasExportClockAnchors{false};
    bool hasScreenPreviewAnchors{false};
    bool hasBlockRaycastAnchors{false};
    bool hasPacketCaptureAnchors{false};
    bool hasPacketCodecAnchors{false};
    bool hasPackEmbeddingAnchors{false};
    bool hasPacketReplayAnchors{false};
    bool hasPersistentBlockAnchors{false};
    bool hasPersistentItemAnchors{false};
    bool hasParticleAgingAnchors{false};

    bool updateHooked{false};
    bool levelTickHooked{false};
    bool serverSubTickHooked{false};
    bool loopbackSendHooked{false};
    bool worldLaunchHooksInstalled{false};
    bool cameraPosHooked{false};
    bool fovHooked{false};
    bool solidSkyHooked{false};
    bool seekFreezeHooked{false};
    bool mcUpdateGraphicsHooked{false};
    bool entityRenderHooksInstalled{false};
    bool particleRenderHooked{false};
    bool containerKeepOpenAvailable{false};
    bool fmodHooksInstalled{false};
    bool exportClockHooksInstalled{false};
    bool createPacketHooked{false};
    bool particleTickHooked{false};

    // Set only when the provider routes the primitive to a working implementation.
    bool clientTickBound{false};
    bool worldLaunchBound{false};
    bool dimensionChangeBound{false};
    bool chunkInjectionBound{false};
    bool persistentChunksBound{false};
    bool worldSnapshotBound{false};
    bool observerPoseBound{false};
    bool cameraRollBound{false};
    bool hideParticlesBound{false};
    bool solidSkyBound{false};
    bool seekFreezeBound{false};
    bool subjectHiddenBound{false};
    bool entityInterpolationBound{false};
    bool observerSkinHudBound{false};
    bool firstPersonHandsBound{false};
    bool resourcePacksBound{false};
    bool fmodCaptureBound{false};
    bool exportClockBound{false};
    bool screenPreviewBound{false};
    bool blockRaycastBound{false};
    bool packetCaptureBound{false};
    bool packetCodecBound{false};
    bool packEmbeddingBound{false};
    bool asyncExportBound{false};
    bool packetReplayBound{false};
    bool persistentBlocksBound{false};
    bool persistentItemsBound{false};
    bool memoryAudioBound{false};
    bool nativeSpatialAudioBound{false};
    bool particleAgingBound{false};

    // Empty when the provider has no additional prerequisite failure to report.
    std::string chunkInjectionPrereqError;
    std::string worldSnapshotPrereqError;
    std::string observerPosePrereqError;
    std::string entityInterpolationPrereqError;
};

struct AndroidCapabilityDiagnostic {
    std::string           primitive;
    bool                  resolved{false};
    bool                  installed{false};
    bool                  runtimeReady{false}; // Session/platform prerequisites, independent of provider binding.
    game::CapabilityState state{};
};

struct AndroidStartupProbeReport {
    game::CapabilitySnapshot                 snapshot;
    std::vector<AndroidCapabilityDiagnostic> entries;
    std::string                              majorLine;
    std::string                              buildIdHex;
    RefreshReason                            reason{RefreshReason::Startup};

    [[nodiscard]] std::size_t availableCount() const noexcept;
    [[nodiscard]] std::size_t unavailableCount() const noexcept;
};

[[nodiscard]] AndroidStartupProbeReport evaluateAndroidCapabilities(const AndroidStartupProbeInput& input);
[[nodiscard]] std::string               formatAndroidStartupReport(const AndroidStartupProbeReport& report);

} // namespace playback::platform::android::mc
