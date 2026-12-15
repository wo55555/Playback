#pragma once

#include "playback/core/protocol/PacketIds.h"
#include "playback/ports/PacketCodec.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playback::core::replay {

// Tracks active scoreboard objective names observed during replay so that
// rewind/teardown can emit deterministic RemoveObjective packets.
class ReplayScoreboardTracker {
public:
    void observePacket(uint16_t packetId, std::string_view payload) {
        if (packetId == protocol::PacketIds::SetDisplayObjective) {
            if (auto header = ports::packetCodec().parseSetDisplayObjectiveHeader(payload);
                header && !header->objectiveName.empty()) {
                mObjectiveNames.emplace(std::move(header->objectiveName));
            }
            return;
        }
        if (packetId == protocol::PacketIds::RemoveObjective) {
            if (auto name = ports::packetCodec().parseRemoveObjectiveName(payload); name && !name->empty()) {
                mObjectiveNames.erase(*name);
            }
        }
    }

    void trackObjective(std::string_view objectiveName) {
        if (!objectiveName.empty()) {
            mObjectiveNames.emplace(objectiveName);
        }
    }

    void untrackObjective(std::string_view objectiveName) {
        if (objectiveName.empty()) {
            return;
        }
        mObjectiveNames.erase(std::string(objectiveName));
    }

    [[nodiscard]] std::vector<std::string> takeObjectives() {
        std::vector<std::string> names;
        names.reserve(mObjectiveNames.size());
        for (auto const& name : mObjectiveNames) {
            names.push_back(name);
        }
        mObjectiveNames.clear();
        std::sort(names.begin(), names.end());
        return names;
    }

    [[nodiscard]] std::vector<std::string> takeRemovalPayloads() {
        auto const               names = takeObjectives();
        std::vector<std::string> payloads;
        payloads.reserve(names.size());
        for (auto const& name : names) {
            payloads.push_back(ports::packetCodec().encodeRemoveObjective(name));
        }
        return payloads;
    }

    void                      clear() noexcept { mObjectiveNames.clear(); }
    [[nodiscard]] bool        empty() const noexcept { return mObjectiveNames.empty(); }
    [[nodiscard]] std::size_t size() const noexcept { return mObjectiveNames.size(); }

    [[nodiscard]] bool contains(std::string_view objectiveName) const {
        return mObjectiveNames.find(std::string(objectiveName)) != mObjectiveNames.end();
    }

private:
    std::unordered_set<std::string> mObjectiveNames;
};

} // namespace playback::core::replay
