#include "playback/state/editing/ProjectStore.h"

#include "playback/utils/PathUtf8.h"
#include "playback/game/System.h"
#include "playback/state/editing/ProjectSerializer.h"
#include "playback/utils/Log.h"
#include "playback/utils/PathUtils.h"

#include <chrono>
#include <exception>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>

namespace playback::state::editing {

namespace {

constexpr char kProjectExtension[] = ".pbproj";

std::string replayExtension(std::filesystem::path const& path) {
    auto extension = core::util::pathToUtf8(path.extension());
    for (auto& ch : extension) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
    }
    return extension;
}

std::filesystem::path flatProjectPath(std::filesystem::path const& name) {
    auto stem = core::util::pathToUtf8(name);
    if (stem.empty()) stem = "project";
    for (auto& ch : stem) {
        if (ch == '/' || ch == '\\' || ch == ':' || ch == '*' || ch == '?' || ch == '"' || ch == '<' || ch == '>'
            || ch == '|') {
            ch = '_';
        }
    }
    return (utils::PathUtils::getProjectsDir() / core::util::utf8ToPath(stem + kProjectExtension)).lexically_normal();
}

std::filesystem::path namedProjectPath(char const* directory, std::filesystem::path const& replay) {
    auto file  = replay.filename();
    file      += kProjectExtension;
    return (utils::PathUtils::getProjectsDir() / directory / file).lexically_normal();
}

bool missing(std::filesystem::path const& path) {
    std::error_code ec;
    // A dangling link is still an occupied name, both for loading and rename collision checks.
    auto const status = std::filesystem::symlink_status(path, ec);
    return status.type() == std::filesystem::file_type::not_found
        && (!ec || ec == std::errc::no_such_file_or_directory);
}

bool projectMissing(std::filesystem::path const& path) {
    return missing(path) && missing(ProjectStore::backupPathFor(path))
        && missing(std::filesystem::path(path) += ".bak");
}

bool preserveUnreadable(std::filesystem::path const& path, std::string& error) {
    std::error_code ec;
    for (int i = 0; i < 100; ++i) {
        auto copy = path;
        if (i) copy += "." + std::to_string(i);
        copy += ".unreadable.bak";
        if (std::filesystem::copy_file(path, copy, std::filesystem::copy_options::none, ec)) return true;
        if (ec != std::errc::file_exists) break;
    }
    error = "unable to preserve unreadable project " + core::util::pathToUtf8(path) + ": " + ec.message();
    return false;
}

enum class LoadResult { Valid, Invalid, NotFound, ReadError };

LoadResult loadValidatedFile(
    std::filesystem::path const& path,
    model::EditorStateExt&       project,
    std::string&                 payload,
    std::string&                 error
) {
    std::error_code ec;
    auto const      size = std::filesystem::file_size(path, ec);
    if (ec) {
        error = "unable to inspect " + core::util::pathToUtf8(path) + ": " + ec.message();
        if (ec == std::errc::no_such_file_or_directory && missing(path)) return LoadResult::NotFound;
        return LoadResult::ReadError;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        error = "unable to open " + core::util::pathToUtf8(path);
        return LoadResult::ReadError;
    }
    try {
        payload.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    } catch (std::exception const& e) {
        error = "unable to read " + core::util::pathToUtf8(path) + ": " + e.what();
        return LoadResult::ReadError;
    }
    if (input.bad() || payload.size() != size) {
        error = "incomplete read of " + core::util::pathToUtf8(path);
        return LoadResult::ReadError;
    }
    try {
        return deserializeProject(payload, project, error) ? LoadResult::Valid : LoadResult::Invalid;
    } catch (std::exception const& e) {
        error = e.what();
        return LoadResult::Invalid;
    }
}

// Reserve both staging names exclusively on the destination filesystem, even across processes.
struct SaveStaging {
    std::filesystem::path directory;
    std::filesystem::path primary;
    std::filesystem::path backup;

    bool create(std::filesystem::path const& parent, std::string& error) {
        auto const      stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        std::error_code ec;
        for (int i = 0; i < 16; ++i) {
            auto candidate = parent / (".pbproj.tmp." + std::to_string(stamp) + "." + std::to_string(i));
            if (std::filesystem::create_directory(candidate, ec)) {
                directory = std::move(candidate);
                primary   = directory / "project";
                backup    = directory / "backup";
                return true;
            }
            if (ec) break;
        }
        error = "unable to stage project: " + (ec ? ec.message() : std::string("temporary name collision"));
        return false;
    }

    ~SaveStaging() {
        if (directory.empty()) return;
        std::error_code ec;
        std::filesystem::remove(primary, ec);
        std::filesystem::remove(backup, ec);
        std::filesystem::remove(directory, ec);
    }
};

bool writeCheckedFile(std::filesystem::path const& path, std::string const& payload, std::string& error) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        error = "unable to open " + core::util::pathToUtf8(path);
        return false;
    }
    output << payload;
    output.flush();
    output.close();
    std::error_code ec;
    auto const      size = std::filesystem::file_size(path, ec);
    if (!output.fail() && !output.bad() && !ec && size != 0 && size == payload.size()) return true;
    error = "write, flush or close failed for " + core::util::pathToUtf8(path);
    if (ec) error += ": " + ec.message();
    return false;
}

} // namespace

std::filesystem::path ProjectStore::defaultProjectPath(std::string_view replayPath) {
    if (replayPath.empty()) return {};
    auto const replay    = core::util::utf8ToPath(replayPath);
    auto const extension = replayExtension(replay);
    if (extension == ".zip") return namedProjectPath("zip-projects", replay);
    if (extension == ".playback" && replay.extension() != ".playback") {
        return namedProjectPath("case-projects", replay);
    }
    return flatProjectPath(extension == ".playback" ? replay.stem() : replay.filename());
}

std::filesystem::path ProjectStore::projectPathForLoad(std::string_view replayPath) {
    auto const path = defaultProjectPath(replayPath);
    if (path.empty() || !projectMissing(path)) return path;

    auto const replay = core::util::utf8ToPath(replayPath);
    bool const zip    = replayExtension(replay) == ".zip";
    if (!zip && (replayExtension(replay) != ".playback" || replay.extension() == ".playback")) return {};

    auto const flat     = flatProjectPath(replay.stem());
    auto const zipStem  = flat.parent_path() / "zip-projects" / flat.filename();
    auto const zipNamed = flatProjectPath(replay.filename());
    bool       useStem  = zip && !projectMissing(zipStem);
    bool       useNamed = zip && !projectMissing(zipNamed);
    bool       useFlat  = !projectMissing(flat);
    // Direct probes also catch differently cased stems on case-folding filesystems.
    if (zip && useNamed && !missing(std::filesystem::path(replay).concat(".playback"))) useNamed = false;
    if (zip && useFlat && !missing(std::filesystem::path(replay).replace_extension(".playback"))) useFlat = false;
    if (!useStem && !useNamed && !useFlat) return {};

    // Inspect every extension spelling, including siblings that own a backup-only or nested (take.zip.zip) key.
    std::error_code ec;
    auto const      parent = replay.has_parent_path() ? replay.parent_path() : std::filesystem::path(".");
    for (std::filesystem::directory_iterator it(parent, ec), end; !ec && it != end; it.increment(ec)) {
        auto const& sibling = it->path();
        if (sibling.filename() == replay.filename()) continue;
        auto const extension = replayExtension(sibling);
        if (extension != ".playback" && extension != ".zip") continue;
        auto const siblingFlat = flatProjectPath(sibling.stem());
        if (extension == ".playback") {
            if (siblingFlat == flat) useFlat = false;
            if (siblingFlat == zipNamed) useNamed = false;
        } else if (zip) {
            auto const siblingNamed = flatProjectPath(sibling.filename());
            if (siblingFlat == flat || namedProjectPath("zip-projects", sibling) == zipStem) useStem = false;
            if (siblingFlat == flat || siblingNamed == flat) useFlat = false;
            if (siblingFlat == zipNamed || siblingNamed == zipNamed) useNamed = false;
        }
    }
    if (ec) return {};
    if (useStem) return zipStem;
    if (useNamed) return zipNamed;
    return useFlat ? flat : std::filesystem::path{};
}

std::filesystem::path ProjectStore::backupPathFor(std::filesystem::path const& path) {
    if (path.empty()) return {};
    return std::filesystem::path(path).concat(".old");
}

std::vector<std::pair<std::filesystem::path, std::filesystem::path>> ProjectStore::plannedRenameProjectMoves(
    std::filesystem::path const& oldReplayPath,
    std::filesystem::path const& newReplayPath
) {
    std::vector<std::pair<std::filesystem::path, std::filesystem::path>> moves;
    if (oldReplayPath.empty() || newReplayPath.empty() || oldReplayPath == newReplayPath) return moves;

    auto const oldName = core::util::pathToUtf8(oldReplayPath);
    auto       source  = projectPathForLoad(oldName);
    if (source.empty()) source = defaultProjectPath(oldName);
    auto const target = defaultProjectPath(core::util::pathToUtf8(newReplayPath));
    if (source == target) return moves;

    auto const add = [&](std::filesystem::path const& from, std::filesystem::path const& to) {
        // An orphan at the destination must still veto the archive rename.
        if (!missing(from) || !missing(to)) moves.emplace_back(from, to);
    };
    add(source, target);
    add(backupPathFor(source), backupPathFor(target));
    add(std::filesystem::path(source).concat(".bak"), std::filesystem::path(target).concat(".bak"));
    if (!moves.empty() && source.parent_path() != target.parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(target.parent_path(), ec);
        // Keep the moves on failure: the transactional publisher must fail rather than skip a project.
        if (ec) {
            log::warn(
                game::activeContext(),
                "Cannot prepare project directory {}: {}",
                core::util::pathToUtf8(target.parent_path()),
                ec.message()
            );
        }
    }
    return moves;
}

bool ProjectStore::save(model::EditorStateExt const& project, std::filesystem::path const& path, std::string& error) {
    if (path.empty()) {
        error = "empty project path";
        return false;
    }

    std::error_code ec;
    auto const      parent = path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            error = ec.message();
            return false;
        }
    }

    SaveStaging staging;
    if (!staging.create(parent, error)) return false;
    try {
        if (!writeCheckedFile(staging.primary, serializeProject(project), error)) return false;
    } catch (std::exception const& e) {
        error = e.what();
        return false;
    }

    bool const hasPrimary = std::filesystem::exists(path, ec);
    if (ec) {
        error = "unable to inspect project " + core::util::pathToUtf8(path) + ": " + ec.message();
        return false;
    }
    if (hasPrimary) {
        model::EditorStateExt previous;
        std::string           payload;
        auto const            result = loadValidatedFile(path, previous, payload, error);
        if (result == LoadResult::ReadError || result == LoadResult::NotFound) return false;
        if (result == LoadResult::Invalid && !preserveUnreadable(path, error)) return false;
        if (result == LoadResult::Valid) {
            // Rotate exactly the bytes we validated. A corrupt primary must leave .old intact.
            if (!writeCheckedFile(staging.backup, payload, error)) return false;
            auto const backup = backupPathFor(path);
            if (!missing(backup) && loadValidatedFile(backup, previous, payload, error) != LoadResult::Valid
                && !preserveUnreadable(backup, error))
                return false;
            std::filesystem::rename(staging.backup, backup, ec);
            if (ec) {
                error = "unable to replace project backup " + core::util::pathToUtf8(backup) + ": " + ec.message();
                return false;
            }
        }
    }

    // Replace in place: a failed rename leaves the primary and any valid backup available.
    std::filesystem::rename(staging.primary, path, ec);
    if (ec) {
        error = "unable to commit project " + core::util::pathToUtf8(path) + ": " + ec.message();
        return false;
    }
    error.clear();
    return true;
}

std::filesystem::path ProjectStore::saveRecovery(model::EditorStateExt const& project, std::string& error) {
    std::error_code ec;
    auto const      temp = std::filesystem::temp_directory_path(ec);
    if (ec) {
        error = ec.message();
        return {};
    }
    SaveStaging recovery;
    if (!recovery.create(temp, error)) return {};
    auto const path = recovery.directory / "recovery.pbproj";
    if (!save(project, path, error)) return {};
    recovery.directory.clear(); // Keep the exclusively reserved directory and its recovery file.
    return path;
}

bool ProjectStore::load(std::filesystem::path const& path, model::EditorStateExt& project, std::string& error) {
    model::EditorStateExt loaded;
    std::string           payload;
    std::string           primaryError;
    auto const            result = loadValidatedFile(path, loaded, payload, primaryError);
    if (result == LoadResult::Valid) {
        project = std::move(loaded);
        error.clear();
        return true;
    }
    // A temporary read failure tells us nothing about the primary's validity or age.
    if (result == LoadResult::ReadError) {
        error = std::move(primaryError);
        return false;
    }

    auto backup = backupPathFor(path);
    if (missing(backup)) backup = std::filesystem::path(path).concat(".bak");
    std::error_code ec;
    if (!std::filesystem::exists(backup, ec)) {
        error = std::move(primaryError);
        if (ec) error += "; unable to inspect backup " + core::util::pathToUtf8(backup) + ": " + ec.message();
        return false;
    }

    model::EditorStateExt recovered;
    std::string           backupError;
    if (loadValidatedFile(backup, recovered, payload, backupError) != LoadResult::Valid) {
        error = primaryError + "; backup " + core::util::pathToUtf8(backup) + ": " + backupError;
        return false;
    }

    project = std::move(recovered);
    error.clear();
    log::warn(
        game::activeContext(),
        "Primary project {} failed to load ({}); recovered from backup {}",
        core::util::pathToUtf8(path),
        primaryError,
        core::util::pathToUtf8(backup)
    );
    return true;
}

bool ProjectStore::exists(std::filesystem::path const& path) {
    if (path.empty()) return false;
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

} // namespace playback::state::editing
