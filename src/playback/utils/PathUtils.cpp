#include "PathUtils.h"

#include "playback/utils/PathUtf8.h"
#include "playback/game/System.h"

#include <filesystem>
#include <stdexcept>
#include <system_error>

namespace playback::utils {

namespace {
game::StoragePaths paths() {
    auto result = game::system::storagePaths(game::activeContext());
    if (auto error = game::errorOf(result)) throw std::runtime_error(error->reason);
    auto paths = std::get<0>(std::move(result));
    if (paths.root.empty() || paths.replays.empty()) throw std::runtime_error("Storage paths unavailable");
    return paths;
}
} // namespace
PathUtils::PathUtils() = default;

std::filesystem::path PathUtils::getReplaysDir() { return core::util::utf8ToPath(paths().replays); }

std::filesystem::path PathUtils::getProjectsDir() { return core::util::utf8ToPath(paths().root) / "projects"; }

std::filesystem::path PathUtils::getSharedTempDir() { return core::util::utf8ToPath(paths().root) / "temp"; }

std::filesystem::path PathUtils::createTemp(std::string_view uuid) {
    std::error_code       ec;
    std::filesystem::path path = getTempPath(uuid);
    if (!std::filesystem::exists(path, ec)) {
        if (ec) {
            throw std::runtime_error("Failed to check existence: " + ec.message());
        }

        if (!std::filesystem::create_directories(path, ec) || ec) {
            throw std::runtime_error("Failed to create dir: " + ec.message());
        }
    }

    return path;
}

std::filesystem::path PathUtils::getTempPath(std::string_view uuid) { return getSharedTempDir() / uuid; }

} // namespace playback::utils
