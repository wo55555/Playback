#include "playback/core/recording/LocalPlayerRemap.h"

namespace playback::core::recording {

namespace {

constexpr bool validateLocalPlayerRemapTable() noexcept {
    if (kLocalPlayerRemapPackets.size() != 33) {
        return false;
    }
    for (std::size_t i = 0; i < kLocalPlayerRemapPackets.size(); ++i) {
        auto const& entry = kLocalPlayerRemapPackets[i];
        if (entry.identityMask == kIdentityNone) {
            return false;
        }
        if (entry.name == nullptr || entry.name[0] == '\0') {
            return false;
        }
        if (i > 0 && kLocalPlayerRemapPackets[i - 1].packetId >= entry.packetId) {
            return false;
        }
    }
    return true;
}

static_assert(kLocalPlayerRemapPackets.size() == 33, "LocalPlayerRemap policy table must contain 33 packets");
static_assert(
    validateLocalPlayerRemapTable(),
    "LocalPlayerRemap policy table must have strictly ascending packetId and non-zero identityMask"
);

} // namespace

bool isNativeLocalPlayerRemapPacket(uint16_t packetId) noexcept {
    auto const* desc = findLocalPlayerRemapDescriptor(packetId);
    return desc && desc->requiresNativeCodec;
}

bool canRemapLocalPlayerPacket(uint16_t packetId, protocol::LocalPlayerRemapSpec const& spec) noexcept {
    LocalPlayerRemapDescriptor const* desc = findLocalPlayerRemapDescriptor(packetId);
    if (desc == nullptr) {
        return false;
    }
    if ((desc->identityMask & kIdentityUniqueId) != 0 && spec.sourceUniqueId.has_value()) {
        return true;
    }
    if ((desc->identityMask & kIdentityRuntimeId) != 0 && spec.sourceRuntimeId.has_value()) {
        return true;
    }
    if ((desc->identityMask & kIdentityUuid) != 0 && spec.sourceUuid.has_value()) {
        return true;
    }
    return false;
}

protocol::LocalPlayerRemapStatus
classifyLocalPlayerRemapPrecondition(uint16_t packetId, protocol::LocalPlayerRemapSpec const& spec) noexcept {
    if (findLocalPlayerRemapDescriptor(packetId) == nullptr) {
        return protocol::LocalPlayerRemapStatus::NotApplicable;
    }
    if (!canRemapLocalPlayerPacket(packetId, spec)) {
        return protocol::LocalPlayerRemapStatus::SourceUnresolved;
    }
    return protocol::LocalPlayerRemapStatus::NotMatched;
}

bool remapUniqueIdIfMatches(int64_t& value, protocol::LocalPlayerRemapSpec const& spec) noexcept {
    if (!spec.sourceUniqueId.has_value() || value != *spec.sourceUniqueId) {
        return false;
    }
    value = spec.targetUniqueId;
    return true;
}

bool remapRuntimeIdIfMatches(uint64_t& value, protocol::LocalPlayerRemapSpec const& spec) noexcept {
    if (!spec.sourceRuntimeId.has_value() || value != *spec.sourceRuntimeId) {
        return false;
    }
    value = spec.targetRuntimeId;
    return true;
}

bool remapUuidIfMatches(std::array<uint8_t, 16>& value, protocol::LocalPlayerRemapSpec const& spec) noexcept {
    if (!spec.sourceUuid.has_value() || value != *spec.sourceUuid) {
        return false;
    }
    value = spec.targetUuid;
    return true;
}

bool matchesLocalPlayerIdentity(
    std::optional<int64_t>                 uniqueId,
    std::optional<uint64_t>                runtimeId,
    std::optional<std::array<uint8_t, 16>> uuid,
    protocol::LocalPlayerRemapSpec const&     spec
) noexcept {
    if (!spec.hasAnySource()) {
        return false;
    }
    if (uniqueId.has_value() && spec.sourceUniqueId.has_value() && *uniqueId == *spec.sourceUniqueId) {
        return true;
    }
    if (runtimeId.has_value() && spec.sourceRuntimeId.has_value() && *runtimeId == *spec.sourceRuntimeId) {
        return true;
    }
    if (uuid.has_value() && spec.sourceUuid.has_value() && *uuid == *spec.sourceUuid) {
        return true;
    }
    return false;
}

bool scrubPrivacyString(std::string& value) noexcept {
    if (value.empty()) {
        return false;
    }
    value.clear();
    return true;
}

} // namespace playback::core::recording
