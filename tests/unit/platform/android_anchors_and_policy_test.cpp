// The Windows unit target has no ELF headers or target-wide offline loader define.
// Compile the loader and its caller together in offline mode here. Android links
// these three translation units normally through tests.android_unit.
#ifdef _WIN32
#define PLAYBACK_OFFLINE_ELF_LOADER
#include "playback/platform/android/mc/anchors/AndroidGameAnchors.cpp"
#include "playback/platform/android/mc/anchors/ElfImage.cpp"
#include "playback/platform/android/mc/anchors/RuntimeImage.cpp"
#undef PLAYBACK_OFFLINE_ELF_LOADER
#endif

#include "playback/platform/android/mc/AndroidCapabilityProbe.h"
#include "playback/platform/android/runtime/AndroidGameAnchors.h"
#include "playback/profiles/ActiveProfile.h"
#include "playback/profiles/ProfileBase.h"
#include "testing/test_framework.h"

#include <algorithm>
#include <initializer_list>
#include <iterator>
#include <nlohmann/json.hpp>
#include <string>

namespace playback::platform::android {
namespace {

using Anchors = AndroidGameAnchors;
using Input   = mc::AndroidStartupProbeInput;
using Field   = game::CapabilityState game::CapabilitySnapshot::*;

#ifndef PLAYBACK_PROFILE_ANDROID_ARM64_2660_INCLUDED
// Isolate the fixture from the active profile's detail namespace.
namespace fixture::playback::profiles {
using ::playback::profiles::FieldBinding;
using ::playback::profiles::makeAndroidArm64ProfileBase;
using ::playback::profiles::TargetProfile;
} // namespace fixture::playback::profiles
namespace fixture {
#include "playback/profiles/targets/android_arm64_2660.h"
}
namespace androidProfile = fixture::playback::profiles::detail;
#else
namespace androidProfile = ::playback::profiles::detail;
#endif

TEST(AndroidAnchorsTest, OfflineBaselineFieldsAreUnavailableAtRuntime) {
    auto const& profile = androidProfile::kTargetProfile;
    auto const& fields  = androidProfile::offline_baseline::kOfflineBaselineFields;
    EXPECT_TRUE(profile.fields.empty());
    ASSERT_GT(std::size(fields), 0u);
    for (auto const& field : fields) {
        EXPECT_FALSE(field.key.empty());
        EXPECT_NE(field.offset, profiles::FieldBinding{}.offset) << field.key;
        if (field.key != "android.mc.timer_inlined") EXPECT_GT(field.offset, 0u) << field.key;
        EXPECT_EQ(profile.findField(field.key), nullptr) << field.key;
    }
}

TEST(AndroidAnchorsTest, EmptyImageResolvesNothing) {
    Anchors const a;
    EXPECT_FALSE(a.hasCoreCameraHooks());
    EXPECT_FALSE(a.hasPacketHooks());
    EXPECT_FALSE(a.hasPacketReplayHooks());
    EXPECT_FALSE(a.hasPhase1PacketLayouts());
    EXPECT_FALSE(a.hasPhase2PacketLayouts());
    EXPECT_FALSE(a.hasWorldLaunchHooks());
    EXPECT_FALSE(a.hasWorldTimeHooks());
    EXPECT_FALSE(a.hasLevelSimPauseHooks());
    EXPECT_FALSE(a.hasLocalDimensionHooks());
    EXPECT_FALSE(a.hasDimensionTeleportHooks());
    EXPECT_FALSE(a.hasDimensionAckHooks());
    EXPECT_FALSE(a.hasDimensionTransitionScreenHooks());
    EXPECT_FALSE(a.hasSeekFreezeHooks());
    EXPECT_FALSE(a.hasScreenPreviewHooks());
    EXPECT_FALSE(a.hasBlockRaycastHooks());
    EXPECT_FALSE(a.hasPersistentBlockHooks());
    EXPECT_FALSE(a.hasPersistentItemHooks());
    EXPECT_FALSE(a.hasActorEnumerationAnchors());
    EXPECT_FALSE(a.hasChunkSourceAnchors());
    EXPECT_FALSE(a.hasChunkDirtyAnchors());
    EXPECT_FALSE(a.hasSubChunkRequestAnchors());
    EXPECT_FALSE(a.hasRegistryAnchors());
    EXPECT_FALSE(a.hasDimensionProfileAnchors());
    EXPECT_FALSE(a.hasDimensionManagerAnchors());
    EXPECT_FALSE(a.hasPersistentNbtExtractAnchors());
    EXPECT_FALSE(a.hasWeatherFogAnchors());
    EXPECT_FALSE(a.hasFrameAlphaAnchors());
    EXPECT_FALSE(a.hasCameraRollAnchors());
    EXPECT_FALSE(a.hasFirstPersonHandsAnchors());
    EXPECT_FALSE(a.hasObserverSkinHudAnchors());
    EXPECT_FALSE(a.hasItemInUseComponentAnchors());
    EXPECT_FALSE(a.hasChunkSerializationAnchors());
    EXPECT_FALSE(a.hasItemRegistryScopeAnchors());
    EXPECT_FALSE(a.hasExportFrameHooks());
    EXPECT_FALSE(a.hasSolidSkyHooks());
    EXPECT_FALSE(a.hasParticleClearHooks());
    EXPECT_FALSE(a.hasRenderChunkHooks());
    EXPECT_FALSE(a.hasFmodNrtHooks());
    EXPECT_FALSE(a.hasFullFmodExportHooks());
    EXPECT_FALSE(a.hasEntityRenderHooks());
    EXPECT_FALSE(a.hasParticleRenderHooks());
    EXPECT_FALSE(a.hasSubChunkDirectHooks());
    EXPECT_FALSE(a.hasResourcePackRepoHooks());
    EXPECT_FALSE(a.bgfxExportResizeReady());
    EXPECT_FALSE(a.bgfxOffscreenExportReady());
    EXPECT_FALSE(a.exportViewportReady());
    auto const summary = summarizeAnchors(a);
    EXPECT_GT(summary.total, 0u);
    EXPECT_EQ(summary.resolved, 0u);
    EXPECT_EQ(summary.missing.size(), summary.total);
}

TEST(AndroidAnchorsTest, ScreenPreviewChecksKeepOpenTargetCount) {
    Anchors a;
    a.mcpeFound                          = true;
    a.ciGetCurrentSceneStackVa           = 0x1000;
    a.sceneStackGetTopScreenNameVa       = 0x2000;
    a.sceneStackSchedulePopVa            = 0x3000;
    a.sceneStackGetScheduledPopCountVa   = 0x4000;
    a.sceneStackSchedulePopSlot          = 0;
    a.sceneStackGetScheduledPopCountSlot = 1;
    a.sceneStackIsOnSceneStackSlot       = 64;
    a.sceneStackIsOnSceneStackVa         = 0x8000;

    EXPECT_TRUE(a.hasSceneStackHooks());
    EXPECT_FALSE(a.hasScreenPreviewHooks());
    a.containerIsStillValidVas.push_back(0x5000);
    EXPECT_TRUE(a.hasScreenPreviewHooks());

    auto missingSlot = a;
    missingSlot.sceneStackIsOnSceneStackSlot = -1;
    EXPECT_FALSE(missingSlot.hasSceneStackHooks());
    EXPECT_FALSE(missingSlot.hasScreenPreviewHooks());

    auto missingVa = a;
    missingVa.sceneStackIsOnSceneStackVa = 0;
    EXPECT_FALSE(missingVa.hasSceneStackHooks());
    EXPECT_FALSE(missingVa.hasScreenPreviewHooks());

    a.containerIsStillValidVas.resize(32, 0x6000);
    EXPECT_TRUE(a.hasScreenPreviewHooks());
    a.containerIsStillValidVas.push_back(0x7000);
    EXPECT_FALSE(a.hasScreenPreviewHooks());
}

TEST(AndroidAnchorsTest, PendingChunkLoadsRequireBothSizeOffsets) {
    Anchors a;
    a.lcnhPendingChunksSizeOff = 0;
    EXPECT_FALSE(a.hasPendingChunkLoadsAnchors());
    a.lcnhDeferredCallbacksSizeOff = 0;
    EXPECT_TRUE(a.hasPendingChunkLoadsAnchors());
    a.lcnhPendingChunksSizeOff = -1;
    EXPECT_FALSE(a.hasPendingChunkLoadsAnchors());
}

TEST(AndroidAnchorsTest, EmptyClientChunkRequiresVerifiedByteOffset) {
    Anchors a;
    auto const reportedOffset = [&] {
        return nlohmann::json::parse(a.toJson()).at("offsets").at("levelChunkIsEmptyClientChunkOff");
    };
    EXPECT_EQ(a.levelChunkIsEmptyClientChunkOff, -1);
    EXPECT_FALSE(a.hasLevelChunkIsEmptyClientChunkAnchor());
    EXPECT_TRUE(reportedOffset().is_null());
    for (auto off : {0, 0xfff, 0x2001}) {
        a.levelChunkIsEmptyClientChunkOff = off;
        EXPECT_FALSE(a.hasLevelChunkIsEmptyClientChunkAnchor());
    }
    for (auto off : {0x1000, 0x14ea, 0x154e, 0x151e, 0x1526, 0x15ae, 0x2000}) {
        a.levelChunkIsEmptyClientChunkOff = off;
        EXPECT_TRUE(a.hasLevelChunkIsEmptyClientChunkAnchor());
    }
    a.levelChunkIsEmptyClientChunkOff = 0x15ae;
    EXPECT_EQ(reportedOffset().get<std::string>(), "0x15ae");
}

// Use zero for every valid slot/offset to catch accidental truthiness checks.
struct Requirement {
    char const* name;
    void (*set)(Anchors&, bool);
};

#define REQUIRED(field, value)                                                                                         \
    Requirement {                                                                                                      \
        #field, [](Anchors& a, bool present) { a.field = present ? value : Anchors{}.field; }                          \
    }
#define VA(field)   REQUIRED(field, 0x1234u)
#define SLOT(field) REQUIRED(field, 0)

constexpr Requirement sky[] = {
    REQUIRED(mcpeFound, true),
    VA(sceneClearPassCreateVa),
    VA(sceneClearPassExecuteVa),
    REQUIRED(sceneClearPassNameArgIndex, 1),
    VA(lrcRenderSkyVa),
    VA(lrcRenderCloudsVa),
    SLOT(lrpCameraUnderLiquidOff)
};
constexpr Requirement frame[] = {
    REQUIRED(mcpeFound, true),
    SLOT(mgGameRendererOff),
    VA(gameRendererRenderCurrentFrameVa),
    SLOT(gameRendererLowFreqUIRenderOff),
    SLOT(ciSetThrottlingSlot),
    VA(ciSetThrottlingVa),
    SLOT(ciThrottlingEnabledOff),
    SLOT(ciThrottlingTickFreqOff),
    SLOT(ciThrottlingRenderFreqOff)
};
constexpr Requirement entities[] = {
    REQUIRED(mcpeFound, true),
    VA(actorRenderDispatcherRender6Va),
    VA(actorRenderDispatcherRender3Va),
    SLOT(actorSpatialNetworkDataOff)
};
constexpr Requirement subChunks[] = {
    REQUIRED(mcpeFound, true),
    SLOT(subChunkStateOff),
    VA(subChunkResetLightsVa),
    VA(subChunkResetVa),
    VA(subChunkSetBlocksToUniformVa),
    VA(levelChunkDeserializeSubChunkVa),
    VA(levelChunkDeserializeBiomesVa),
    VA(levelChunkDeserializeBorderBlocksVa),
    VA(levelChunkGetSubChunkVa),
    REQUIRED(subChunkStride, 1)
};
constexpr Requirement particles[] = {VA(particleEngineRenderVa), VA(particleSystemEngineRenderVa)};
constexpr Requirement packs[]     = {
    REQUIRED(mcpeFound, true),
    SLOT(mgGetResourcePackRepoSlot),
    VA(mgGetResourcePackRepoVa),
    SLOT(mgResourcePackRepoOff),
    SLOT(ciGetResourcePackRepoSlot),
    VA(ciGetResourcePackRepoVa),
    VA(vtableResourcePackRepository),
    SLOT(rprRefreshPacksSlot),
    VA(rprRefreshPacksVa),
    SLOT(rprIsResourcePackLoadedSlot),
    VA(rprIsResourcePackLoadedVa),
    SLOT(rprAddWorldPackSourceSlot),
    VA(rprAddWorldPackSourceVa),
    SLOT(rprCurrentWorldPathOff),
    SLOT(rprAddWorldResourcePacksSlot),
    VA(rprAddWorldResourcePacksVa),
    SLOT(rprRemovePacksLoadedFromWorldSlot),
    VA(rprRemovePacksLoadedFromWorldVa)
};
constexpr Requirement nrt[] = {
    REQUIRED(mcpeFound, true),
    VA(vtableSoundSystemFMOD),
    SLOT(ssfUpdateThunkSlot),
    VA(ssfUpdateThunkVa),
    SLOT(ssfFmodSystemOff),
    SLOT(ssfUpdateSlot),
    VA(ssfUpdateVa),
    SLOT(ssfEnabledOff),
    VA(ssfStreamPauseVa)
};
constexpr Requirement fullExport[] = {
    VA(ssfUpdateVa),
    VA(ssfUpdateThunkVa),
    VA(ssfStreamPauseVa),
    VA(ssfEnableVa),
    VA(ssfSetOutputDeviceVa),
    SLOT(ssfFmodSystemOff)
};
constexpr Requirement raycast[] = {
    REQUIRED(mcpeFound, true),
    VA(ciGetLocalPlayerVa),
    VA(actorGetDimensionBlockSourceVa),
    VA(vtableBlockSource),
    SLOT(dimGetBlockSourceSlot),
    VA(dimGetBlockSourceVa),
    SLOT(dimBlockSourceOff),
    SLOT(blockSourceClipParamsSlot),
    SLOT(blockSourceClipSlot),
    VA(blockSourceClipVa),
    VA(hitResultWeakRefReleaseVa)
};
constexpr Requirement blocks[] = {
    REQUIRED(mcpeFound, true),
    VA(ciGetLevelVa),
    VA(clientLevelGetDimensionVa),
    SLOT(dimensionChunkSourceOff),
    VA(networkChunkSourceGetExistingChunkVa),
    SLOT(networkChunkSourceStorageOff),
    SLOT(levelChunkLoadStateOff),
    REQUIRED(levelChunkStateLoadedVal, 1),
    SLOT(dimensionHeightRangeOff),
    VA(ciGetLocalPlayerVa),
    VA(actorGetDimensionBlockSourceVa),
    VA(vtableBlockSource),
    VA(vtableStringByteInput),
    VA(vtableCompoundTag),
    VA(compoundTagDeletingDtorVa),
    VA(nbtIoReadVa),
    SLOT(blockSerializationIdOff),
    VA(vtableBinaryStream),
    VA(vtableVarIntDataOutput),
    VA(compoundTagWriteVa),
    VA(tryGetBlockFromNbtVa),
    SLOT(blockSourceGetBlockSlot),
    VA(blockSourceGetBlockVa),
    SLOT(blockSourceGetExtraBlockSlot),
    VA(blockSourceGetExtraBlockVa),
    SLOT(blockSourceSetBlockSlot),
    VA(blockSourceSetBlockVa),
    SLOT(blockSourceSetExtraBlockSlot),
    VA(blockSourceSetExtraBlockVa)
};
constexpr Requirement serialization[] = {
    VA(subChunkSerializeVa),
    VA(subChunkIsPlaceHolderVa),
    VA(levelChunkGetSubChunkVa),
    VA(levelChunkSerializeBiomesVa),
    VA(levelChunkSerializeBorderBlocksVa),
    VA(levelChunkSerializeBlockEntitiesVa),
    VA(levelChunkPopulateHeightMapVa),
    VA(vtableVarIntDataOutput)
};
constexpr Requirement inlinePlaceholder[] = {
    VA(placeholderBlockLookupVa), VA(placeholderBlockRegVa), VA(placeholderBlockNameVa), SLOT(subChunkBlocksOff)
};
constexpr Requirement inlineSerializer[] = {
    VA(subChunkNetworkBlockWriteCbVa), SLOT(subChunkBlocksOff), SLOT(subChunkAbsoluteIndexOff)
};
constexpr Requirement inlineLookup[] = {SLOT(levelChunkSubChunksOff), REQUIRED(subChunkStride, 1)};
constexpr Requirement inlineHeightMap[] = {SLOT(levelChunkHeightMapOff)};
constexpr Requirement dimensions[] = {
    SLOT(levelDimensionMgrPtrOff),
    SLOT(levelDimensionMgrSubOff),
    VA(dimensionManagerRegisterVa),
    VA(dimensionManagerRegisterFactoryVa),
    VA(dimensionDefGroupInsertVa)
};
#undef SLOT
#undef VA
#undef REQUIRED

Anchors resolved(auto const& requirements) {
    Anchors a;
    for (auto const& field : requirements) field.set(a, true);
    return a;
}

void checkEachRequired(auto const& requirements, bool (Anchors::*predicate)() const noexcept) {
    auto a = resolved(requirements);
    ASSERT_TRUE((a.*predicate)()) << requirements[0].name;
    for (auto const& field : requirements) {
        field.set(a, false);
        EXPECT_FALSE((a.*predicate)()) << field.name;
        field.set(a, true);
    }
}

TEST(AndroidAnchorsTest, OnlyVerifiedClearPassNameArgumentsAreAccepted) {
    checkEachRequired(sky, &Anchors::hasSolidSkyHooks);
    auto a = resolved(sky);
    for (int index : {-2, -1, 0, 1, 2, 3, 4, 5, 6, 31}) {
        a.sceneClearPassNameArgIndex = index;
        EXPECT_EQ(a.hasSolidSkyHooks(), index == 1 || index == 3 || index == 4) << index;
    }
}

TEST(AndroidAnchorsTest, ExportFrameRequiresLowFrequencyOffsetWithOrWithoutSetter) {
    checkEachRequired(frame, &Anchors::hasExportFrameHooks);
    auto a = resolved(frame);
    EXPECT_EQ(a.gameRendererSetLowFreqUIRenderVa, 0u);
    EXPECT_TRUE(a.hasExportFrameHooks());
    a.gameRendererSetLowFreqUIRenderVa = 0x1234;
    EXPECT_TRUE(a.hasExportFrameHooks());
    // Saving and restoring the original byte requires the offset even with a setter.
    a.gameRendererLowFreqUIRenderOff = -1;
    EXPECT_FALSE(a.hasExportFrameHooks());
}

TEST(AndroidAnchorsTest, LegacyEntityRenderAndInlineSubChunkStateNeedNoOptionalMethods) {
    checkEachRequired(entities, &Anchors::hasEntityRenderHooks);
    auto actor = resolved(entities);
    EXPECT_EQ(actor.actorRenderDispatcherRender5Va, 0u);
    actor.actorRenderDispatcherRender5Va = 0x1234;
    actor.actorRenderDispatcherRender3Va = 0;
    EXPECT_FALSE(actor.hasEntityRenderHooks());

    checkEachRequired(subChunks, &Anchors::hasSubChunkDirectHooks);
    auto chunk = resolved(subChunks);
    EXPECT_EQ(chunk.subChunkStateGetVa, 0u);
    EXPECT_EQ(chunk.subChunkStateSetVa, 0u);
    chunk.subChunkStride = 0;
    EXPECT_FALSE(chunk.hasSubChunkDirectHooks());
    chunk.subChunkStride     = 1;
    chunk.subChunkStateGetVa = chunk.subChunkStateSetVa = 0x1234;
    chunk.subChunkStateOff                              = -1;
    EXPECT_FALSE(chunk.hasSubChunkDirectHooks());
}

TEST(AndroidAnchorsTest, RenderingPacksAndAudioRequireEachIndependentField) {
    checkEachRequired(particles, &Anchors::hasParticleRenderHooks);
    checkEachRequired(packs, &Anchors::hasResourcePackRepoHooks);
    checkEachRequired(nrt, &Anchors::hasFmodNrtHooks);
    checkEachRequired(fullExport, &Anchors::hasFullFmodExportHooks);
}

TEST(AndroidAnchorsTest, WorldOperationsRequireEachIndependentField) {
    checkEachRequired(raycast, &Anchors::hasBlockRaycastHooks);
    checkEachRequired(blocks, &Anchors::hasPersistentBlockHooks);
    auto block               = resolved(blocks);
    block.compoundTagWriteVa = 0;
    block.nbtIoWriteVa       = 0x1234;
    EXPECT_TRUE(block.hasPersistentBlockHooks());
    checkEachRequired(serialization, &Anchors::hasChunkSerializationAnchors);
    checkEachRequired(dimensions, &Anchors::hasDimensionManagerAnchors);
}

TEST(AndroidAnchorsTest, JsonAndSummaryTrackRawFieldsSeparatelyFromReadiness) {
    auto a           = resolved(particles);
    a.mcpeFound      = true;
    a.mcpePath       = "path/\"quoted\"\\lib.so";
    a.loadBias       = 0x1000;
    auto const total = summarizeAnchors(Anchors{}).total;
    for (bool complete : {true, false}) {
        a.particleSystemEngineRenderVa = complete ? 0x1abc : 0;
        auto const summary             = summarizeAnchors(a);
        EXPECT_EQ(summary.total, total);
        EXPECT_EQ(summary.resolved, complete ? 2u : 1u);
        EXPECT_EQ(summary.missing.size(), total - summary.resolved);
        auto const& missing = summary.missing;
        EXPECT_EQ(std::find(missing.begin(), missing.end(), "particleSystemEngineRenderVa") == missing.end(), complete);
        auto const json = nlohmann::json::parse(a.toJson());
        ASSERT_TRUE(json.is_object());
        EXPECT_TRUE(json.at("mcpeFound").get<bool>());
        EXPECT_EQ(json.at("mcpePath").get<std::string>(), a.mcpePath);
        EXPECT_EQ(json.at("hasParticleRenderHooks").get<bool>(), complete);
        EXPECT_FALSE(json.at("hasSolidSkyHooks").get<bool>());
        auto const& rvas = json.at("rvas");
        EXPECT_EQ(rvas.at("particleEngineRender").get<std::string>(), "0x234");
        if (complete) {
            EXPECT_EQ(rvas.at("particleSystemEngineRender").get<std::string>(), "0xabc");
        } else {
            EXPECT_TRUE(rvas.at("particleSystemEngineRender").is_null());
        }
    }
}

Input readyInput() {
    Input p;
    for (auto flag :
         {&Input::preloaderBackendAvailable,
          &Input::initialized,
          &Input::anchorsResolved,
          &Input::hasLevel,
          &Input::hasClientInstance,
          &Input::hasScreenModel,
          &Input::eglReady,
          &Input::resourcePackRepoReady,
          &Input::fmodMixerAvailable,
          &Input::persistentChunkCodecReady,
          &Input::packetCaptureReady,
          &Input::packetCodecReady,
          &Input::packEmbeddingReady,
          &Input::asyncExportReady,
          &Input::packetReplayReady,
          &Input::persistentBlocksReady,
          &Input::persistentItemsReady,
          &Input::memoryAudioReady,
          &Input::nativeSpatialAudioReady,
          &Input::particleAgingReady,

          &Input::hasColumnStateAnchors,
          &Input::hasItemRegistryAnchors,
          &Input::hasDefinitionInsertAnchors,
          &Input::hasRegistrationAnchors,
          &Input::hasClientTickAnchors,
          &Input::hasWorldLaunchAnchors,
          &Input::hasDimensionChangeAnchors,
          &Input::hasCoreCameraAnchors,
          &Input::hasCameraRollAnchors,
          &Input::hasSeekFreezeAnchors,
          &Input::hasEntityInterpolationAnchors,
          &Input::hasObserverSkinHudAnchors,
          &Input::hasFirstPersonHandsAnchors,
          &Input::hasScreenPreviewAnchors,
          &Input::hasPacketCaptureAnchors,
          &Input::hasPacketCodecAnchors,
          &Input::hasPacketReplayAnchors,
          &Input::hasPersistentItemAnchors,
          &Input::hasParticleAgingAnchors,

          &Input::updateHooked,
          &Input::levelTickHooked,
          &Input::serverSubTickHooked,
          &Input::loopbackSendHooked,
          &Input::worldLaunchHooksInstalled,
          &Input::cameraPosHooked,
          &Input::fovHooked,
          &Input::solidSkyHooked,
          &Input::seekFreezeHooked,
          &Input::mcUpdateGraphicsHooked,
          &Input::entityRenderHooksInstalled,
          &Input::particleRenderHooked,
          &Input::containerKeepOpenAvailable,
          &Input::fmodHooksInstalled,
          &Input::exportClockHooksInstalled,
          &Input::createPacketHooked,
          &Input::particleTickHooked,

          &Input::readColumnStateBound,
          &Input::serializeItemRegistryBound,
          &Input::installDimensionDefinitionBound,
          &Input::registerDimensionBound,
          &Input::readDimensionDefinitionsBound,
          &Input::columnRetentionBound,
          &Input::inventoryAndHudBound,
          &Input::serverObserverFeetBound,
          &Input::frameCaptureBound,
          &Input::offlineRenderBound,
          &Input::clientTickBound,
          &Input::worldLaunchBound,
          &Input::dimensionChangeBound,
          &Input::chunkInjectionBound,
          &Input::persistentChunksBound,
          &Input::worldSnapshotBound,
          &Input::observerPoseBound,
          &Input::cameraRollBound,
          &Input::hideParticlesBound,
          &Input::solidSkyBound,
          &Input::seekFreezeBound,
          &Input::subjectHiddenBound,
          &Input::entityInterpolationBound,
          &Input::observerSkinHudBound,
          &Input::firstPersonHandsBound,
          &Input::resourcePacksBound,
          &Input::fmodCaptureBound,
          &Input::exportClockBound,
          &Input::screenPreviewBound,
          &Input::blockRaycastBound,
          &Input::packetCaptureBound,
          &Input::packetCodecBound,
          &Input::packEmbeddingBound,
          &Input::asyncExportBound,
          &Input::packetReplayBound,
          &Input::persistentBlocksBound,
          &Input::persistentItemsBound,
          &Input::memoryAudioBound,
          &Input::nativeSpatialAudioBound,
          &Input::particleAgingBound}) {
        p.*flag = true;
    }
    return p;
}

Anchors policyAnchors() {
    Anchors a;
    auto    add = [&](auto const& group) {
        for (auto const& field : group) field.set(a, true);
    };
    add(sky);
    add(frame);
    add(entities);
    add(subChunks);
    add(particles);
    add(packs);
    add(nrt);
    add(fullExport);
    add(blocks);
    add(raycast);
    add(serialization);
    a.levelChunkSerializeSubChunkBlockEntitiesVa = 1;
    a.startGameBlockPropertiesOff = 0;
    a.digestServerBlockPropertiesVa = 1;
    a.cnhHandleItemRegistryPacketVa = a.itemRegistryApplyVa = 1;
    a.cnhHandleDimensionDataPacketVa = a.dimensionDefGroupLookupVa = a.levelGetRuntimeActorListVa = 1;
    a.levelRuntimeActorMgrOff = a.levelRuntimeActorListOff = a.actorIsAliveSlot = 0;
    a.actorRemovedOff = a.actorTryCreateAddActorPacketSlot = 0;
    return a;
}

TEST(AndroidAnchorsTest, LegacyChunkSnapshotRequiresEveryInlineComponent) {
    checkEachRequired(inlinePlaceholder, &Anchors::hasSubChunkPlaceHolderAnchor);
    checkEachRequired(inlineSerializer, &Anchors::hasSubChunkSerializeAnchor);
    checkEachRequired(inlineLookup, &Anchors::hasLevelChunkGetSubChunkAnchor);
    checkEachRequired(inlineHeightMap, &Anchors::hasPopulateHeightMapAnchor);

    auto a = policyAnchors();
    a.subChunkSerializeVa = a.subChunkIsPlaceHolderVa = 0;
    a.levelChunkGetSubChunkVa = a.levelChunkPopulateHeightMapVa = 0;
    a.levelChunkSerializeBiomesIsClosure = true;
    auto add = [&](auto const& group) {
        for (auto const& field : group) field.set(a, true);
    };
    add(inlinePlaceholder);
    add(inlineSerializer);
    add(inlineLookup);
    add(inlineHeightMap);
    ASSERT_TRUE(a.hasChunkSerializationAnchors());
    ASSERT_FALSE(a.worldSnapshotAnchorError());
    auto dropEach = [&](auto const& group) {
        for (auto const& field : group) {
            field.set(a, false);
            EXPECT_FALSE(a.hasChunkSerializationAnchors()) << field.name;
            field.set(a, true);
        }
    };
    dropEach(inlinePlaceholder);
    dropEach(inlineSerializer);
    dropEach(inlineLookup);
    dropEach(inlineHeightMap);
    a.subChunkStride = 0;
    EXPECT_FALSE(a.hasLevelChunkGetSubChunkAnchor());
    a.subChunkStride = 1;
    a.dimensionHeightRangeOff = -1;
    EXPECT_FALSE(a.hasDimensionProfileAnchors());
    EXPECT_TRUE(a.worldSnapshotAnchorError() != nullptr);
}

// Feed the production probe the same predicate results as the client, keeping
// unrelated runtime prerequisites satisfied even when one anchor disappears.
Input probeInput(Anchors const& a) {
    auto p                       = readyInput();
    p.anchorsResolved            = a.mcpeFound;
    p.hasHideParticlesAnchors    = a.hasParticleRenderHooks();
    p.hasSolidSkyAnchors         = a.hasSolidSkyHooks();
    p.hasExportClockAnchors      = a.hasExportFrameHooks();
    p.hasFmodCaptureAnchors      = a.hasFullFmodExportHooks();
    p.hasEntityRenderAnchors     = a.hasEntityRenderHooks();
    p.hasResourcePackRepoAnchors = p.hasPackEmbeddingAnchors = a.hasResourcePackRepoHooks();
    p.hasSubChunkDirectAnchors                               = a.hasSubChunkDirectHooks();
    p.hasBlockRaycastAnchors                                 = a.hasBlockRaycastHooks();
    p.hasPersistentBlockAnchors                              = a.hasPersistentBlockHooks();
    p.hasPersistentChunkAnchors                              = a.hasChunkSerializationAnchors() && a.vtableBinaryStream;
    p.hasWorldSnapshotAnchors                                = !a.worldSnapshotAnchorError();
    if (auto error = a.worldSnapshotAnchorError()) p.worldSnapshotPrereqError = error;
    return p;
}

TEST(AndroidAnchorPolicyTest, MissingImageBlocksEveryCapabilityEvenWithInstalledHooks) {
    auto const report = mc::evaluateAndroidCapabilities(probeInput(Anchors{}));
    ASSERT_EQ(report.entries.size(), 40u);
    EXPECT_EQ(report.availableCount(), 0u);
    for (auto const& entry : report.entries) {
        EXPECT_FALSE(entry.resolved) << entry.primitive;
        EXPECT_FALSE(entry.state.available) << entry.primitive;
        EXPECT_EQ(entry.state.reason, "libminecraftpe.so runtime anchors not resolved") << entry.primitive;
    }
}

void expectOnlyUnavailable(Input const& p, std::initializer_list<Field> affected) {
    auto const report = mc::evaluateAndroidCapabilities(p);
    ASSERT_EQ(report.entries.size(), 40u);
    EXPECT_EQ(report.unavailableCount(), affected.size()) << mc::formatAndroidStartupReport(report);
    for (auto field : affected) {
        auto const& state = report.snapshot.*field;
        EXPECT_FALSE(state.available) << state.primitive;
        EXPECT_FALSE(state.reason.empty()) << state.primitive;
    }
    for (auto const& entry : report.entries) {
        auto const& state = entry.state;
        if (state.available) {
            EXPECT_TRUE(state.reason.empty()) << entry.primitive;
        } else if (entry.primitive == "playMemorySound") {
            EXPECT_EQ(state.reason, "Memory audio not ready");
        } else if (entry.primitive == "captureLiveWorldSnapshot") {
            EXPECT_EQ(state.reason, p.worldSnapshotPrereqError);
        } else {
            EXPECT_EQ(state.reason, "Required anchor unresolved for " + state.primitive);
        }
    }
}

TEST(AndroidAnchorPolicyTest, SingleAnchorLossAffectsOnlyConsumersAndTheirAggregates) {
    using S          = game::CapabilitySnapshot;
    auto const ready = policyAnchors();
    expectOnlyUnavailable(probeInput(ready), {});
    auto drop = [&](auto member, std::initializer_list<Field> affected, char const* snapshotError = nullptr) {
        auto a    = ready;
        a.*member = Anchors{}.*member;
        if (snapshotError) EXPECT_STREQ(a.worldSnapshotAnchorError(), snapshotError);
        expectOnlyUnavailable(probeInput(a), affected);
    };
    drop(&Anchors::particleSystemEngineRenderVa, {&S::hideParticles});
    drop(&Anchors::sceneClearPassNameArgIndex, {&S::solidSky});
    drop(&Anchors::lrpCameraUnderLiquidOff, {&S::solidSky});
    drop(&Anchors::gameRendererLowFreqUIRenderOff, {&S::exportClock, &S::offlineRender});
    drop(&Anchors::actorSpatialNetworkDataOff, {&S::subjectHidden});
    drop(&Anchors::subChunkStateOff, {&S::chunkInjection});
    drop(&Anchors::rprRefreshPacksVa, {&S::resourcePacks, &S::packEmbedding});
    drop(&Anchors::blockSourceClipVa, {&S::blockRaycast});
    drop(&Anchors::nbtIoReadVa, {&S::persistentBlocks});
    drop(&Anchors::blockSerializationIdOff, {&S::persistentBlocks});
    drop(&Anchors::compoundTagWriteVa, {&S::persistentBlocks});
    drop(&Anchors::blockSourceGetBlockSlot, {&S::persistentBlocks});
    drop(&Anchors::blockSourceGetBlockVa, {&S::persistentBlocks});
    drop(&Anchors::blockSourceGetExtraBlockSlot, {&S::persistentBlocks});
    drop(&Anchors::blockSourceGetExtraBlockVa, {&S::persistentBlocks});
    drop(&Anchors::vtableBinaryStream, {&S::persistentBlocks, &S::persistentChunks});
    drop(
        &Anchors::vtableVarIntDataOutput,
        {&S::persistentBlocks, &S::persistentChunks, &S::worldSnapshot},
        "VarIntDataOutput vtable unresolved"
    );
    drop(&Anchors::levelChunkLoadStateOff, {&S::persistentBlocks});
    drop(&Anchors::levelChunkStateLoadedVal, {&S::persistentBlocks});
    std::initializer_list<Field> const shared = {&S::persistentBlocks, &S::worldSnapshot};
    drop(&Anchors::ciGetLevelVa, shared, "ciGetLevel unresolved");
    drop(&Anchors::clientLevelGetDimensionVa, shared, "clientLevelGetDimension unresolved");
    drop(&Anchors::dimensionChunkSourceOff, shared, "Chunk source anchors unresolved");
    drop(&Anchors::networkChunkSourceGetExistingChunkVa, shared, "Chunk source anchors unresolved");
    drop(&Anchors::networkChunkSourceStorageOff, shared, "Chunk source anchors unresolved");
    drop(&Anchors::dimensionHeightRangeOff, shared, "Dimension profile anchors unresolved");
    drop(&Anchors::subChunkSerializeVa, {&S::persistentChunks, &S::worldSnapshot}, "subChunkSerialize unresolved");
    drop(&Anchors::ssfStreamPauseVa, {&S::fmodCapture});
    drop(&Anchors::ssfSetOutputDeviceVa, {&S::fmodCapture});
    // The capture policy consumes full export readiness, independently of NRT-only slots.
    drop(&Anchors::ssfUpdateSlot, {});
    auto p             = probeInput(ready);
    p.memoryAudioReady = false;
    expectOnlyUnavailable(p, {&S::memoryAudio});
}

} // namespace
} // namespace playback::platform::android
