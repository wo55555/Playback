#include "playback/FeatureHost.h"
#include "playback/platform/android/mc/AndroidCapabilityProbe.h"
#include "playback/platform/android/runtime/AndroidGameAnchors.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#include "testing/test_framework.h"

#include <cmath>
#include <iterator>
#include <sstream>
#include <string>
#include <unordered_map>

namespace playback::platform::android {
namespace {

using Input    = mc::AndroidStartupProbeInput;
using Snapshot = game::CapabilitySnapshot;
using Reason   = mc::RefreshReason;

struct CapabilityCase {
    const char*           primitive;
    game::CapabilityState Snapshot::* field;
    bool Input::* anchor;
    bool Input::* binding;
};

constexpr CapabilityCase kCases[] = {
    {"clientTick",                  &Snapshot::clientTick,         &Input::hasClientTickAnchors,      &Input::clientTickBound        },
    {"launchReplayWorld",           &Snapshot::worldLaunch,        &Input::hasWorldLaunchAnchors,     &Input::worldLaunchBound       },
    {"changeDimension",             &Snapshot::dimensionChange,    &Input::hasDimensionChangeAnchors, &Input::dimensionChangeBound   },
    {"readColumnState", &Snapshot::readColumnState, &Input::hasColumnStateAnchors, &Input::readColumnStateBound},
    {"serializeItemRegistry", &Snapshot::serializeItemRegistry, &Input::hasItemRegistryAnchors, &Input::serializeItemRegistryBound},
    {"installDimensionDefinition", &Snapshot::installDimensionDefinition, &Input::hasDefinitionInsertAnchors, &Input::installDimensionDefinitionBound},
    {"registerDimension", &Snapshot::registerDimension, &Input::hasRegistrationAnchors, &Input::registerDimensionBound},
    {"readDimensionDefinitions", &Snapshot::readDimensionDefinitions, nullptr, &Input::readDimensionDefinitionsBound},
    {"retainColumn", &Snapshot::columnRetention, nullptr, &Input::columnRetentionBound},
    {"readInventoryAndHud", &Snapshot::inventoryAndHud, nullptr, &Input::inventoryAndHudBound},
    {"setServerObserverFeet", &Snapshot::serverObserverFeet, &Input::hasDimensionChangeAnchors, &Input::serverObserverFeetBound},
    {"requestFrameCapture", &Snapshot::frameCapture, nullptr, &Input::frameCaptureBound},
    {"renderSample", &Snapshot::offlineRender, &Input::hasExportClockAnchors, &Input::offlineRenderBound},
    {"applySubChunk",               &Snapshot::chunkInjection,     &Input::hasSubChunkDirectAnchors,  &Input::chunkInjectionBound    },
    {"writePersistentChunk",
     &Snapshot::persistentChunks,
     &Input::hasPersistentChunkAnchors,
     &Input::persistentChunksBound                                                                                                   },
    {"captureLiveWorldSnapshot",    &Snapshot::worldSnapshot,      &Input::hasWorldSnapshotAnchors,   &Input::worldSnapshotBound     },
    {"setCameraOverride",           &Snapshot::observerPose,       &Input::hasCoreCameraAnchors,      &Input::observerPoseBound      },
    {"cameraRoll",                  &Snapshot::cameraRoll,         &Input::hasCameraRollAnchors,      &Input::cameraRollBound        },
    {"hideParticles",               &Snapshot::hideParticles,      &Input::hasHideParticlesAnchors,   &Input::hideParticlesBound     },
    {"solidSky",                    &Snapshot::solidSky,           &Input::hasSolidSkyAnchors,        &Input::solidSkyBound          },
    {"seekFreeze",                  &Snapshot::seekFreeze,         &Input::hasSeekFreezeAnchors,      &Input::seekFreezeBound        },
    {"setSubjectHidden",            &Snapshot::subjectHidden,      &Input::hasEntityRenderAnchors,    &Input::subjectHiddenBound     },
    {"resetEntityInterpolation",
     &Snapshot::entityInterpolation,
     &Input::hasEntityInterpolationAnchors,
     &Input::entityInterpolationBound                                                                                                },
    {"setObserverSkinAndHud",
     &Snapshot::observerSkinHud,
     &Input::hasObserverSkinHudAnchors,
     &Input::observerSkinHudBound                                                                                                    },
    {"setFirstPersonHandsVisible",
     &Snapshot::firstPersonHands,
     &Input::hasFirstPersonHandsAnchors,
     &Input::firstPersonHandsBound                                                                                                   },
    {"mountReplayArchivePacks",
     &Snapshot::resourcePacks,
     &Input::hasResourcePackRepoAnchors,
     &Input::resourcePacksBound                                                                                                      },
    {"startCapture",                &Snapshot::fmodCapture,        &Input::hasFmodCaptureAnchors,     &Input::fmodCaptureBound       },
    {"setExportClockOverride",      &Snapshot::exportClock,        &Input::hasExportClockAnchors,     &Input::exportClockBound       },
    {"view.screenPreview",          &Snapshot::screenPreview,      &Input::hasScreenPreviewAnchors,   &Input::screenPreviewBound     },
    {"requestBlockPick",            &Snapshot::blockRaycast,       &Input::hasBlockRaycastAnchors,    &Input::blockRaycastBound      },
    {"packetCapture",               &Snapshot::packetCapture,      &Input::hasPacketCaptureAnchors,   &Input::packetCaptureBound     },
    {"packetCodec",                 &Snapshot::packetCodec,        &Input::hasPacketCodecAnchors,     &Input::packetCodecBound       },
    {"packEmbedding",               &Snapshot::packEmbedding,      &Input::hasPackEmbeddingAnchors,   &Input::packEmbeddingBound     },
    {"asyncExport",                 &Snapshot::asyncExport,        nullptr,                           &Input::asyncExportBound       },
    {"sendPacketToClient",          &Snapshot::packetReplay,       &Input::hasPacketReplayAnchors,    &Input::packetReplayBound      },
    {"applyPersistentBlockUpdates",
     &Snapshot::persistentBlocks,
     &Input::hasPersistentBlockAnchors,
     &Input::persistentBlocksBound                                                                                                   },
    {"applyPersistentItemUpdate",
     &Snapshot::persistentItems,
     &Input::hasPersistentItemAnchors,
     &Input::persistentItemsBound                                                                                                    },
    {"playMemorySound",             &Snapshot::memoryAudio,        nullptr,                           &Input::memoryAudioBound       },
    {"setListener",                 &Snapshot::nativeSpatialAudio, nullptr,                           &Input::nativeSpatialAudioBound},
    {"setParticleAgingPaused",      &Snapshot::particleAging,      &Input::hasParticleAgingAnchors,   &Input::particleAgingBound     },
};
static_assert(std::size(kCases) == 40);
static_assert(AndroidGameRuntime::kMaxContainerKeepOpenHooks == 32);

using Field = game::CapabilityState Snapshot::*;
struct Dependency {
    Field aggregate;
    Field leaf;
};

// Aggregates publish the first unavailable prerequisite, in diagnostic priority order.
constexpr Dependency kDependencies[] = {
    {&Snapshot::worldSnapshot, &Snapshot::readColumnState},
    {&Snapshot::worldSnapshot, &Snapshot::serializeItemRegistry},
    {&Snapshot::worldSnapshot, &Snapshot::inventoryAndHud},
    {&Snapshot::worldSnapshot, &Snapshot::packetCodec},
    {&Snapshot::registerDimension, &Snapshot::installDimensionDefinition},
    {&Snapshot::chunkInjection, &Snapshot::readColumnState},
    {&Snapshot::chunkInjection, &Snapshot::columnRetention},
    {&Snapshot::chunkInjection, &Snapshot::packetReplay},
    {&Snapshot::offlineRender, &Snapshot::exportClock},
    {&Snapshot::offlineRender, &Snapshot::frameCapture},
};

std::size_t affectedCount(Field field) {
    std::size_t count = 1;
    for (auto const& dependency : kDependencies) count += dependency.leaf == field;
    return count;
}

struct GateCase {
    bool Input::*         flag;
    game::CapabilityState Snapshot::* field;
    const char*                       name;
};

constexpr GateCase kHooks[] = {
    {&Input::updateHooked,               &Snapshot::clientTick,       "ciUpdate"                    },
    {&Input::levelTickHooked,            &Snapshot::clientTick,       "levelTick"                   },
    {&Input::serverSubTickHooked,        &Snapshot::dimensionChange,  "serverSubTick"               },
    {&Input::loopbackSendHooked,         &Snapshot::dimensionChange,  "loopbackSend"                },
    {&Input::worldLaunchHooksInstalled,  &Snapshot::worldLaunch,      "worldLaunch"                 },
    {&Input::cameraPosHooked,            &Snapshot::observerPose,     "cameraPos"                   },
    {&Input::fovHooked,                  &Snapshot::observerPose,     "fov"                         },
    {&Input::solidSkyHooked,             &Snapshot::solidSky,         "sceneClearPass/sky/clouds"   },
    {&Input::seekFreezeHooked,           &Snapshot::seekFreeze,       "seekFreeze"                  },
    {&Input::mcUpdateGraphicsHooked,     &Snapshot::seekFreeze,       "mcUpdateGraphics"            },
    {&Input::entityRenderHooksInstalled, &Snapshot::subjectHidden,    "entityRender3/5/6"           },
    {&Input::particleRenderHooked,       &Snapshot::hideParticles,    "particleRender"              },
    {&Input::updateHooked,               &Snapshot::observerSkinHud,  "ciUpdate"                    },
    {&Input::fmodHooksInstalled,         &Snapshot::fmodCapture,      "fmod"                        },
    {&Input::exportClockHooksInstalled,  &Snapshot::exportClock,      "exportClock/mcUpdateGraphics"},
    {&Input::mcUpdateGraphicsHooked,     &Snapshot::exportClock,      "exportClock/mcUpdateGraphics"},
    {&Input::updateHooked,               &Snapshot::screenPreview,    "ciUpdate/containerKeepOpen"  },
    {&Input::containerKeepOpenAvailable, &Snapshot::screenPreview,    "ciUpdate/containerKeepOpen"  },
    {&Input::loopbackSendHooked,         &Snapshot::packetCapture,    "loopbackSend"                },
    {&Input::updateHooked,               &Snapshot::packEmbedding,    "ciUpdate"                    },
    {&Input::updateHooked,               &Snapshot::packetReplay,     "ciUpdate"                    },
    {&Input::createPacketHooked,         &Snapshot::packetReplay,     "createPacket"                },
    {&Input::updateHooked,               &Snapshot::persistentBlocks, "ciUpdate"                    },
    {&Input::updateHooked,               &Snapshot::persistentItems,  "ciUpdate"                    },
    {&Input::particleTickHooked,         &Snapshot::particleAging,    "particleTick"                },
};

Input readyInput() {
    Input input;
    input.gameVersion               = "1.26.60";
    input.majorLine                 = "26.60";
    input.buildIdHex                = "aabbccdd";
    input.preloaderBackendAvailable = true;
    input.initialized               = true;
    input.anchorsResolved           = true;
    input.hasClientInstance         = true;
    input.hasLevel                  = true;
    input.hasScreenModel            = true;
    input.eglReady                  = true;
    input.resourcePackRepoReady     = true;
    input.fmodMixerAvailable        = true;
    input.persistentChunkCodecReady = true;
    input.packetCaptureReady        = true;
    input.packetCodecReady          = true;
    input.packEmbeddingReady        = true;
    input.asyncExportReady          = true;
    input.packetReplayReady         = true;
    input.persistentBlocksReady     = true;
    input.persistentItemsReady      = true;
    input.memoryAudioReady          = true;
    input.nativeSpatialAudioReady   = true;
    input.particleAgingReady        = true;
    for (const auto& item : kCases) {
        if (item.anchor) input.*item.anchor = true;
        input.*item.binding = true;
    }
    for (const auto& item : kHooks) input.*item.flag = true;
    return input;
}

void checkSnapshot(const mc::AndroidStartupProbeReport& report) {
    ASSERT_EQ(report.entries.size(), std::size(kCases));
    for (std::size_t i = 0; i < report.entries.size(); ++i) {
        const auto& entry = report.entries[i];
        const auto& field = report.snapshot.*kCases[i].field;
        EXPECT_EQ(entry.primitive, kCases[i].primitive);
        auto expected = kCases[i].primitive;
        for (auto const& [aggregate, leaf] : kDependencies) {
            if (aggregate != kCases[i].field || (report.snapshot.*leaf).available) continue;
            for (auto const& item : kCases) {
                if (item.field == leaf) expected = item.primitive;
            }
            EXPECT_FALSE(entry.state.available);
            EXPECT_EQ(entry.state.reason, (report.snapshot.*leaf).reason);
            break;
        }
        EXPECT_EQ(entry.state.primitive, expected);
        EXPECT_EQ(entry.state.version, report.snapshot.gameVersion);
        EXPECT_EQ(field.version, entry.state.version);
        EXPECT_EQ(field.primitive, entry.state.primitive);
        EXPECT_EQ(field.reason, entry.state.reason);
        EXPECT_EQ(field.available, entry.state.available);
        EXPECT_EQ(field.reason.empty(), field.available);
    }
}

void checkBlocked(const Input& input, const char* reason) {
    const auto report = mc::evaluateAndroidCapabilities(input);
    checkSnapshot(report);
    EXPECT_EQ(report.availableCount(), 0U);
    EXPECT_EQ(report.unavailableCount(), std::size(kCases));
    for (const auto& entry : report.entries) EXPECT_EQ(entry.state.reason, reason);
}

TEST(AndroidObserverPoseTest, FeetRoundTripThroughPlayerEyeHeight) {
    auto check = [](float feet, float expectedEye) {
        float const eye = playerFeetToEyeY(feet);
        EXPECT_LT(std::abs(eye - expectedEye), 1e-5f);
        EXPECT_LT(std::abs(playerEyeToFeetY(eye) - feet), 1e-5f);
    };
    check(64.0f, 65.62f);
    check(66.0f, 67.62f);
}

TEST(AndroidCapabilityProbeTest, DefaultAndGlobalFailuresFollowPriority) {
    Input      input;
    const auto initial = mc::evaluateAndroidCapabilities(input);
    EXPECT_EQ(initial.snapshot.gameVersion, "unknown");
    EXPECT_EQ(initial.snapshot.revision, 0U);
    EXPECT_TRUE(initial.reason == Reason::Startup);
    checkBlocked(input, "Android preloader hook backend unavailable");
    input.stopping = true;
    checkBlocked(input, "Android runtime is stopping");
    input.stopping                  = false;
    input.preloaderBackendAvailable = true;
    checkBlocked(input, "Android runtime not initialized");
    input.initialized = true;
    checkBlocked(input, "libminecraftpe.so runtime anchors not resolved");
    input          = readyInput();
    input.stopping = true;
    checkBlocked(input, "Android runtime is stopping");
}

TEST(AndroidCapabilityProbeTest, EachAnchorIsRequiredEvenAfterInstallation) {
    for (const auto& item : kCases) {
        if (!item.anchor) continue;
        auto input         = readyInput();
        input.*item.anchor = false;
        const auto report  = mc::evaluateAndroidCapabilities(input);
        checkSnapshot(report);
        auto const shared = item.anchor == &Input::hasDimensionChangeAnchors
                         || item.anchor == &Input::hasExportClockAnchors;
        EXPECT_EQ(report.unavailableCount(), shared ? 2U : affectedCount(item.field));
        const auto& state = report.snapshot.*item.field;
        EXPECT_EQ(state.reason, "Required anchor unresolved for " + state.primitive);
    }
}

TEST(AndroidCapabilityProbeTest, AnchorsAloneNeverProveInstallation) {
    Input input;
    input.preloaderBackendAvailable = true;
    input.initialized               = true;
    input.anchorsResolved           = true;
    for (const auto& item : kCases) {
        if (item.anchor) input.*item.anchor = true;
    }
    const auto report = mc::evaluateAndroidCapabilities(input);
    checkSnapshot(report);
    EXPECT_EQ(report.availableCount(), 0U);
    for (std::size_t i = 0; i < report.entries.size(); ++i) {
        const auto& entry = report.entries[i];
        EXPECT_TRUE(entry.resolved);
        if (kCases[i].field == &Snapshot::frameCapture || entry.primitive == "packetCodec"
            || entry.primitive == "asyncExport" || entry.primitive == "playMemorySound" || entry.primitive == "setListener") {
            EXPECT_TRUE(entry.installed);
            EXPECT_FALSE(entry.runtimeReady);
            continue;
        }
        EXPECT_FALSE(entry.installed);
        EXPECT_TRUE(entry.state.reason.starts_with("Required hook not installed for " + entry.state.primitive));
    }
}

TEST(AndroidCapabilityProbeTest, MissingHookIsNamedEvenForPartialInstallation) {
    for (const auto& item : kHooks) {
        auto input         = readyInput();
        input.*item.flag   = false;
        const auto  report = mc::evaluateAndroidCapabilities(input);
        const auto& state  = report.snapshot.*item.field;
        EXPECT_FALSE(state.available);
        EXPECT_TRUE(state.reason.starts_with("Required hook not installed for " + state.primitive));
        EXPECT_TRUE(state.reason.find(item.name, state.reason.find('(')) != std::string::npos);
    }
}

TEST(AndroidCapabilityProbeTest, MissingContainerKeepOpenOnlyBlocksScreenPreview) {
    auto input                       = readyInput();
    input.containerKeepOpenAvailable = false;
    const auto report                = mc::evaluateAndroidCapabilities(input);
    EXPECT_TRUE(report.snapshot.observerSkinHud.available);
    EXPECT_FALSE(report.snapshot.screenPreview.available);
    EXPECT_EQ(report.unavailableCount(), 1U);
}

TEST(AndroidCapabilityProbeTest, HideParticlesRequiresItsOwnRenderHook) {
    auto input                       = readyInput();
    input.entityRenderHooksInstalled = true;
    input.particleRenderHooked       = false;
    const auto entitiesOnly          = mc::evaluateAndroidCapabilities(input);
    EXPECT_TRUE(entitiesOnly.snapshot.subjectHidden.available);
    EXPECT_FALSE(entitiesOnly.snapshot.hideParticles.available);

    input.particleRenderHooked = true;
    EXPECT_TRUE(mc::evaluateAndroidCapabilities(input).snapshot.hideParticles.available);
    input.entityRenderHooksInstalled = false;
    EXPECT_TRUE(mc::evaluateAndroidCapabilities(input).snapshot.hideParticles.available);
}

TEST(AndroidCapabilityProbeTest, PersistentChunksRequireCodecAnchorsAndBinding) {
    const auto ready = readyInput();
    EXPECT_TRUE(mc::evaluateAndroidCapabilities(ready).snapshot.persistentChunks.available);
    for (auto flag : {&Input::persistentChunkCodecReady, &Input::hasPersistentChunkAnchors, &Input::persistentChunksBound}) {
        auto input  = ready;
        input.*flag = false;
        EXPECT_FALSE(mc::evaluateAndroidCapabilities(input).snapshot.persistentChunks.available);
    }
}

TEST(AndroidCapabilityProbeTest, PrerequisitesPrecedeBindingAndPreserveMountErrors) {
    auto input                      = readyInput();
    input.hasClientInstance         = false;
    input.eglReady                  = false;
    input.persistentChunkCodecReady = false;
    input.resourcePackRepoReady     = false;
    input.fmodMixerAvailable        = false;
    input.resourcePacksBound        = false;
    const auto report               = mc::evaluateAndroidCapabilities(input);
    checkSnapshot(report);
    const auto& snapshot = report.snapshot;
    EXPECT_EQ(snapshot.worldLaunch.reason, "ClientInstance or MinecraftScreenModel not observed");
    EXPECT_EQ(snapshot.seekFreeze.reason, "EGL surface not ready");
    EXPECT_EQ(snapshot.exportClock.reason, "EGL surface not ready");
    EXPECT_EQ(snapshot.screenPreview.reason, "EGL surface not ready");
    EXPECT_EQ(snapshot.persistentChunks.reason, "Persistent chunk codec not ready");
    EXPECT_EQ(snapshot.resourcePacks.reason, "ResourcePackRepository not ready");
    EXPECT_EQ(snapshot.fmodCapture.reason, "FMOD live mixer unavailable");
    EXPECT_EQ(snapshot.packEmbedding.reason, "ResourcePackRepository not ready");
    EXPECT_EQ(snapshot.frameCapture.reason, "EGL surface not ready");
    EXPECT_EQ(snapshot.offlineRender.reason, "EGL surface not ready");
    EXPECT_EQ(report.unavailableCount(), 10U);
    for (const auto& entry : report.entries) EXPECT_EQ(entry.runtimeReady, entry.state.available);

    input.eglReady         = true;
    const auto withSurface = mc::evaluateAndroidCapabilities(input);
    EXPECT_EQ(withSurface.snapshot.screenPreview.reason, "ClientInstance not observed");
    EXPECT_TRUE(withSurface.snapshot.exportClock.available);

    input.hasClientInstance          = true;
    input.hasScreenModel             = false;
    input.mcUpdateGraphicsHooked     = false;
    input.resourcePackRepoReady      = true;
    input.lastResourcePackMountError = "Missing pack manifest";
    const auto next                  = mc::evaluateAndroidCapabilities(input);
    EXPECT_EQ(next.snapshot.worldLaunch.reason, "ClientInstance or MinecraftScreenModel not observed");
    EXPECT_EQ(next.snapshot.resourcePacks.reason, input.lastResourcePackMountError);
    EXPECT_TRUE(next.snapshot.screenPreview.available);
    EXPECT_FALSE(next.snapshot.exportClock.available);
}

TEST(AndroidCapabilityProbeTest, RecordingAndReplayPrerequisitesAreIndependentOfBinding) {
    constexpr GateCase prerequisites[] = {
        {&Input::packetCaptureReady,      &Snapshot::packetCapture,      "Packet capture not ready"         },
        {&Input::packetCodecReady,        &Snapshot::packetCodec,        "Packet codec not ready"           },
        {&Input::packEmbeddingReady,      &Snapshot::packEmbedding,      "Pack embedding not ready"         },
        {&Input::asyncExportReady,        &Snapshot::asyncExport,        "Async export pipeline not ready"  },
        {&Input::packetReplayReady,       &Snapshot::packetReplay,       "Packet replay not ready"          },
        {&Input::persistentBlocksReady,   &Snapshot::persistentBlocks,   "Persistent block writes not ready"},
        {&Input::persistentItemsReady,    &Snapshot::persistentItems,    "Persistent item writes not ready" },
        {&Input::memoryAudioReady,        &Snapshot::memoryAudio,        "Memory audio not ready"           },
        {&Input::nativeSpatialAudioReady, &Snapshot::nativeSpatialAudio, "Spatial audio not ready"          },
        {&Input::particleAgingReady,      &Snapshot::particleAging,      "Particle aging not ready"         },
    };
    const Input defaults;
    for (const auto& item : prerequisites) {
        EXPECT_FALSE(defaults.*item.flag);
        auto input        = readyInput();
        input.*item.flag  = false;
        const auto report = mc::evaluateAndroidCapabilities(input);
        checkSnapshot(report);
        EXPECT_EQ(report.unavailableCount(), affectedCount(item.field));
        EXPECT_EQ((report.snapshot.*item.field).reason, item.name);
    }
}

TEST(AndroidCapabilityProbeTest, SnapshotNamesMissingSerializerAnchorsAndRecovers) {
    AndroidGameAnchors anchors;
    anchors.subChunkSerializeVa = anchors.subChunkIsPlaceHolderVa = anchors.levelChunkGetSubChunkVa = 1;
    anchors.levelChunkSerializeBiomesVa = anchors.levelChunkSerializeBorderBlocksVa = 1;
    anchors.levelChunkSerializeBlockEntitiesVa = anchors.levelChunkPopulateHeightMapVa = 1;
    anchors.vtableVarIntDataOutput = anchors.ciGetLocalPlayerVa = 1;
    anchors.ciGetLevelVa = anchors.clientLevelGetDimensionVa = anchors.networkChunkSourceGetExistingChunkVa = 1;
    anchors.dimensionChunkSourceOff = anchors.networkChunkSourceStorageOff = anchors.levelChunkBlockEntitiesOff = 0;
    anchors.startGameBlockPropertiesOff = anchors.dimensionHeightRangeOff = 0;
    anchors.digestServerBlockPropertiesVa = anchors.cnhHandleItemRegistryPacketVa = anchors.itemRegistryApplyVa = 1;
    anchors.cnhHandleDimensionDataPacketVa = anchors.dimensionDefGroupLookupVa = anchors.levelGetRuntimeActorListVa = 1;
    anchors.levelRuntimeActorMgrOff = anchors.levelRuntimeActorListOff = anchors.actorRemovedOff = 0;
    anchors.actorIsAliveSlot = anchors.actorTryCreateAddActorPacketSlot = 0;
    ASSERT_TRUE(anchors.hasChunkSerializationAnchors());
    ASSERT_TRUE(anchors.worldSnapshotAnchorError() == nullptr);
    const auto probe = [&] {
        auto       input              = readyInput();
        const auto error              = anchors.worldSnapshotAnchorError();
        input.hasWorldSnapshotAnchors = input.worldSnapshotBound = !error;
        if (error) input.worldSnapshotPrereqError = error;
        return mc::evaluateAndroidCapabilities(input);
    };
    struct Missing {
        uintptr_t AndroidGameAnchors::* field;
        const char*                     reason;
    };
    constexpr Missing cases[] = {
        {&AndroidGameAnchors::subChunkIsPlaceHolderVa, "subChunkIsPlaceHolder unresolved"  },
        {&AndroidGameAnchors::levelChunkGetSubChunkVa, "levelChunkGetSubChunk unresolved"  },
        {&AndroidGameAnchors::ciGetLocalPlayerVa,      "ciGetLocalPlayer unresolved"       },
        {&AndroidGameAnchors::vtableVarIntDataOutput,  "VarIntDataOutput vtable unresolved"},
    };
    for (const auto& item : cases) {
        anchors.*item.field = 0;
        if (item.field != &AndroidGameAnchors::ciGetLocalPlayerVa) EXPECT_FALSE(anchors.hasChunkSerializationAnchors());
        const auto blocked = probe();
        checkSnapshot(blocked);
        EXPECT_FALSE(blocked.snapshot.worldSnapshot.available);
        EXPECT_EQ(blocked.snapshot.worldSnapshot.reason, item.reason);
        anchors.*item.field = 1;
        EXPECT_TRUE(probe().snapshot.worldSnapshot.available);
    }
    auto input             = readyInput();
    input.packetCodecReady = false;
    const auto state       = mc::evaluateAndroidCapabilities(input).snapshot.worldSnapshot;
    EXPECT_FALSE(state.available);
    EXPECT_EQ(state.primitive, "packetCodec");
    EXPECT_EQ(state.reason, "Packet codec not ready");
    input.packetCodecReady = true;
    EXPECT_TRUE(mc::evaluateAndroidCapabilities(input).snapshot.worldSnapshot.available);
}

TEST(AndroidCapabilityProbeTest, NativePrerequisiteFailuresNameTheMissingPrimitiveAndRecoverIndependently) {
    struct Prerequisite {
        std::string Input::*  error;
        game::CapabilityState Snapshot::* field;
        const char*                       reason;
    };
    constexpr Prerequisite cases[] = {
        {&Input::chunkInjectionPrereqError,      &Snapshot::chunkInjection, "ChunkSource::getExistingChunk unresolved"   },
        {&Input::chunkInjectionPrereqError,      &Snapshot::chunkInjection, "RenderChunkCoordinator::setDirty unresolved"},
        {&Input::chunkInjectionPrereqError,      &Snapshot::chunkInjection, "notifySubChunkRequestManager unavailable"   },
        {&Input::worldSnapshotPrereqError,       &Snapshot::worldSnapshot,  "packetCodec unavailable"                    },
        {&Input::worldSnapshotPrereqError,       &Snapshot::worldSnapshot,  "mcDeleteFn unavailable"                     },
        {&Input::worldSnapshotPrereqError,       &Snapshot::worldSnapshot,  "mcNewFn unavailable"                        },
        {&Input::worldSnapshotPrereqError,       &Snapshot::worldSnapshot,  "VarIntDataOutput vtable unresolved"         },
        {&Input::observerPosePrereqError,        &Snapshot::observerPose,   "syncObserverPosition unavailable"           },
        {&Input::entityInterpolationPrereqError,
         &Snapshot::entityInterpolation,
         "MovementInterpolator::stop unresolved"                                                                         },
    };
    auto input = readyInput();
    for (const auto& item : cases) {
        auto& error = input.*item.error;
        EXPECT_TRUE(error.empty());
        error              = item.reason;
        const auto blocked = mc::evaluateAndroidCapabilities(input);
        checkSnapshot(blocked);
        EXPECT_EQ(blocked.unavailableCount(), 1U);
        const auto& state = blocked.snapshot.*item.field;
        EXPECT_FALSE(state.available);
        EXPECT_EQ(state.reason, item.reason);
        const auto line = state.primitive + " [resolved=1/installed=1/ready=0] " + item.reason;
        EXPECT_TRUE(mc::formatAndroidStartupReport(blocked).find(line) != std::string::npos);

        error.clear();
        const auto recovered = mc::evaluateAndroidCapabilities(input);
        EXPECT_TRUE((recovered.snapshot.*item.field).available);
        EXPECT_TRUE((recovered.snapshot.*item.field).reason.empty());
        EXPECT_EQ(recovered.unavailableCount(), 0U);
    }
}

TEST(AndroidCapabilityProbeTest, EveryPrimitiveNeedsItsOwnBinding) {
    const Input defaults;
    for (const auto& item : kCases) {
        EXPECT_FALSE(defaults.*item.binding);
        auto input          = readyInput();
        input.*item.binding = false;
        const auto report   = mc::evaluateAndroidCapabilities(input);
        checkSnapshot(report);
        EXPECT_EQ(report.availableCount(), std::size(kCases) - affectedCount(item.field));
        for (const auto& entry : report.entries) {
            EXPECT_TRUE(entry.resolved && entry.installed && entry.runtimeReady);
        }
        const auto& state = report.snapshot.*item.field;
        EXPECT_EQ(state.reason, "Android game boundary primitive not yet bound: " + state.primitive);
    }
}

TEST(AndroidCapabilityProbeTest, RefreshUsesCurrentMeasurementsAndCallerRevision) {
    auto input                  = readyInput();
    input.hasScreenModel        = false;
    input.resourcePackRepoReady = false;
    const auto startup          = mc::evaluateAndroidCapabilities(input);
    EXPECT_FALSE(startup.snapshot.worldLaunch.available);
    EXPECT_FALSE(startup.snapshot.resourcePacks.available);

    input.reason = Reason::WorldEnter;
    ++input.revision;
    input.hasScreenModel        = true;
    input.resourcePackRepoReady = true;
    const auto entered          = mc::evaluateAndroidCapabilities(input);
    checkSnapshot(entered);
    EXPECT_TRUE(entered.reason == Reason::WorldEnter);
    EXPECT_EQ(entered.snapshot.revision, 1U);
    EXPECT_EQ(entered.availableCount(), std::size(kCases));
    EXPECT_EQ(entered.unavailableCount(), 0U);

    input.reason = Reason::ResourcePackMount;
    ++input.revision;
    input.lastResourcePackMountError = "Pack version mismatch";
    const auto mounted               = mc::evaluateAndroidCapabilities(input);
    EXPECT_TRUE(mounted.reason == Reason::ResourcePackMount);
    EXPECT_EQ(mounted.snapshot.revision, 2U);
    EXPECT_FALSE(mounted.snapshot.resourcePacks.available);
    EXPECT_EQ(mounted.snapshot.resourcePacks.reason, input.lastResourcePackMountError);

    ++input.revision;
    input.lastResourcePackMountError.clear();
    const auto recovered = mc::evaluateAndroidCapabilities(input);
    EXPECT_EQ(recovered.snapshot.revision, 3U);
    EXPECT_TRUE(recovered.snapshot.resourcePacks.available);
    EXPECT_TRUE(recovered.snapshot.resourcePacks.reason.empty());

    input.reason = Reason::WorldLeave;
    ++input.revision;
    input.hasClientInstance     = false;
    input.resourcePackRepoReady = false;
    const auto left             = mc::evaluateAndroidCapabilities(input);
    EXPECT_TRUE(left.reason == Reason::WorldLeave);
    EXPECT_EQ(left.snapshot.revision, 4U);
    EXPECT_FALSE(left.snapshot.worldLaunch.available);
    EXPECT_FALSE(left.snapshot.resourcePacks.available);
}

TEST(AndroidCapabilityProbeTest, EngineAndUiObserveTheSamePublishedSnapshotAcrossRefreshes) {
    auto         input = readyInput();
    Snapshot     ui;
    game::Events events;
    events.capabilitiesChanged = [&ui](const Snapshot& published) { ui = published; };
    for (const auto reason : {Reason::Startup, Reason::WorldEnter, Reason::ResourcePackMount, Reason::WorldLeave}) {
        input.reason = reason;
        ++input.revision;
        input.hasClientInstance          = reason == Reason::WorldEnter || reason == Reason::ResourcePackMount;
        input.resourcePackRepoReady      = input.hasClientInstance;
        input.lastResourcePackMountError = reason == Reason::ResourcePackMount ? "Pack version mismatch" : "";

        const auto report = mc::evaluateAndroidCapabilities(input);
        checkSnapshot(report);
        const auto& engine = report.snapshot;
        events.capabilitiesChanged(engine);
        EXPECT_EQ(engine.revision, input.revision);
        EXPECT_EQ(ui.revision, engine.revision);
        EXPECT_EQ(ui.gameVersion, engine.gameVersion);
        EXPECT_EQ(engine.screenPreview.available, input.hasClientInstance);
        EXPECT_EQ(ui.resourcePacks.available, reason == Reason::WorldEnter);
        if (reason == Reason::ResourcePackMount) EXPECT_EQ(ui.resourcePacks.reason, input.lastResourcePackMountError);
        for (const auto& item : kCases) {
            const auto& observed = ui.*item.field;
            const auto& state    = engine.*item.field;
            EXPECT_EQ(observed.available, state.available);
            EXPECT_EQ(observed.version, state.version);
            EXPECT_EQ(observed.primitive, state.primitive);
            EXPECT_EQ(observed.reason, state.reason);
        }
    }
}

TEST(AndroidCapabilityProbeTest, SummaryReportsEveryFeatureOnceWithMatchingCounts) {
    for (const auto& item : kCases) {
        auto input          = readyInput();
        input.*item.binding = false;
        const auto report   = mc::evaluateAndroidCapabilities(input);
        const auto text     = mc::formatAndroidStartupReport(report);
        const auto summary  = text.substr(0, text.find('\n'));
        const auto counts   = " available=" + std::to_string(report.availableCount())
                          + " unavailable=" + std::to_string(report.unavailableCount()) + " ";
        const auto pos = summary.find(counts);
        ASSERT_NE(pos, std::string::npos);
        std::istringstream                    fields(summary.substr(pos + counts.size()));
        std::unordered_map<std::string, bool> states;
        std::size_t                           enabled = 0;
        for (std::string token; fields >> token;) {
            const auto eq = token.find('=');
            ASSERT_TRUE(eq != std::string::npos && eq > 0) << token;
            const auto value = token.substr(eq + 1);
            ASSERT_TRUE(value == "true" || value == "false");
            const auto inserted = states.emplace(token.substr(0, eq), value == "true").second;
            ASSERT_TRUE(inserted) << token;
            enabled += value == "true";
        }
        EXPECT_EQ(states.size(), std::size(kCases));
        EXPECT_EQ(enabled, report.availableCount());
        EXPECT_EQ(states.size() - enabled, report.unavailableCount());
        for (const auto& feature : FeatureHost::evaluate(report.snapshot)) {
            ASSERT_TRUE(states.contains(feature.id)) << feature.id;
            EXPECT_EQ(states.at(feature.id), feature.status == FeatureStatus::Enabled) << feature.id;
        }
        if (item.field == &Snapshot::nativeSpatialAudio) {
            EXPECT_TRUE(summary.find(" available=39 unavailable=1 ") != std::string::npos);
            EXPECT_TRUE(summary.find(" native_spatial_audio=false") != std::string::npos);
        }
    }
}

TEST(AndroidCapabilityProbeTest, ReportIncludesMetadataCountsAndExactFailureLines) {
    auto input     = readyInput();
    input.reason   = Reason::Manual;
    input.revision = 42;
    for (const auto& item : kCases) input.*item.binding = false;
    input.hasClientTickAnchors       = false;
    input.worldLaunchHooksInstalled  = false;
    input.lastResourcePackMountError = "Missing pack manifest";
    input.blockRaycastBound          = true;
    const auto report                = mc::evaluateAndroidCapabilities(input);
    const auto text                  = mc::formatAndroidStartupReport(report);
    EXPECT_TRUE(text.find("version=1.26.60 majorLine=26.60 buildId=aabbccdd") != std::string::npos);
    EXPECT_TRUE(text.find("reason=Manual revision=42 available=1 unavailable=39") != std::string::npos);
    EXPECT_TRUE(text.find(" block_raycast=true") != std::string::npos);
    EXPECT_TRUE(text.find("requestBlockPick") == std::string::npos);
    for (const auto& entry : report.entries) {
        if (entry.state.available) continue;
        const auto line = "\n" + entry.primitive + " [resolved=" + (entry.resolved ? "1" : "0")
                        + "/installed=" + (entry.installed ? "1" : "0") + "/ready=" + (entry.runtimeReady ? "1" : "0")
                        + "] " + entry.state.reason;
        EXPECT_TRUE(text.find(line) != std::string::npos);
    }
}

} // namespace
} // namespace playback::platform::android
