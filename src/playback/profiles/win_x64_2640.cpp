#include "playback/profiles/ProfileBase.h"

#include <array>

namespace playback::profiles {

namespace {

// The 26.40 SDK headers share the same m_blitKeys/m_blitItem/m_frameCache alignment gap as 26.20.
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
    auto profile                              = makeWindowsX64ProfileBase("win-x64-26.40", "26.40", 2640);
    profile.fingerprint.expectedBuildLabel    = "Minecraft 1.26.40.5";
    profile.quirks.bgfxFrameLayoutTrusted     = false;
    profile.quirks.requiresGuiScaleSync       = false;
    profile.quirks.usesGameAddressTable       = false;
    profile.quirks.packetHook                 = PacketHookStrategy::DirectHandlerHook;

    // SoundSystemFMOD on 1.26.40.05.
    profile.audioHooks.soundSystemFmodVtableRva = 0xE942770;
    profile.audioHooks.updateFloatSlot          = 56;
    profile.audioHooks.updateFloatRva           = 0x562CF80;
    profile.audioHooks.setOutputDeviceSlot      = 4;
    profile.audioHooks.setOutputDeviceRva       = 0x56229D0;
    profile.audioHooks.enableSlot               = 6;
    profile.audioHooks.enableRva                = 0x56248F0;
    profile.audioHooks.streamPauseLookup        = StreamPauseLookup::VtableSlot;
    profile.audioHooks.streamPauseSlot          = 66;
    profile.audioHooks.streamPauseRva           = 0x562ECC0;

    // Client QPC return RVAs (1.26.40.05).
    profile.renderTimeHooks.siteReturnRvas = {0x529F027, 0xDF0D6C9, 0xDF0B690, 0xDF0F98D};
    profile.fields                         = kFields;
    return profile;
}

constexpr TargetProfile kProfile = makeProfile();

} // namespace

TargetProfile const& activeTargetProfile() noexcept { return kProfile; }

} // namespace playback::profiles
