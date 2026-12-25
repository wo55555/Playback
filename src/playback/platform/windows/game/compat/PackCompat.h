#pragma once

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
    return location.getFullPath().value;
}

template <class PacketT = ResourcePacksInfoPacket>
[[nodiscard]] inline auto const& resourcePacksOf(PacketT const& packet) {
    if constexpr (requires { packet.mData; }) {
        return *packet.mData->mResourcePacks;
    } else {
        return *packet.mResourcePacks;
    }
}

template <class PacketT = ResourcePacksInfoPacket>
[[nodiscard]] inline auto collectPacksInfoKeys(PacketT const& packet) {
    if constexpr (requires { packet.mData; }) {
        return packet.mData->collectKeys();
    } else {
        return packet.toPacksInfoData().collectKeys();
    }
}

} // namespace playback::game::compat
