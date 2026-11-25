#pragma once

#include "playback/game/compat/PackCompatFwd.h"
#include "playback/game/sym/GameSymbols.h"
#include "playback/generated/SdkExports.h"

#include "mc/deps/core/file/PathBuffer.h"
#include "mc/deps/core/resource/ResourceLocation.h"
#include "mc/network/packet/PacksInfoData.h"
#include "mc/network/packet/ResourcePacksInfoPacket.h"
#include "mc/resources/Pack.h"
#include "mc/resources/ResourcePack.h"
#if __has_include("mc/resources/PackManifest.h")
#include "mc/resources/PackManifest.h"
#else
#include "mc/scripting/modules/PackManifest.h"
#endif

#include <string>

namespace playback::game::compat {

template <class PackT = ResourcePack>
[[nodiscard]] inline PackManifest const& manifestOf(PackT const& pack) {
    if constexpr (requires { pack.mImpl; }) {
        auto const& impl     = *pack.mImpl;
        auto const& resource = *impl.mPack;
        return *resource.mManifest;
    } else {
        return *pack.mPack.get()->mManifest.get();
    }
}

[[nodiscard]] inline std::string resourceLocationFullPathUtf8(ResourceLocation const& location) {
#if PLAYBACK_SDK_HAS_MC_RESOURCE_LOCATION_GET_FULL_PATH
    return location.getFullPath().value;
#else
    static auto const fn = game::sym::resolveMember<Core::PathBuffer<std::string> (ResourceLocation::*)() const>(
        game::sym::keys::ResourceLocationGetFullPath
    );
    return fn ? (location.*fn)().value : std::string{};
#endif
}

[[nodiscard]] inline auto const& resourcePacksOf(ResourcePacksInfoPacket const& packet) {
#if PLAYBACK_SDK_HAS_MC_RESOURCE_PACKS_INFO_MDATA
    return *packet.mData->mResourcePacks;
#else
    return *packet.mResourcePacks;
#endif
}

[[nodiscard]] inline PacksInfoPayloadT const& packsInfoPayloadOf(ResourcePacksInfoPacket const& packet) {
#if PLAYBACK_SDK_HAS_MC_RESOURCE_PACKS_INFO_MDATA
    return *packet.mData;
#else
    return packet;
#endif
}

[[nodiscard]] inline auto collectPacksInfoKeys(ResourcePacksInfoPacket const& packet) {
#if PLAYBACK_SDK_HAS_MC_RESOURCE_PACKS_INFO_MDATA
    return packet.mData->collectKeys();
#else
    return packet.toPacksInfoData().collectKeys();
#endif
}

} // namespace playback::game::compat
