#include "playback/game/sym/GameSymbols.h"
#include "playback/profiles/ProfileBase.h"

#include <array>

namespace playback::profiles {

namespace {

namespace sym = playback::game::sym::keys;

// Unexported game functions on Minecraft.Windows.exe 1.26.60.5.
constexpr std::array<SymbolBinding, 39> kSymbols{{
    {sym::HasFinishedLoading,                       ModuleId::Game, 0x6950D20},
    {sym::ResourceLocationGetFullPath,              ModuleId::Game, 0x398C10 },
    {sym::UpdateAttributesPacketConstructor,        ModuleId::Game, 0x3D8F290},
    {sym::UpdateAttributesPacketPayloadConstructor, ModuleId::Game, 0x3D8EF40},
    {sym::MapGetFullDataPacket,                     ModuleId::Game, 0x83F2F20},
    {sym::GetCameraPosition,                        ModuleId::Game, 0x2CEDAE0},
    {sym::UpdateAttribute,                          ModuleId::Game, 0x2BF4780},
    {sym::AttributeDataConstructor,                 ModuleId::Game, 0x2BEDAF0},
    {sym::AttributeDataDestructor,                  ModuleId::Game, 0x2BEE4E0},
    {sym::MapDataApplyToMap,                        ModuleId::Game, 0x4169670},
    {sym::NetworkItemStackDescriptorGetItemStack,   ModuleId::Game, 0x1AECE70},
    {sym::PlayerIsScoping,                          ModuleId::Game, 0x2E8E50 },
    {sym::HudShowSurvivalUi,                        ModuleId::Game, 0x4B6D2A0},
    {sym::PlayPredictiveSynchronizedSound,          ModuleId::Game, 0x1EC9570},
    {sym::ActorRenderDispatcherRender,              ModuleId::Game, 0x594F420},
    {sym::HudScreenTick,                            ModuleId::Game, 0x4B5EB90},
    {sym::ContainerScreenIsStillValid,              ModuleId::Game, 0x50098C0},
    {sym::RenderItemInHand,                         ModuleId::Game, 0x4E0F610},
    {sym::ShouldRenderFirstPersonObjects,           ModuleId::Game, 0x4E0DBF0},
    {sym::RenderTransparentFirstPerson3DObjects,    ModuleId::Game, 0x4E0DE00},
    {sym::GetCameraTargetActor,                     ModuleId::Game, 0x65A8A40},
    {sym::HudVignetteRender,                        ModuleId::Game, 0x5750F30},
    {sym::TryGetPortalData,                         ModuleId::Game, 0x6F2D140},
    {sym::ActorIsOnFire,                            ModuleId::Game, 0xBC4EC0 },
    {sym::ClientOnTick,                             ModuleId::Game, 0x65A0090},
    {sym::BgfxD3D12Flip,                            ModuleId::Game, 0xE8113B0},
    {sym::BgfxD3D11Flip,                            ModuleId::Game, 0xE800200},
    {sym::BgfxD3D11PreReset,                        ModuleId::Game, 0xE804600},
    {sym::BgfxD3D11PostReset,                       ModuleId::Game, 0xE803E30},
    {sym::BgfxContextInitFinalize,                  ModuleId::Game, 0xBC63080},
    {sym::BgfxContextShutdownBegin,                 ModuleId::Game, 0xBC654A0},
    {sym::DataDrivenModelSetupAttachableNoChecks,   ModuleId::Game, 0x58B7AC0},
    {sym::WeatherTick,                              ModuleId::Game, 0x5E27530},
    {sym::WeatherGetTopSnowBlockPos,                ModuleId::Game, 0x5E29180},
    {sym::LevelChunkGetTopRainBlockPos,             ModuleId::Game, 0x3868920},
    {sym::LevelRendererPlayerTickRain,              ModuleId::Game, 0x538EC80},
    {sym::BiomeRegistryGetBiomesInDimension,        ModuleId::Game, 0x5D68790},
    {sym::GameRulesSetGameRule,                     ModuleId::Game, 0x70F1A0 },
    {sym::LevelDataSetDaylightCycle,                ModuleId::Game, 0x1067B50},
}};

constexpr TargetProfile makeProfile() noexcept {
    auto profile                              = makeWindowsX64ProfileBase("win-x64-26.60", "26.60", 2660);
    profile.fingerprint.peTimeDateStamp       = 0x6AD79EE4;
    profile.fingerprint.peSizeOfCode          = 0x0EEC5A00;
    profile.fingerprint.peMinSizeOfImage      = 0x1383B000;
    profile.fingerprint.expectedBuildLabel    = "Minecraft 1.26.60.5";
    profile.quirks.bgfxFrameLayoutTrusted     = true;
    profile.quirks.requiresGuiScaleSync       = true;
    profile.quirks.usesGameAddressTable       = true;
    profile.quirks.inBlockOverlayInlined      = true;
    profile.quirks.offlineClock               = OfflineClockStrategy::RenderClockOverride;
    profile.quirks.packetHook                 = PacketHookStrategy::VtableSlotPatch;

    // SoundSystemFMOD on 1.26.60.05.
    profile.audioHooks.soundSystemFmodVtableRva = 0xF333930;
    profile.audioHooks.updateFloatSlot          = 63;
    profile.audioHooks.updateFloatRva           = 0x7A743B0;
    profile.audioHooks.setOutputDeviceSlot      = 4;
    profile.audioHooks.setOutputDeviceRva       = 0x7A6AF10;
    profile.audioHooks.enableSlot               = 6;
    profile.audioHooks.enableRva                = 0x7A6C060;
    profile.audioHooks.streamPauseLookup        = StreamPauseLookup::VtableSlot;
    profile.audioHooks.streamPauseSlot          = 74;
    profile.audioHooks.streamPauseRva           = 0x7A77960;

    // Client QPC return RVAs (1.26.60.05).
    profile.renderTimeHooks.siteReturnRvas = {0x562D49E, 0xE84189F, 0xE83F8B1, 0xE8437FD};
    profile.symbols                        = kSymbols;
    return profile;
}

constexpr TargetProfile kProfile = makeProfile();

} // namespace

TargetProfile const& activeTargetProfile() noexcept { return kProfile; }

} // namespace playback::profiles
