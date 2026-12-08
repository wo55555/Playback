#include "playback/core/replay/ReplayModDataRouter.h"

namespace playback::core::replay {

void ReplayModDataRouter::resetChunkDictionary() noexcept { mChannels.clear(); }

void ReplayModDataRouter::registerChannel(core::format::ModChannelDictEntry const& entry) {
    mChannels.insert_or_assign(
        entry.channelId,
        ChannelDescriptor{
            .name    = entry.name,
            .kind    = static_cast<uint32_t>(entry.kind),
            .version = entry.version,
        }
    );
}

std::optional<ChannelDescriptor> ReplayModDataRouter::findChannel(uint16_t channelId) const {
    auto const it = mChannels.find(channelId);
    if (it == mChannels.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<RoutedModRecord>
ReplayModDataRouter::resolveRecord(core::format::ModDataEntry const& entry, int64_t recordedLocalActorId) const {
    auto const it = mChannels.find(entry.channelId);
    if (it == mChannels.end()) {
        return std::nullopt;
    }

    auto const&   channel = it->second;
    int64_t const actorId = entry.isLocalPlayer ? recordedLocalActorId : entry.actorRuntimeId;
    return RoutedModRecord{
        .channelName    = channel.name,
        .kind           = channel.kind,
        .version        = channel.version,
        .actorRuntimeId = actorId,
        .isLocalPlayer  = entry.isLocalPlayer,
        .payload        = entry.payload,
    };
}

std::optional<RoutedModRecord>
ReplayModDataRouter::resolveBaseline(core::format::ModDataEntry const& entry, int64_t recordedLocalActorId) const {
    return resolveRecord(entry, recordedLocalActorId);
}

std::size_t ReplayModDataRouter::channelCount() const noexcept { return mChannels.size(); }

} // namespace playback::core::replay
