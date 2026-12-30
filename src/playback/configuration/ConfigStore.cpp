#include "playback/configuration/ConfigStore.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <utility>

namespace playback::configuration {

bool parseConfigJson(std::string_view jsonText, Config& outConfig) {
    auto root = nlohmann::json::parse(jsonText, nullptr, false);
    if (!root.is_object()) {
        return false;
    }

    if (auto it = root.find("version"); it != root.end() && it->is_number_integer()) {
        outConfig.version = it->get<int>();
    }
    bool hasLocale = false;
    if (auto it = root.find("locale"); it != root.end() && it->is_string()) {
        auto locale = it->get<std::string>();
        if (!locale.empty()) {
            outConfig.locale = std::move(locale);
            hasLocale        = true;
        }
    }
    if (!hasLocale) {
        if (auto it = root.find("locateName"); it != root.end() && it->is_string()) {
            auto locale = it->get<std::string>();
            if (!locale.empty()) {
                outConfig.locale = std::move(locale);
            }
        }
    }
    if (auto cmdIt = root.find("command"); cmdIt != root.end() && cmdIt->is_object()) {
        if (auto recIt = cmdIt->find("record"); recIt != cmdIt->end() && recIt->is_object()) {
            if (auto en = recIt->find("enabled"); en != recIt->end() && en->is_boolean()) {
                outConfig.command.record.enabled = en->get<bool>();
            }
            if (auto name = recIt->find("command"); name != recIt->end() && name->is_string()) {
                outConfig.command.record.command = name->get<std::string>();
            }
        }
    }
    if (auto recIt = root.find("record"); recIt != root.end() && recIt->is_object()) {
        if (auto emb = recIt->find("embedServerPacks"); emb != recIt->end() && emb->is_boolean()) {
            outConfig.record.embedServerPacks = emb->get<bool>();
        }
        if (auto rate = recIt->find("localPlayerUpdatesPerSecond"); rate != recIt->end() && rate->is_number_integer()) {
            outConfig.record.localPlayerUpdatesPerSecond = clampLocalPlayerUpdatesPerSecond(rate->get<int>());
        }
        if (auto pos = recIt->find("indicatorPosition"); pos != recIt->end() && pos->is_string()) {
            outConfig.record.indicatorPosition = recordingIndicatorPositionFromName(pos->get<std::string>());
        }
    }
    if (auto repIt = root.find("replay"); repIt != root.end() && repIt->is_object()) {
        if (auto dis = repIt->find("disableServerResourcePacks"); dis != repIt->end() && dis->is_boolean()) {
            outConfig.replay.disableServerResourcePacks = dis->get<bool>();
        }
        if (auto ign = repIt->find("ignoredCustomPackets"); ign != repIt->end() && ign->is_array()) {
            outConfig.replay.ignoredCustomPackets.clear();
            for (auto const& entry : *ign) {
                if (entry.is_string()) {
                    outConfig.replay.ignoredCustomPackets.push_back(entry.get<std::string>());
                }
            }
        }
    }
    if (auto acIt = root.find("agentControl"); acIt != root.end() && acIt->is_object()) {
        if (auto en = acIt->find("enabled"); en != acIt->end() && en->is_boolean()) {
            outConfig.agentControl.enabled = en->get<bool>();
        }
        if (auto dbg = acIt->find("debugEnabled"); dbg != acIt->end() && dbg->is_boolean()) {
            outConfig.agentControl.debugEnabled = dbg->get<bool>();
        }
        if (auto portIt = acIt->find("port"); portIt != acIt->end() && portIt->is_number_integer()) {
            if (portIt->is_number_unsigned()) {
                auto const rawPort = portIt->get<std::uint64_t>();
                outConfig.agentControl.port =
                    (rawPort >= 1024u && rawPort <= 65535u) ? static_cast<int>(rawPort) : 25695;
            } else {
                auto const rawPort = portIt->get<std::int64_t>();
                outConfig.agentControl.port =
                    (rawPort >= 1024 && rawPort <= 65535) ? static_cast<int>(rawPort) : 25695;
            }
        }
    }
    return true;
}

std::string serializeConfigJson(Config const& config) {
    nlohmann::ordered_json root;
    root["version"] = config.version;
    root["locale"]  = config.locale;
    root["command"] = {
        {"record",
         {
             {"enabled", config.command.record.enabled},
             {"command", config.command.record.command},
         }},
    };
    root["record"] = {
        {"embedServerPacks",            config.record.embedServerPacks                                              },
        {"localPlayerUpdatesPerSecond", config.record.localPlayerUpdatesPerSecond                                   },
        {"indicatorPosition",           std::string(recordingIndicatorPositionName(config.record.indicatorPosition))},
    };
    root["replay"] = {
        {"disableServerResourcePacks", config.replay.disableServerResourcePacks},
        {"ignoredCustomPackets",       config.replay.ignoredCustomPackets      },
    };
    auto const agentPort = (config.agentControl.port >= 1024 && config.agentControl.port <= 65535)
                             ? config.agentControl.port
                             : 25695;
    root["agentControl"] = {
        {"enabled",      config.agentControl.enabled     },
        {"debugEnabled", config.agentControl.debugEnabled},
        {"port",         agentPort                       },
    };
    return root.dump(2) + '\n';
}

bool loadConfigFile(std::filesystem::path const& path, Config& outConfig) {
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open()) {
        return false;
    }
    std::string const content((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (input.bad()) {
        return false;
    }
    return parseConfigJson(content, outConfig);
}

bool saveConfigFile(std::filesystem::path const& path, Config const& config) {
    std::error_code ec;
    auto const      parent = path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return false;
        }
    }

    std::string const serialized = serializeConfigJson(config);
    static std::atomic<std::uint64_t> sequence{0};
    auto tempPath = path;
    tempPath += ".tmp." + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "."
              + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
    std::ofstream output(tempPath, std::ios::binary | std::ios::trunc);
    if (!output.is_open()) return false;
    output.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
    output.flush();
    output.close();
    if (output) {
        std::filesystem::rename(tempPath, path, ec);
        if (!ec) return true;
    }
    std::filesystem::remove(tempPath, ec);
    return false;
}

void ensureWorkspaceDirectories(std::filesystem::path const& dataDir, std::filesystem::path const& configDir) {
    std::error_code ec;
    if (!dataDir.empty()) {
        std::filesystem::create_directories(dataDir, ec);
        std::filesystem::create_directories(dataDir / "replays", ec);
        std::filesystem::create_directories(dataDir / "projects", ec);
        std::filesystem::create_directories(dataDir / "exports", ec);
    }
    if (!configDir.empty()) {
        std::filesystem::create_directories(configDir, ec);
    }
}

} // namespace playback::configuration
