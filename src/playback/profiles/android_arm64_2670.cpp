#include "playback/profiles/ProfileBase.h"

#include <array>

namespace playback::profiles {

namespace {

// Itanium ABI symbol / RVA bindings for libminecraftpe.so, libLeviLamina.so, and libfmod.so on Android ARM64 26.70.
// TODO(android-26.70): populate verified Itanium mangled export names and fallback ELF RVAs.
constexpr std::array<SymbolBinding, 0> kSymbols{};

// Struct field offset bindings for Android ARM64 26.70.
constexpr std::array<FieldBinding, 0> kFields{};

constexpr TargetProfile makeProfile() noexcept {
    auto profile = makeAndroidArm64ProfileBase("android-arm64-26.70", "26.70", 2670);

    profile.fingerprint.expectedBuildLabel = "android-arm64-26.70";
    profile.fingerprint.elfBuildIdHex      = {}; // TODO(android-26.70): fill NT_GNU_BUILD_ID from libminecraftpe.so

    profile.quirks.bgfxFrameLayoutTrusted = true;
    profile.quirks.requiresGuiScaleSync   = true;
    profile.quirks.usesGameAddressTable   = true;
    // TODO(android-26.70): switch or confirm AAudio/FMOD capture vs WAV writer when Phase 4 audio hooks are implemented.
    profile.quirks.audioDriver            = AudioDriverStrategy::AutoOrWavWriter;
    profile.quirks.offlineClock           = OfflineClockStrategy::RenderClockOverride;
    profile.quirks.packetHook             = PacketHookStrategy::VtableSlotPatch;

    profile.symbols = kSymbols;
    profile.fields  = kFields;
    return profile;
}

constexpr TargetProfile kProfile = makeProfile();

} // namespace

TargetProfile const& activeTargetProfile() noexcept { return kProfile; }

} // namespace playback::profiles
