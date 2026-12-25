#include "ReplayLibrary.h"

#include "playback/ui/HostUi.h"
#include "playback/core/format/PlaybackArchiveLimits.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/i18n/I18n.h"
#include "playback/utils/PathUtf8.h"
#include "playback/io/FilePublication.h"
#include "playback/io/ZipArchive.h"
#include "playback/state/editing/ProjectStore.h"
#include "playback/utils/Log.h"
#include "playback/utils/PathUtils.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace playback::io {

using namespace playback::i18n::literals;

namespace {

constexpr std::size_t MaxReplayThumbnailBytes = 16 * 1024 * 1024;

std::string lowerCopy(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return result;
}

bool hasReplayExtension(std::filesystem::path const& path) {
    auto const ext = lowerCopy(core::util::pathToUtf8(path.extension()));
    return ext == ".playback" || ext == ".zip";
}

ReplaySummary readReplaySummary(std::filesystem::directory_entry const& entry) {
    ReplaySummary summary;
    summary.path     = entry.path();
    summary.replayId = core::util::pathToUtf8(entry.path().filename());

    // Falls back to the filename when replay metadata has no usable name.
    std::string const fileStem = core::util::pathToUtf8(entry.path().stem());

    std::error_code ec;
    summary.fileSize = entry.file_size(ec);
    if (ec) {
        summary.fileSize = 0;
        ec.clear();
    }

    summary.lastModified = entry.last_write_time(ec);
    if (ec) {
        summary.lastModified = {};
        ec.clear();
    }

    std::string readError;
    auto        metadata = io::readEntry(summary.path, "metadata.json", core::format::kMaxArchiveMetaBytes, &readError);
    if (!metadata.has_value()) {
        if (!readError.empty()) {
            log::warn(
                game::activeContext(),
                "Unable to read metadata.json from {}: {}",
                core::util::pathToUtf8(summary.path),
                readError
            );
        }
        summary.replayName = fileStem;
        summary.problem    = "playback.replayBrowser.problem.missingMetadata"_tr();
        return summary;
    }

    try {
        auto meta                 = core::format::PlaybackMeta::fromJson(*metadata);
        summary.replayName        = (meta.name.empty() || meta.name == "Unnamed") ? fileStem : std::move(meta.name);
        summary.worldName         = std::move(meta.worldName);
        summary.gameVersion       = meta.gameVersion;
        summary.protocolVersion   = meta.protocolVersion;
        summary.compatibilityMode = meta.compatibilityWithRuntime();
        summary.durationTicks     = meta.totalTicks;
        summary.totalTicks        = meta.totalTicks;
        summary.canOpen           = (summary.compatibilityMode != core::format::ReplayCompatibilityMode::Incompatible);
        if (!summary.canOpen) {
            summary.problem = "playback.replayBrowser.problem.versionMismatch"_tr(
                meta.gameVersion,
                core::format::PlaybackMeta::currentGameVersion()
            );
        }
    } catch (std::exception const& e) {
        summary.replayName = fileStem;
        summary.problem    = "playback.replayBrowser.problem.invalidMetadata"_tr(e.what());
    }

    return summary;
}

std::optional<ReplaySummary> findExactReplay(std::filesystem::path const& path) {
    if (!hasReplayExtension(path)) return std::nullopt;
    std::error_code                        ec;
    std::filesystem::directory_entry const entry(path, ec);
    if (ec || !entry.is_regular_file(ec)) return std::nullopt;
    return readReplaySummary(entry);
}

int compareText(std::string const& left, std::string const& right) {
    auto normalizedLeft  = lowerCopy(left);
    auto normalizedRight = lowerCopy(right);
    if (normalizedLeft < normalizedRight) return -1;
    if (normalizedLeft > normalizedRight) return 1;
    return 0;
}

int replayDurationTicks(ReplaySummary const& replay) {
    return replay.totalTicks > 0 ? replay.totalTicks : replay.durationTicks;
}

template <typename Compare>
void sortWithDirection(std::vector<ReplaySummary>& replays, Compare compare, bool descending) {
    std::stable_sort(replays.begin(), replays.end(), [&](ReplaySummary const& left, ReplaySummary const& right) {
        if (descending) {
            return compare(right, left);
        }
        return compare(left, right);
    });
}

std::string sanitizeReplayName(std::string_view input) {
    std::string const cleanedRaw(input);
    auto const        first = cleanedRaw.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    auto const  last    = cleanedRaw.find_last_not_of(" \t\r\n");
    std::string cleaned = cleanedRaw.substr(first, last - first + 1);

    std::string result;
    result.reserve(cleaned.size());
    for (char ch : cleaned) {
        switch (ch) {
        case '/':
        case '\\':
        case ':':
        case '*':
        case '?':
        case '"':
        case '<':
        case '>':
        case '|':
            continue;
        default:
            result.push_back(ch);
        }
    }
    while (!result.empty() && (result.back() == '.' || result.back() == ' ')) {
        result.pop_back();
    }
    return result;
}

struct RenameStep {
    std::filesystem::path from;
    std::filesystem::path to;
};

bool planRename(
    std::vector<RenameStep>&     steps,
    std::filesystem::path const& from,
    std::filesystem::path const& to,
    bool                         optional,
    std::string&                 error
) {
    namespace fs = std::filesystem;
    if (from == to) return true;

    std::error_code ec;
    auto const      source = fs::symlink_status(from, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        error = "playback.replayBrowser.error.renameFile"_tr(ec.message());
        return false;
    }
    auto const target = fs::symlink_status(to, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        error = "playback.replayBrowser.error.renameFile"_tr(ec.message());
        return false;
    }
    if (fs::exists(target)) {
        // A symlink or another hard link is a distinct directory entry, even if it resolves to the same file.
        if (!fs::is_regular_file(source) || !fs::is_regular_file(target) || !fs::equivalent(from, to, ec)
            || fs::hard_link_count(from, ec) != 1 || ec) {
            error = "playback.replayBrowser.renameDuplicateError"_tr();
            return false;
        }
        // A case-only rename on a folding filesystem needs two no-replace moves.
        auto temporary  = from;
        temporary      += ".rename.tmp";
        steps.push_back({from, temporary});
        steps.push_back({temporary, to});
        return true;
    }
    if (optional && !fs::exists(source)) return true;
    if (!fs::is_regular_file(source)) {
        error = "playback.replayBrowser.error.fileNotFound"_tr();
        return false;
    }
    steps.push_back({from, to});
    return true;
}

} // namespace

std::string ReplaySummary::displayName() const {
    if (!replayName.empty() && replayName != "Unnamed") return replayName;
    return core::util::pathToUtf8(path.stem());
}

bool ReplaySummary::matches(std::string_view filter) const {
    auto needle = lowerCopy(filter);
    if (needle.empty()) return true;

    return lowerCopy(displayName()).find(needle) != std::string::npos
        || lowerCopy(replayId).find(needle) != std::string::npos
        || lowerCopy(worldName).find(needle) != std::string::npos;
}

std::vector<ReplaySummary> ReplayLibrary::loadReplays() { return loadReplays(utils::PathUtils::getReplaysDir()); }

std::string ReplayLibrary::readThumbnailPng(std::filesystem::path const& path) {
    std::string readError;
    auto        png = io::readEntry(path, "icon.png", MaxReplayThumbnailBytes, &readError);
    if (!png.has_value() && !readError.empty()) {
        log::warn(
            game::activeContext(),
            "Unable to read icon.png from {}: {}",
            core::util::pathToUtf8(path),
            readError
        );
    }
    return png ? std::move(*png) : std::string{};
}

std::vector<ReplaySummary> ReplayLibrary::loadReplays(std::filesystem::path const& replayDir) {
    std::vector<ReplaySummary> replays;

    std::error_code ec;
    if (!std::filesystem::exists(replayDir, ec) || !std::filesystem::is_directory(replayDir, ec)) {
        return replays;
    }

    std::filesystem::directory_iterator iter(replayDir, ec);
    std::filesystem::directory_iterator end;
    while (!ec && iter != end) {
        auto const& entry = *iter;
        if (entry.is_regular_file(ec) && !ec && hasReplayExtension(entry.path())) {
            replays.emplace_back(readReplaySummary(entry));
        }
        iter.increment(ec);
    }

    if (ec) {
        log::warn(
            game::activeContext(),
            "Unable to enumerate replay folder {}: {}",
            core::util::pathToUtf8(replayDir),
            ec.message()
        );
    }

    sortReplays(replays);
    return replays;
}

void ReplayLibrary::sortReplays(std::vector<ReplaySummary>& replays, ReplaySort sort, bool descending) {
    switch (sort) {
    case ReplaySort::ReplayName:
        sortWithDirection(
            replays,
            [](ReplaySummary const& left, ReplaySummary const& right) {
                auto result = compareText(left.displayName(), right.displayName());
                if (result != 0) return result < 0;
                return compareText(left.replayId, right.replayId) < 0;
            },
            descending
        );
        break;
    case ReplaySort::WorldName:
        sortWithDirection(
            replays,
            [](ReplaySummary const& left, ReplaySummary const& right) {
                auto result = compareText(left.worldName, right.worldName);
                if (result != 0) return result < 0;
                return compareText(left.replayId, right.replayId) < 0;
            },
            descending
        );
        break;
    case ReplaySort::Duration:
        sortWithDirection(
            replays,
            [](ReplaySummary const& left, ReplaySummary const& right) {
                auto const leftTicks  = replayDurationTicks(left);
                auto const rightTicks = replayDurationTicks(right);
                if (leftTicks != rightTicks) return leftTicks < rightTicks;
                return compareText(left.replayId, right.replayId) < 0;
            },
            descending
        );
        break;
    case ReplaySort::FileSize:
        sortWithDirection(
            replays,
            [](ReplaySummary const& left, ReplaySummary const& right) {
                if (left.fileSize != right.fileSize) return left.fileSize < right.fileSize;
                return compareText(left.replayId, right.replayId) < 0;
            },
            descending
        );
        break;
    case ReplaySort::LastModified:
    default:
        sortWithDirection(
            replays,
            [](ReplaySummary const& left, ReplaySummary const& right) {
                if (left.lastModified != right.lastModified) return left.lastModified < right.lastModified;
                return compareText(left.replayId, right.replayId) < 0;
            },
            descending
        );
        break;
    }
}

std::vector<ReplaySummary>
ReplayLibrary::filterReplays(std::vector<ReplaySummary> const& replays, std::string_view filter) {
    std::vector<ReplaySummary> filtered;
    std::copy_if(replays.begin(), replays.end(), std::back_inserter(filtered), [filter](ReplaySummary const& replay) {
        return replay.matches(filter);
    });
    return filtered;
}

std::optional<ReplaySummary> ReplayLibrary::findReplay(std::string_view replayIdOrPath) {
    if (replayIdOrPath.empty() || replayIdOrPath.find('\0') != std::string_view::npos) return std::nullopt;
    auto const requestedPath = core::util::utf8ToPath(replayIdOrPath);
    if (requestedPath.is_absolute() || requestedPath.has_root_name()
        || replayIdOrPath.find_first_of("/\\") != std::string_view::npos) {
        return findExactReplay(requestedPath);
    }
    auto const replayDir = utils::PathUtils::getReplaysDir();
    if (hasReplayExtension(requestedPath)) {
        return findExactReplay(replayDir / requestedPath);
    }

    auto replays = loadReplays(replayDir);
    auto query   = lowerCopy(replayIdOrPath);
    for (auto const& replay : replays) {
        if (lowerCopy(core::util::pathToUtf8(replay.path.stem())) == query) return replay;
    }

    for (auto const* ext : {".playback", ".zip"}) {
        auto candidate = replayDir / core::util::utf8ToPath(std::string(replayIdOrPath) + ext);
        if (auto replay = findExactReplay(candidate)) return replay;
    }

    return std::nullopt;
}

bool ReplayLibrary::importReplay(std::filesystem::path const& source, std::string& error) {
    error.clear();
    std::error_code ec;
    if (!hasReplayExtension(source) || !std::filesystem::is_regular_file(source, ec)) {
        error = "playback.replayBrowser.error.invalidImportFile"_tr();
        return false;
    }
    auto directory = utils::PathUtils::getReplaysDir();
    std::filesystem::create_directories(directory, ec);
    if (ec) {
        error = ec.message();
        return false;
    }
    auto destination = directory / source.filename();
    int  suffix      = 1;
    while (std::filesystem::exists(destination, ec)) {
        destination = directory
                    / core::util::utf8ToPath(
                          core::util::pathToUtf8(source.stem()) + " (" + std::to_string(suffix++) + ")"
                          + core::util::pathToUtf8(source.extension())
                    );
    }
    if (ec) {
        error = ec.message();
        return false;
    }
    std::filesystem::copy_file(source, destination, std::filesystem::copy_options::none, ec);
    if (ec) {
        error = ec.message();
        return false;
    }
    auto imported = findExactReplay(destination);
    if (!imported || !imported->canOpen) {
        std::filesystem::remove(destination, ec);
        error = "playback.replayBrowser.error.invalidArchive"_tr();
        return false;
    }
    return true;
}

bool ReplayLibrary::deleteReplay(ReplaySummary const& replay, std::string& error) {
    namespace fs = std::filesystem;
    error.clear();
    std::error_code ec;
    bool const      checkSize = replay.fileSize > 0;
    bool const      checkTime = replay.lastModified != fs::file_time_type{};
    bool const regular = hasReplayExtension(replay.path) && fs::is_regular_file(fs::symlink_status(replay.path, ec));
    if (((checkSize || checkTime) && !regular)
        || (checkSize && (fs::file_size(replay.path, ec) != replay.fileSize || ec))
        || (checkTime && (fs::last_write_time(replay.path, ec) != replay.lastModified || ec))) {
        error = "Replay changed on disk; refresh and retry";
        return false;
    }
    if (!regular || !fs::remove(replay.path, ec)) {
        error = ec ? ec.message() : "playback.replayBrowser.error.fileNotFound"_tr();
        return false;
    }
    return true;
}

bool ReplayLibrary::showInFolder(ReplaySummary const& replay) { return ui::revealPath(replay.path); }

bool ReplayLibrary::renameReplay(ReplaySummary const& replay, std::string_view newName, std::string& error) {
    error.clear();

    auto const name = sanitizeReplayName(newName);
    if (name.empty()) {
        error = "playback.replayBrowser.error.emptyName"_tr();
        return false;
    }

    std::string readError;
    auto const  metadata = io::readEntry(replay.path, "metadata.json", core::format::kMaxArchiveMetaBytes, &readError);
    if (!metadata.has_value()) {
        if (!readError.empty()) {
            log::warn(
                game::activeContext(),
                "Unable to read metadata.json from {}: {}",
                core::util::pathToUtf8(replay.path),
                readError
            );
        }
        error = "playback.replayBrowser.error.renameMissingMetadata"_tr();
        return false;
    }

    std::string updatedJson;
    try {
        auto meta   = core::format::PlaybackMeta::fromJson(*metadata);
        meta.name   = name;
        updatedJson = meta.toJson();
    } catch (std::exception const& e) {
        error = "playback.replayBrowser.error.parseMetadata"_tr(e.what());
        return false;
    }

    if (updatedJson.size() > core::format::kMaxArchiveMetaBytes) {
        error = "playback.replayBrowser.error.renameFile"_tr("Updated metadata.json exceeds the archive size limit");
        return false;
    }

    auto const              newPath = replay.path.parent_path() / core::util::utf8ToPath(name + ".playback");
    std::vector<RenameStep> steps;
    if (newPath != replay.path) {
        using state::editing::ProjectStore;
        if (!planRename(steps, replay.path, newPath, false, error)) return false;
        for (auto const& [from, to] : ProjectStore::plannedRenameProjectMoves(replay.path, newPath)) {
            if (!planRename(steps, from, to, true, error)) return false;
            auto const parent = to.parent_path();
            if (!parent.empty() && from.parent_path() != parent) {
                std::error_code ec;
                std::filesystem::create_directories(parent, ec);
                if (ec || !std::filesystem::is_directory(std::filesystem::symlink_status(parent, ec))) {
                    if (!ec) ec = std::make_error_code(std::errc::not_a_directory);
                    error = "playback.replayBrowser.error.renameFile"_tr(ec.message());
                    return false;
                }
            }
        }
    }

    // Claim every destination before editing the archive, so a lost race leaves metadata intact.
    std::size_t moved    = 0;
    auto const  rollback = [&] {
        while (moved > 0) {
            auto const&     step = steps[--moved];
            std::error_code ec;
            if (!io::moveFileNoReplace(step.to, step.from, ec)) {
                log::error(
                    game::activeContext(),
                    "Cannot restore {}: {}",
                    core::util::pathToUtf8(step.from),
                    ec.message()
                );
                // A failed case-only rollback did not claim its intermediate name.
                if (moved > 0 && steps[moved - 1].to == step.from) --moved;
            }
        }
    };
    for (auto const& step : steps) {
        std::error_code ec;
        if (!io::moveFileNoReplace(step.from, step.to, ec)) {
            rollback();
            error = ec == std::errc::file_exists ? "playback.replayBrowser.renameDuplicateError"_tr()
                                                 : "playback.replayBrowser.error.renameFile"_tr(ec.message());
            return false;
        }
        ++moved;
    }
    if (updatedJson == *metadata) return true;
    try {
        if (io::replaceEntry(newPath, "metadata.json", updatedJson, error)) return true;
    } catch (std::exception const& e) {
        rollback();
        error = "playback.replayBrowser.error.renameFile"_tr(e.what());
        return false;
    } catch (...) {
        rollback();
        throw;
    }
    rollback();
    return false;
}

} // namespace playback::io
