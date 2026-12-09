#pragma once

#include "playback/configuration/Config.h"

#include <filesystem>
#include <string>
#include <string_view>

namespace playback::configuration {

[[nodiscard]] bool        parseConfigJson(std::string_view jsonText, Config& outConfig);
[[nodiscard]] std::string serializeConfigJson(Config const& config);
[[nodiscard]] bool        loadConfigFile(std::filesystem::path const& path, Config& outConfig);
[[nodiscard]] bool        saveConfigFile(std::filesystem::path const& path, Config const& config);
void ensureWorkspaceDirectories(std::filesystem::path const& dataDir, std::filesystem::path const& configDir);

} // namespace playback::configuration
