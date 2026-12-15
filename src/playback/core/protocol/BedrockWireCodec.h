#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace playback::core::protocol {

// A matching or unrecognized layout returns nullopt so callers can forward the original payload.
[[nodiscard]] std::optional<std::string>
adaptLevelChunkClientBiomeUpdate(std::string_view payload, bool targetIncludesClientBiomeUpdate);

} // namespace playback::core::protocol
