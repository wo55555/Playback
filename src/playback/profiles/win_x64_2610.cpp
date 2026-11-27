#include "playback/game/sym/GameSymbols.h"
#include "playback/profiles/ProfileBase.h"

#include <array>

namespace playback::profiles {

namespace {

namespace sym = playback::game::sym::keys;

// Unexported game functions on Minecraft.Windows.exe 1.26.10.4.
constexpr std::array<SymbolBinding, 1> kSymbols{{
    {sym::DataDrivenModelSetupAttachableNoChecks, ModuleId::Game, 0x209F1E0},
}};

constexpr std::array<uint8_t, 10> kSharedClockPrologue{
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20
};

constexpr TargetProfile makeProfile() noexcept {
    auto profile                              = makeWindowsX64ProfileBase("win-x64-26.10", "26.10", 2610);
    profile.fingerprint.expectedBuildLabel    = "Minecraft 1.26.10.4";
    profile.quirks.bgfxFrameLayoutTrusted     = true;
    profile.quirks.requiresGuiScaleSync       = false;
    profile.quirks.usesGameAddressTable       = false;
    profile.quirks.attachableSetupUsesSixArgs = true;
    profile.quirks.packetHook                 = PacketHookStrategy::DirectHandlerHook;

    // SoundSystemFMOD on 1.26.10.04.
    profile.audioHooks.soundSystemFmodVtableRva = 0x922A918;
    profile.audioHooks.updateFloatSlot          = 53;
    profile.audioHooks.updateFloatRva           = 0x6E8A310;
    profile.audioHooks.setOutputDeviceSlot      = 4;
    profile.audioHooks.setOutputDeviceRva       = 0x6E852E0;
    profile.audioHooks.enableSlot               = 6;
    profile.audioHooks.enableRva                = 0x6E86040;
    profile.audioHooks.streamPauseLookup        = StreamPauseLookup::DirectCallSite;
    profile.audioHooks.streamPauseSiteRva       = 0x1057682;
    profile.audioHooks.streamPauseRva           = 0x6E8B410;

    // Client QPC return RVAs (1.26.10.04).
    profile.renderTimeHooks.siteReturnRvas          = {0x16F6EC, 0x7317584, 0x7318A78, 0x731686C};
    profile.renderTimeHooks.sharedClockRva          = 0x16F6D0;
    profile.renderTimeHooks.sharedClockCallerOffset = 0x30;
    profile.renderTimeHooks.vibrantCallerReturnRva  = 0x70DE5D6;
    profile.renderTimeHooks.sharedClockPrologue     = kSharedClockPrologue;
    profile.symbols                                 = kSymbols;
    return profile;
}

constexpr TargetProfile kProfile = makeProfile();

} // namespace

TargetProfile const& activeTargetProfile() noexcept { return kProfile; }

} // namespace playback::profiles
