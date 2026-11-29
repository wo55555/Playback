#include "playback/profiles/ProfileBase.h"

#include <array>

namespace playback::profiles {

namespace {

// The 26.20 SDK headers mis-align m_blitKeys/m_blitItem/m_frameCache; walk from m_renderItem[0].
constexpr size_t kBgfxFrameCounterOffsetFromRenderItem = 8388608u  // m_renderItem
                                                       + 88080384u // m_renderItemBind
                                                       + 524288u   // m_rangedRenderItemBind
                                                       + 4160u     // m_blitKeys
                                                       + 65600u    // m_blitItem
                                                       + 4718624u  // m_frameCache
                                                       + 8u;       // m_uniformBuffer

constexpr std::array<FieldBinding, 1> kFields{{
    {"bgfx.frame.num_render_items_from_render_item", kBgfxFrameCounterOffsetFromRenderItem},
}};

constexpr TargetProfile makeProfile() noexcept {
    auto profile                              = makeWindowsX64ProfileBase("win-x64-26.20", "26.20", 2620);
    profile.fingerprint.expectedBuildLabel    = "Minecraft 1.26.20.4";
    profile.quirks.bgfxFrameLayoutTrusted     = false;
    profile.quirks.requiresGuiScaleSync       = false;
    profile.quirks.usesGameAddressTable       = false;
    profile.quirks.packetHook                 = PacketHookStrategy::DirectHandlerHook;

    // SoundSystemFMOD on 1.26.20.04.
    profile.audioHooks.soundSystemFmodVtableRva = 0xAEE7FE0;
    profile.audioHooks.updateFloatSlot          = 53;
    profile.audioHooks.updateFloatRva           = 0x49AD650;
    profile.audioHooks.setOutputDeviceSlot      = 4;
    profile.audioHooks.setOutputDeviceRva       = 0x49A5DA0;
    profile.audioHooks.enableSlot               = 6;
    profile.audioHooks.enableRva                = 0x49A6B10;
    profile.audioHooks.streamPauseLookup               = StreamPauseLookup::JumpThunk;
    profile.audioHooks.streamPauseSiteRva              = 0x606600;
    profile.audioHooks.streamPauseRva                  = 0x49AF080;
    profile.audioHooks.memorySound.memorySoundLookup   = MemorySoundLookup::PlayFromMemory11Arg;
    profile.audioHooks.memorySound.playFromMemoryRva   = 0x6062C0;
    profile.audioHooks.memorySound.loadFromMemorySlot  = 20;
    profile.audioHooks.memorySound.loadFromMemoryRva   = 0x49A8D80;

    profile.fields = kFields;
    return profile;
}

constexpr TargetProfile kProfile = makeProfile();

} // namespace

TargetProfile const& activeTargetProfile() noexcept { return kProfile; }

} // namespace playback::profiles
