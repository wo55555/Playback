#include "playback/io/ReplayPackArchive.h"

#include "playback/io/ZipArchive.h"
#include "playback/utils/Log.h"

#include "xxhash.h"
// Use libzip directly for streaming multi-megabyte pack entries.
#include "zip.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playback::core::io::packs {

namespace {

constexpr std::string_view ArchiveRoot = "resource_packs/";
constexpr std::string_view IndexEntry  = "resource_packs/index.json";
constexpr int              IndexFormat = 1;
// Kept beside resource_packs/ so the local cache paths it lists never reach the exported replay.
constexpr std::string_view ServerPacksFile = "server_packs.json";

// Extracted packs are kept between loads of the same replay: the mount is renamed into the cache on release and back
// to a fresh mount path next time, one directory rename instead of thousands of file writes.
// Same length as replay_packs/<8 hex>: pack-internal paths already run close to MAX_PATH.
constexpr std::string_view CacheDirName      = "replay_cache";
constexpr std::string_view CacheCompleteFile = "complete";
constexpr std::string_view CacheKeyFile      = "cache_key";
constexpr int              CacheFormat       = 1;
constexpr size_t           CacheEntries      = 3;

bool isStopRequested(std::atomic<bool> const* stopRequested) noexcept {
    return stopRequested != nullptr && stopRequested->load(std::memory_order_acquire);
}

bool isReservedDeviceName(std::string_view component) {
    auto        stem = component.substr(0, component.find('.'));
    std::string upper(stem);
    std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    if (upper == "CON" || upper == "PRN" || upper == "AUX" || upper == "NUL") return true;
    if (upper.size() == 4 && (upper.starts_with("COM") || upper.starts_with("LPT")) && upper[3] >= '0'
        && upper[3] <= '9') {
        return true;
    }
    return false;
}

enum class ZipPackStatus { Ok, Cancel, Fail };

struct ZipPackResult {
    ZipPackStatus status{ZipPackStatus::Fail};
    uint64_t      files{};
    uint64_t      bytes{};
};

// One pack per zip. STORE only: the files are already compressed or encrypted.
ZipPackResult zipPackDirectory(
    std::filesystem::path const& source,
    std::filesystem::path const& destination,
    std::atomic<bool> const*     stopRequested
) {
    ZipPackResult   result;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(source / "manifest.json", ec)) {
        log::warn(game::activeContext(), "Resource pack {} has no manifest.json; skipping", toUtf8(source));
        return result;
    }

    auto part  = destination;
    part      += ".part";
    std::filesystem::remove(part, ec);

    auto discardPart = [&] {
        std::error_code removeError;
        std::filesystem::remove(part, removeError);
    };

    int   zipError = 0;
    auto* archive  = zip_open(toUtf8(part).c_str(), ZIP_CREATE | ZIP_TRUNCATE, &zipError);
    if (!archive) {
        zip_error_t error{};
        zip_error_init_with_code(&error, zipError);
        log::warn(game::activeContext(), "Unable to create {}: {}", toUtf8(part), zip_error_strerror(&error));
        zip_error_fini(&error);
        return result;
    }

    for (auto it = std::filesystem::recursive_directory_iterator(source, ec);
         !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
        if (isStopRequested(stopRequested)) {
            zip_discard(archive);
            discardPart();
            result.status = ZipPackStatus::Cancel;
            return result;
        }
        if (!it->is_regular_file(ec)) continue;

        auto relative = std::filesystem::relative(it->path(), source, ec);
        if (ec) break;
        auto entryName = toUtf8(relative);
        std::replace(entryName.begin(), entryName.end(), '\\', '/');
        auto size = it->file_size(ec);
        if (ec) break;

        auto* buffer = static_cast<char*>(std::malloc(size == 0 ? 1 : static_cast<size_t>(size)));
        if (!buffer) {
            zip_discard(archive);
            discardPart();
            log::warn(game::activeContext(), "Unable to read {} into memory", toUtf8(it->path()));
            return result;
        }
        {
            std::ifstream input(it->path(), std::ios::binary);
            if (size > 0) input.read(buffer, static_cast<std::streamsize>(size));
            if (!input) {
                std::free(buffer);
                zip_discard(archive);
                discardPart();
                log::warn(game::activeContext(), "Unable to read {}", toUtf8(it->path()));
                return result;
            }
        }

        auto* sourceBuffer = zip_source_buffer(archive, buffer, size, 1);
        if (!sourceBuffer) {
            std::string const err = zip_strerror(archive);
            std::free(buffer);
            zip_discard(archive);
            discardPart();
            log::warn(game::activeContext(), "Unable to create zip source for {}: {}", entryName, err);
            return result;
        }
        auto index = zip_file_add(archive, entryName.c_str(), sourceBuffer, ZIP_FL_ENC_UTF_8);
        if (index < 0) {
            std::string const err = zip_strerror(archive);
            zip_source_free(sourceBuffer);
            zip_discard(archive);
            discardPart();
            log::warn(game::activeContext(), "Unable to add {} to {}: {}", entryName, toUtf8(part), err);
            return result;
        }
        if (zip_set_file_compression(archive, static_cast<zip_uint64_t>(index), ZIP_CM_STORE, 0) != 0) {
            log::warn(game::activeContext(), "Unable to store {} uncompressed: {}", entryName, zip_strerror(archive));
        }
        result.bytes += size;
        ++result.files;
    }
    if (ec) {
        zip_discard(archive);
        discardPart();
        log::warn(game::activeContext(), "Unable to read resource pack {}: {}", toUtf8(source), ec.message());
        return result;
    }

    if (zip_close(archive) < 0) {
        log::warn(game::activeContext(), "Unable to close {}: {}", toUtf8(part), zip_strerror(archive));
        zip_discard(archive);
        discardPart();
        return result;
    }

    std::filesystem::rename(part, destination, ec);
    if (ec) {
        discardPart();
        log::warn(game::activeContext(), "Unable to finalize {}: {}", toUtf8(destination), ec.message());
        return result;
    }
    result.status = ZipPackStatus::Ok;
    return result;
}

std::optional<nlohmann::json> readJsonFile(std::filesystem::path const& file) {
    std::ifstream input(file, std::ios::binary);
    if (!input) return std::nullopt;
    auto json = nlohmann::json::parse(input, nullptr, false);
    if (json.is_discarded() || !json.is_object()) return std::nullopt;
    return json;
}

bool writeJsonFile(std::filesystem::path const& file, nlohmann::json const& json) {
    auto temporary  = file;
    temporary      += ".tmp";
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) return false;
        output << json.dump(2);
        output.close();
        if (!output) return false;
    }
    std::error_code ec;
    std::filesystem::rename(temporary, file, ec);
    return !ec;
}

std::optional<std::string> readEntry(zip_t* archive, zip_uint64_t index, uint64_t expectedSize) {
    std::unique_ptr<zip_file_t, decltype(&zip_fclose)> file(zip_fopen_index(archive, index, 0), &zip_fclose);
    if (!file) return std::nullopt;
    std::string data(static_cast<size_t>(expectedSize), '\0');
    size_t      offset = 0;
    while (offset < data.size()) {
        auto read = zip_fread(file.get(), data.data() + offset, data.size() - offset);
        if (read <= 0) return std::nullopt;
        offset += static_cast<size_t>(read);
    }
    char extra{};
    if (zip_fread(file.get(), &extra, 1) != 0 || zip_fclose(file.release()) != 0) return std::nullopt;
    return data;
}

std::optional<EmbeddedPackIndex> parseIndex(nlohmann::json const& json) {
    EmbeddedPackIndex index;
    if (!json.is_object() || !json.contains("packs") || !json["packs"].is_array()) return std::nullopt;
    if (json.contains("formatVersion") && json["formatVersion"] != IndexFormat) return std::nullopt;
    for (auto const& pack : json["packs"]) {
        for (auto field : {"folder", "uuid", "version"}) {
            if (!pack.contains(field) || !pack[field].is_string()
                || pack[field].get_ref<std::string const&>().empty()) {
                return std::nullopt;
            }
        }
        auto const& folder = pack["folder"].get_ref<std::string const&>();
        if (!isFolderName(folder) || !index.folders.insert(folder).second) return std::nullopt;
        auto const& uuid    = pack["uuid"].get_ref<std::string const&>();
        auto const& version = pack["version"].get_ref<std::string const&>();
        index.keys.insert(packKey(uuid, version));
        index.packs.push_back(EmbeddedPackEntry{uuid, version, folder});
        if (pack.contains("bytes") && !pack["bytes"].is_number_unsigned()) return std::nullopt;
        if (pack.contains("files")) {
            auto const& files = pack["files"];
            if (!files.is_number_unsigned()
                || files.get<uint64_t>() > std::numeric_limits<size_t>::max() - index.files) {
                return std::nullopt;
            }
            index.files += files.get<size_t>();
        }
    }
    return index;
}

struct ExtractEntry {
    zip_uint64_t          index{};
    uint64_t              size{};
    std::filesystem::path target;
};

struct ThreadJoinGuard {
    std::vector<std::thread>& threads;
    ~ThreadJoinGuard() {
        for (auto& thread : threads) {
            if (thread.joinable()) thread.join();
        }
    }
};

void writeExtractedEntry(zip_t* archive, ExtractEntry const& entry) {
    auto data = readEntry(archive, entry.index, entry.size);
    if (!data) throw std::runtime_error("Unable to read resource pack entry for " + toUtf8(entry.target));
    std::ofstream output(entry.target, std::ios::binary | std::ios::trunc);
    output.write(data->data(), static_cast<std::streamsize>(data->size()));
    if (!output) throw std::runtime_error("Unable to write " + toUtf8(entry.target));
}

// Extracts resource_packs/<folder>/** into destination. Throws on anything that looks like a path escape.
// Names are checked and directories created up front; the file writes, which dominate, run on a few threads that
// each open their own read-only handle (a libzip archive is not thread-safe).
size_t extractEmbeddedPacks(
    zip_t*                       archive,
    std::string const&           archivePath,
    EmbeddedPackIndex const&     index,
    std::filesystem::path const& destination
) {
    std::unordered_set<std::string> seen;
    std::vector<ExtractEntry>       entries;
    std::set<std::filesystem::path> directories;
    auto const                      count = zip_get_num_entries(archive, 0);
    for (zip_int64_t i = 0; i < count; ++i) {
        auto const* rawName = zip_get_name(archive, static_cast<zip_uint64_t>(i), 0);
        if (!rawName) continue;
        std::string_view name(rawName);
        if (!name.starts_with(ArchiveRoot) || name == IndexEntry || name.ends_with('/')) continue;

        auto relative   = name.substr(ArchiveRoot.size());
        auto components = splitSafePath(relative);
        if (!components || components->size() < 2) {
            throw std::runtime_error("Unsafe resource pack entry name: " + std::string(name));
        }
        if (!index.folders.contains(std::string((*components)[0]))) continue;
        if (!seen.insert(lowercase(relative)).second) {
            throw std::runtime_error("Duplicate resource pack entry: " + std::string(name));
        }

        zip_stat_t stat{};
        zip_stat_init(&stat);
        if (zip_stat_index(archive, static_cast<zip_uint64_t>(i), 0, &stat) != 0 || !(stat.valid & ZIP_STAT_SIZE)) {
            throw std::runtime_error("Unable to stat resource pack entry " + std::string(name));
        }

        auto target = destination / fromUtf8(relative);
        directories.insert(target.parent_path());
        entries.push_back({static_cast<zip_uint64_t>(i), stat.size, std::move(target)});
    }

    for (auto const& directory : directories) {
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        if (ec) throw std::runtime_error("Unable to create " + toUtf8(directory) + ": " + ec.message());
    }

    auto const hardware = std::max<size_t>(2, std::thread::hardware_concurrency());
    auto const workers  = std::min<size_t>({size_t{4}, hardware / 2, std::max<size_t>(1, entries.size() / 64)});
    if (workers <= 1) {
        for (auto const& entry : entries) writeExtractedEntry(archive, entry);
        return entries.size();
    }

    std::atomic<size_t> next{0};
    std::atomic<bool>   failed{false};
    std::mutex          errorMutex;
    std::string         error;
    auto                fail = [&](std::string message) {
        std::scoped_lock lock(errorMutex);
        if (error.empty()) error = std::move(message);
        failed.store(true, std::memory_order_relaxed);
    };
    {
        std::vector<std::thread> threads;
        threads.reserve(workers);
        ThreadJoinGuard joinGuard{threads};
        for (size_t worker = 0; worker < workers; ++worker) {
            threads.emplace_back([&] {
                int                                          zipError = 0;
                std::unique_ptr<zip_t, decltype(&zip_close)> handle(
                    zip_open(archivePath.c_str(), ZIP_RDONLY, &zipError),
                    &zip_close
                );
                if (!handle) {
                    fail(std::format("Unable to reopen the replay archive ({})", zipError));
                    return;
                }
                while (!failed.load(std::memory_order_relaxed)) {
                    auto const position = next.fetch_add(1, std::memory_order_relaxed);
                    if (position >= entries.size()) return;
                    try {
                        writeExtractedEntry(handle.get(), entries[position]);
                    } catch (std::exception const& exception) {
                        fail(exception.what());
                    } catch (...) {
                        fail("Unable to extract a resource pack entry");
                    }
                }
            });
        }
    }
    if (failed.load()) throw std::runtime_error(error);
    return entries.size();
}

std::filesystem::path cacheParent(std::filesystem::path const& sharedTempDir) {
    return sharedTempDir / std::string(CacheDirName);
}

std::string cacheKeyFor(std::string const& indexText, std::filesystem::path const& replayFile) {
    std::error_code ec;
    auto const      size  = std::filesystem::file_size(replayFile, ec);
    auto const      mtime = std::filesystem::last_write_time(replayFile, ec).time_since_epoch().count();
    auto const      key   = std::format("{}|{}|{}|{}", CacheFormat, size, mtime, indexText);
    return std::format("{:08x}", static_cast<uint32_t>(XXH3_64bits(key.data(), key.size())));
}

bool cacheEntryComplete(std::filesystem::path const& entry) {
    std::error_code ec;
    return std::filesystem::is_regular_file(entry / std::string(CacheCompleteFile), ec)
        && std::filesystem::is_directory(entry / "embedded", ec);
}

// Drops unfinished entries and keeps the most recently used complete ones.
void pruneCache(std::filesystem::path const& sharedTempDir, std::filesystem::path const& keep) {
    std::error_code                    ec;
    std::vector<std::filesystem::path> children;
    for (auto it = std::filesystem::directory_iterator(cacheParent(sharedTempDir), ec);
         !ec && it != std::filesystem::directory_iterator();
         it.increment(ec)) {
        children.push_back(it->path());
    }

    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> complete;
    for (auto const& path : children) {
        if (path == keep) continue;
        if (!cacheEntryComplete(path)) {
            std::error_code removeError;
            std::filesystem::remove_all(path, removeError);
            continue;
        }
        std::error_code timeError;
        complete.emplace_back(std::filesystem::last_write_time(path / std::string(CacheCompleteFile), timeError), path);
    }
    std::sort(complete.begin(), complete.end(), [](auto const& lhs, auto const& rhs) { return lhs.first > rhs.first; });
    for (size_t index = CacheEntries > 0 ? CacheEntries - 1 : 0; index < complete.size(); ++index) {
        std::error_code removeError;
        std::filesystem::remove_all(complete[index].second, removeError);
    }
}

std::optional<nlohmann::json> readIndexFile(std::filesystem::path const& path) {
    if (std::filesystem::symlink_status(path).type() == std::filesystem::file_type::not_found) return std::nullopt;
    auto index = readJsonFile(path);
    if (!index || !parseIndex(*index)) throw std::runtime_error("resource_packs/index.json is malformed or unreadable");
    return index;
}

nlohmann::json indexForEmbedding(std::filesystem::path const& root) {
    if (auto index = readIndexFile(root / "index.json")) return std::move(*index);
    return {
        {"formatVersion", IndexFormat            },
        {"packs",         nlohmann::json::array()}
    };
}

bool packOnDisk(std::filesystem::path const& root, std::string const& folder) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(root / (folder + ".zip"), ec)) return true;
    return std::filesystem::is_directory(root / folder, ec);
}

bool writeIndexFile(std::filesystem::path const& root, nlohmann::json const& index) {
    if (!parseIndex(index) || !writeJsonFile(root / "index.json", index)) {
        log::warn(game::activeContext(), "Unable to write the embedded resource pack index");
        return false;
    }
    return true;
}

bool embedPack(
    std::filesystem::path const& root,
    nlohmann::json&              index,
    ServerPackSource const&      pack,
    std::filesystem::path const& source,
    std::atomic<bool> const*     stopRequested
) {
    auto zipped = zipPackDirectory(source, root / (pack.folder + ".zip"), stopRequested);
    if (zipped.status != ZipPackStatus::Ok) return false;
    // Only publish the new in-memory index after the corresponding disk update succeeds.
    auto  next  = index;
    auto& packs = next["packs"];
    auto  existing =
        std::find_if(packs.begin(), packs.end(), [&](auto const& item) { return item["folder"] == pack.folder; });
    nlohmann::json entry{
        {"uuid",    pack.uuid   },
        {"version", pack.version},
        {"folder",  pack.folder },
        {"files",   zipped.files},
        {"bytes",   zipped.bytes},
    };
    if (existing == packs.end()) packs.push_back(std::move(entry));
    else *existing = std::move(entry);
    if (!writeIndexFile(root, next)) return false;
    index = std::move(next);
    return true;
}

bool storePackFile(
    playback::io::ArchiveEntryWriter& writer,
    std::string_view                  entryName,
    std::filesystem::path const&      file,
    size_t                            size
) {
    std::ifstream        input(file, std::ios::binary);
    std::vector<uint8_t> data(size);
    if (size) input.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(size));
    return input && writer.writeBuffer(entryName, data, playback::io::ArchiveCompression::Store);
}

bool clonePackZip(
    playback::io::ArchiveEntryWriter& writer,
    std::filesystem::path const&      packZip,
    std::string const&                folder,
    PackExportStats&                  stats
) {
    auto                                           path     = toUtf8(packZip);
    int                                            zipError = 0;
    std::unique_ptr<zip_t, decltype(&zip_discard)> source(
        zip_open(path.c_str(), ZIP_RDONLY | ZIP_CHECKCONS, &zipError),
        &zip_discard
    );
    if (!source) {
        log::warn(game::activeContext(), "Unable to open pack zip {}: {}", toUtf8(packZip), zipError);
        return false;
    }

    if (zip_name_locate(source.get(), "manifest.json", 0) < 0) return false;
    auto const count = zip_get_num_entries(source.get(), 0);
    if (count < 0) return false;
    for (zip_int64_t i = 0; i < count; ++i) {
        auto const* rawName = zip_get_name(source.get(), static_cast<zip_uint64_t>(i), 0);
        if (!rawName) return false;
        std::string_view name(rawName);
        if (name.ends_with('/')) continue;
        if (!splitSafePath(name)) return false;

        zip_stat_t stat{};
        zip_stat_init(&stat);
        if (zip_stat_index(source.get(), static_cast<zip_uint64_t>(i), 0, &stat) != 0
            || !(stat.valid & ZIP_STAT_SIZE)) {
            log::warn(game::activeContext(), "Unable to stat {} in {}", name, toUtf8(packZip));
            return false;
        }
        auto data = readEntry(source.get(), static_cast<zip_uint64_t>(i), stat.size);
        if (!data) {
            log::warn(game::activeContext(), "Unable to read {} from {}", name, toUtf8(packZip));
            return false;
        }
        auto entryName = std::string(ArchiveRoot) + folder + "/" + std::string(name);
        auto bytes     = std::span<uint8_t const>(reinterpret_cast<uint8_t const*>(data->data()), data->size());
        if (!writer.writeBuffer(entryName, bytes, playback::io::ArchiveCompression::Store)) return false;
        stats.bytes += data->size();
        ++stats.entries;
    }
    return true;
}

bool clonePackDirectory(
    playback::io::ArchiveEntryWriter& writer,
    std::filesystem::path const&      directory,
    std::string const&                folder,
    PackExportStats&                  stats
) {
    bool hasManifest = false;
    for (auto const& entry : std::filesystem::recursive_directory_iterator(directory)) {
        if (entry.is_directory() || entry.path().extension() == ".tmp") continue;
        if (!entry.is_regular_file()) return false;
        auto relativeName = toUtf8(entry.path().lexically_relative(directory));
        std::replace(relativeName.begin(), relativeName.end(), '\\', '/');
        if (!splitSafePath(relativeName)) return false;
        auto size      = entry.file_size();
        auto entryName = std::string(ArchiveRoot) + folder + "/" + relativeName;
        if (!storePackFile(writer, entryName, entry.path(), static_cast<size_t>(size))) return false;
        if (relativeName == "manifest.json") hasManifest = true;
        stats.bytes += size;
        ++stats.entries;
    }
    return hasManifest;
}

} // namespace

std::optional<EmbeddedPackIndex> parseEmbeddedPackIndex(std::string_view indexJson) {
    return parseIndex(nlohmann::json::parse(indexJson, nullptr, false));
}

std::filesystem::path fromUtf8(std::string_view text) {
    if (text.empty()) return {};
    return std::filesystem::path(std::u8string(reinterpret_cast<char8_t const*>(text.data()), text.size()));
}

std::string toUtf8(std::filesystem::path const& path) {
    auto text = path.generic_u8string();
    return std::string(reinterpret_cast<char const*>(text.data()), text.size());
}

std::string lowercase(std::string_view text) {
    std::string result(text);
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return result;
}

std::string packKey(std::string_view uuid, std::string_view version) {
    return lowercase(uuid) + "_" + std::string(version);
}

// Short on purpose: pack-internal paths run close to MAX_PATH, and the game reads the mount without long-path support.
std::string folderFor(std::string const& key) {
    return std::format("{:012x}", XXH3_64bits(key.data(), key.size()) & 0xFFFFFFFFFFFFull);
}

// Archive names are untrusted: only plain relative components may reach the file system.
bool isSafeComponent(std::string_view component) {
    if (component.empty() || component == "." || component == "..") return false;
    if (component.back() == '.' || component.back() == ' ') return false;
    for (unsigned char c : component) {
        if (c < 0x20 || c == '<' || c == '>' || c == ':' || c == '"' || c == '\\' || c == '|' || c == '?' || c == '*') {
            return false;
        }
    }
    return !isReservedDeviceName(component);
}

bool isFolderName(std::string_view folder) {
    return isSafeComponent(folder) && std::all_of(folder.begin(), folder.end(), [](unsigned char c) {
               return std::isalnum(c) != 0 || c == '.' || c == '-' || c == '_';
           });
}

std::optional<std::vector<std::string_view>> splitSafePath(std::string_view relative) {
    if (relative.empty()) return std::nullopt;
    std::vector<std::string_view> components;
    size_t                        start = 0;
    while (start <= relative.size()) {
        auto end       = relative.find('/', start);
        auto component = relative.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        if (!isSafeComponent(component)) return std::nullopt;
        components.push_back(component);
        if (end == std::string_view::npos) break;
        start = end + 1;
    }
    return components;
}

// Reads the uuid_version key from a pack's manifest.json header.
std::optional<std::string> manifestKey(std::filesystem::path const& packDir) {
    std::ifstream input(packDir / "manifest.json", std::ios::binary);
    if (!input) return std::nullopt;
    auto json = nlohmann::json::parse(input, nullptr, false, true);
    if (json.is_discarded() || !json.is_object() || !json.contains("header") || !json["header"].is_object()) {
        return std::nullopt;
    }
    auto const& header = json["header"];
    auto        uuid   = header.value("uuid", std::string{});
    if (uuid.empty() || !header.contains("version")) return std::nullopt;

    std::string version;
    auto const& raw = header["version"];
    if (raw.is_array() && raw.size() == 3 && raw[0].is_number_integer() && raw[1].is_number_integer()
        && raw[2].is_number_integer()) {
        version = std::format("{}.{}.{}", raw[0].get<int64_t>(), raw[1].get<int64_t>(), raw[2].get<int64_t>());
    } else if (raw.is_string()) {
        version = raw.get<std::string>();
    } else {
        return std::nullopt;
    }
    return packKey(uuid, version);
}

// Copies a downloaded pack as is. The destination is removed again on any failure.
std::optional<PackCopyResult>
copyPackDirectory(std::filesystem::path const& source, std::filesystem::path const& destination) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(source / "manifest.json", ec)) {
        log::warn(game::activeContext(), "Resource pack {} has no manifest.json; skipping", toUtf8(source));
        return std::nullopt;
    }

    auto fail = [&destination](std::string_view reason) -> std::optional<PackCopyResult> {
        log::warn(game::activeContext(), "Unable to copy resource pack to {}: {}", toUtf8(destination), reason);
        std::error_code removeError;
        std::filesystem::remove_all(destination, removeError);
        return std::nullopt;
    };

    PackCopyResult result;
    for (auto it = std::filesystem::recursive_directory_iterator(source, ec);
         !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        auto target = destination / std::filesystem::relative(it->path(), source, ec);
        if (ec) break;
        std::filesystem::create_directories(target.parent_path(), ec);
        if (ec) break;
        std::filesystem::copy_file(it->path(), target, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) break;
        result.bytes += it->file_size(ec);
        ++result.files;
    }
    if (ec) return fail(ec.message());
    return result;
}

EmbedJobResult embedServerPacks(
    std::filesystem::path const& recordDir,
    ServerPackSnapshot const&    snapshot,
    std::atomic<bool> const*     stopRequested
) {
    EmbedJobResult result;
    try {
        auto            root = recordDir / "resource_packs";
        std::error_code ec;
        std::filesystem::create_directories(root, ec);
        if (ec) {
            log::warn(game::activeContext(), "Unable to create {}: {}", toUtf8(root), ec.message());
            return result;
        }

        auto index = indexForEmbedding(root);
        for (auto const& pack : snapshot.announced) {
            if (isStopRequested(stopRequested)) break;
            if (pack.directory.empty()) continue;
            auto const& packs = index["packs"];
            if (std::any_of(
                    packs.begin(),
                    packs.end(),
                    [&](auto const& item) {
                        return item["folder"] == pack.folder && item["uuid"] == pack.uuid
                            && item["version"] == pack.version;
                    }
                )
                && packOnDisk(root, pack.folder)) {
                ++result.present;
                continue;
            }
            if (embedPack(root, index, pack, pack.directory, stopRequested)) {
                ++result.zipped;
            } else {
                ++result.failed;
            }
        }

        auto server = readJsonFile(recordDir / ServerPacksFile)
                          .value_or(
                              nlohmann::json{
                                  {"packs",            nlohmann::json::array()},
                                  {"cacheDirectories", nlohmann::json::array()}
        }
                          );
        if (!server.contains("packs") || !server["packs"].is_array()) server["packs"] = nlohmann::json::array();
        if (!server.contains("cacheDirectories") || !server["cacheDirectories"].is_array()) {
            server["cacheDirectories"] = nlohmann::json::array();
        }
        auto  changed = false;
        auto& packs   = server["packs"];
        for (auto const& pack : snapshot.announced) {
            nlohmann::json entry{
                {"uuid",    pack.uuid   },
                {"version", pack.version},
                {"folder",  pack.folder }
            };
            if (std::find(packs.begin(), packs.end(), entry) != packs.end()) continue;
            packs.push_back(std::move(entry));
            changed = true;
        }
        auto& known = server["cacheDirectories"];
        for (auto const& directory : snapshot.cacheDirectories) {
            auto text = toUtf8(directory);
            if (std::find(known.begin(), known.end(), text) != known.end()) continue;
            known.push_back(std::move(text));
            changed = true;
        }
        if (changed && !writeJsonFile(recordDir / ServerPacksFile, server)) {
            log::warn(game::activeContext(), "Unable to write the announced server resource pack list");
        }
        if (result.zipped > 0) log::info(game::activeContext(), "Embedded {} server resource packs", result.zipped);
    } catch (std::exception const& exception) {
        log::warn(game::activeContext(), "Unable to embed server resource packs: {}", exception.what());
    }
    return result;
}

size_t completeServerPacks(std::filesystem::path const& recordDir) {
    try {
        auto server = readJsonFile(recordDir / ServerPacksFile);
        if (!server || !server->contains("packs") || !(*server)["packs"].is_array()) return 0;

        auto                            root  = recordDir / "resource_packs";
        auto                            index = indexForEmbedding(root);
        std::unordered_set<std::string> present;
        for (auto const& pack : index["packs"]) {
            if (!packOnDisk(root, pack.at("folder").get<std::string>())) continue;
            present.insert(packKey(pack.value("uuid", std::string{}), pack.value("version", std::string{})));
        }

        std::unordered_map<std::string, ServerPackSource> missing;
        for (auto const& entry : (*server)["packs"]) {
            ServerPackSource pack{
                entry.value("uuid", std::string{}),
                entry.value("version", std::string{}),
                entry.value("folder", std::string{}),
                {},
                -1
            };
            auto key = packKey(pack.uuid, pack.version);
            if (pack.uuid.empty() || !isSafeComponent(pack.folder) || present.contains(key)) continue;
            missing.emplace(std::move(key), std::move(pack));
        }
        if (missing.empty()) return 0;

        std::error_code ec;
        std::filesystem::create_directories(root, ec);
        size_t copied = 0;
        if (server->contains("cacheDirectories") && (*server)["cacheDirectories"].is_array()) {
            for (auto const& directory : (*server)["cacheDirectories"]) {
                if (missing.empty()) break;
                if (!directory.is_string()) continue;
                for (auto it = std::filesystem::directory_iterator(fromUtf8(directory.get<std::string>()), ec);
                     !ec && it != std::filesystem::directory_iterator() && !missing.empty();
                     it.increment(ec)) {
                    if (!it->is_directory(ec)) continue;
                    auto key = manifestKey(it->path());
                    if (!key) continue;
                    auto found = missing.find(*key);
                    if (found == missing.end()) continue;
                    if (embedPack(root, index, found->second, it->path(), nullptr)) {
                        ++copied;
                        missing.erase(found);
                    }
                }
                ec.clear();
            }
        }
        if (copied > 0)
            log::info(game::activeContext(), "Embedded {} server resource packs from the local cache", copied);
        for (auto const& [key, _] : missing) {
            log::warn(
                game::activeContext(),
                "Server resource pack {} is not in the local cache; it is not embedded",
                key
            );
        }
        return missing.size();
    } catch (std::exception const& exception) {
        log::warn(
            game::activeContext(),
            "Unable to embed server resource packs from the local cache: {}",
            exception.what()
        );
        return 0;
    }
}

PackExportStats
writeReplayResourcePacks(playback::io::ArchiveEntryWriter& writer, std::filesystem::path const& recordDir) {
    PackExportStats stats;
    auto const      root      = recordDir / "resource_packs";
    auto const      indexPath = root / "index.json";
    auto const      index     = readIndexFile(indexPath);
    if (!index) {
        if (std::filesystem::exists(root) && !std::filesystem::is_empty(root)) {
            throw std::runtime_error("Missing resource_packs/index.json for staged packs");
        }
        return stats;
    }
    if (!storePackFile(writer, IndexEntry, indexPath, static_cast<size_t>(std::filesystem::file_size(indexPath)))) {
        throw std::runtime_error("Unable to export resource pack index");
    }

    for (auto const& pack : (*index)["packs"]) {
        auto const& folder  = pack["folder"].get_ref<std::string const&>();
        auto const  zipPath = root / (folder + ".zip");
        auto const  before  = stats;
        bool const  copied  = std::filesystem::exists(zipPath) ? clonePackZip(writer, zipPath, folder, stats)
                                                               : clonePackDirectory(writer, root / folder, folder, stats);
        if (!copied || stats.entries == before.entries
            || (pack.contains("files") && pack["files"] != stats.entries - before.entries)
            || (pack.contains("bytes") && pack["bytes"] != stats.bytes - before.bytes)) {
            throw std::runtime_error("Incomplete resource pack export: " + folder);
        }
        ++stats.packs;
    }
    return stats;
}

PackEmbedWorker::PackEmbedWorker(std::filesystem::path recordDir)
: mRecordDir(std::move(recordDir)),
  mThread([this] { workerLoop(); }) {}

PackEmbedWorker::~PackEmbedWorker() {
    if (mThread.joinable()) cancel();
}

void PackEmbedWorker::submit(ServerPackSnapshot snapshot) {
    std::string signature;
    for (auto const& pack : snapshot.announced) {
        signature += std::format("{}_{}:{}:{};", pack.uuid, pack.version, pack.origin, pack.directory.empty());
    }
    {
        std::lock_guard lock(mMutex);
        if (mCancelled || mFinishing) return;
        // Snapshots repeat every five minutes; only a changed pack state needs another pass.
        if (signature == mLastSignature) return;
        mLastSignature = std::move(signature);
        mQueue.push_back(std::move(snapshot));
    }
    mCv.notify_one();
}

void PackEmbedWorker::finish() {
    {
        std::lock_guard lock(mMutex);
        mFinishing = true;
    }
    mCv.notify_all();
    if (mThread.joinable()) mThread.join();
}

void PackEmbedWorker::cancel() {
    {
        std::lock_guard lock(mMutex);
        mCancelled = true;
        mQueue.clear();
    }
    mStopRequested.store(true, std::memory_order_release);
    mCv.notify_all();
    if (mThread.joinable()) mThread.join();
    std::error_code ec;
    auto            root = mRecordDir / "resource_packs";
    if (!std::filesystem::is_directory(root, ec)) return;
    for (auto it = std::filesystem::directory_iterator(root, ec); !ec && it != std::filesystem::directory_iterator();
         it.increment(ec)) {
        std::error_code removeError;
        if (it->path().extension() == ".part") std::filesystem::remove(it->path(), removeError);
    }
}

void PackEmbedWorker::workerLoop() {
    while (true) {
        ServerPackSnapshot snapshot;
        {
            std::unique_lock lock(mMutex);
            mCv.wait(lock, [&] {
                return mStopRequested.load(std::memory_order_acquire) || mCancelled || !mQueue.empty() || mFinishing;
            });
            if ((mStopRequested.load(std::memory_order_acquire) || mCancelled) && mQueue.empty()) return;
            if (mQueue.empty()) {
                if (mFinishing) return;
                continue;
            }
            snapshot = std::move(mQueue.front());
            mQueue.erase(mQueue.begin());
        }
        (void)embedServerPacks(mRecordDir, snapshot, &mStopRequested);
        if (mStopRequested.load(std::memory_order_acquire)) return;
    }
}

EmbeddedPackIndexReadResult readEmbeddedPackIndex(std::filesystem::path const& replayFile, std::size_t maxBytes) {
    auto entry = playback::io::readEntryDetailed(replayFile, IndexEntry, maxBytes);
    switch (entry.status) {
    case playback::io::ZipEntryReadStatus::NotFound:
        return {EmbeddedPackIndexStatus::NotFound, {}, {}, std::move(entry.error)};
    case playback::io::ZipEntryReadStatus::TooLarge:
        return {EmbeddedPackIndexStatus::TooLarge, {}, {}, std::move(entry.error)};
    case playback::io::ZipEntryReadStatus::Error:
        return {EmbeddedPackIndexStatus::ReadError, {}, {}, std::move(entry.error)};
    case playback::io::ZipEntryReadStatus::Ok:
        break;
    }
    auto index = parseEmbeddedPackIndex(entry.data);
    if (!index) {
        return {EmbeddedPackIndexStatus::Malformed, {}, {}, "resource_packs/index.json is malformed"};
    }
    if (index->folders.empty()) {
        return {
            EmbeddedPackIndexStatus::Empty,
            std::move(entry.data),
            std::move(*index),
            "resource_packs/index.json is empty"
        };
    }
    return {EmbeddedPackIndexStatus::Ok, std::move(entry.data), std::move(*index), {}};
}

std::optional<InspectedEmbeddedPacks> inspectReplayEmbeddedPacks(std::filesystem::path const& replayFile) {
    auto skip = [](std::string_view reason) -> std::optional<InspectedEmbeddedPacks> {
        log::debug(game::activeContext(), "Replay embeds no resource packs: {}", reason);
        return std::nullopt;
    };
    auto result = readEmbeddedPackIndex(replayFile);
    switch (result.status) {
    case EmbeddedPackIndexStatus::Ok:
        return InspectedEmbeddedPacks{std::move(result.indexText), std::move(result.index)};
    case EmbeddedPackIndexStatus::NotFound:
        return skip("noIndex");
    case EmbeddedPackIndexStatus::Empty:
        return skip("emptyIndex");
    case EmbeddedPackIndexStatus::TooLarge:
        throw std::runtime_error(
            result.error.empty() ? "resource_packs/index.json exceeds the allowed limit" : result.error
        );
    case EmbeddedPackIndexStatus::Malformed:
        throw std::runtime_error("resource_packs/index.json is malformed");
    case EmbeddedPackIndexStatus::ReadError:
        throw std::runtime_error(
            result.error.empty() ? "resource_packs/index.json is unreadable"
                                 : "resource_packs/index.json is unreadable: " + result.error
        );
    }
    return std::nullopt;
}

std::optional<PreparedPackMount> materializeReplayPackMount(
    std::filesystem::path const&  replayFile,
    InspectedEmbeddedPacks const& inspected,
    std::filesystem::path const&  sharedTempDir
) {
    if (inspected.index.folders.empty()) {
        log::debug(game::activeContext(), "Replay embeds no resource packs: emptyIndex");
        return std::nullopt;
    }

    // The pack source factory keeps every directory source it created, so each mount gets a fresh path that has
    // never been discovered before. Mounts left behind by a crash are dropped here.
    static std::atomic<uint64_t> mountNonce{0};
    auto const                   nonce  = mountNonce.fetch_add(1, std::memory_order_relaxed) + 1;
    auto                         parent = sharedTempDir / "replay_packs";
    auto                         root   = parent
              / std::format(
                    "{:08x}",
                    static_cast<uint32_t>(
                        XXH3_64bits(inspected.indexText.data(), inspected.indexText.size())
                        ^ static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count())
                        ^ (nonce * 0x9E3779B97F4A7C15ull)
                    )
              );
    auto embedded   = root / "embedded";
    auto localCache = root / "local_cache";

    std::error_code ec;
    std::filesystem::remove_all(parent, ec);

    auto const cacheKey  = cacheKeyFor(inspected.indexText, replayFile);
    auto const cached    = cacheParent(sharedTempDir) / cacheKey;
    bool       fromCache = false;
    std::filesystem::create_directories(parent, ec);
    if (cacheEntryComplete(cached)) {
        std::error_code renameError;
        std::filesystem::rename(cached, root, renameError);
        fromCache = !renameError;
        if (renameError) {
            log::warn(
                game::activeContext(),
                "Unable to reuse the cached resource pack extraction: {}",
                renameError.message()
            );
            std::filesystem::remove_all(cached, ec);
        }
    }

    size_t files = inspected.index.files;
    if (!fromCache) {
        auto const                                   path     = toUtf8(replayFile);
        int                                          zipError = 0;
        std::unique_ptr<zip_t, decltype(&zip_close)> archive(zip_open(path.c_str(), ZIP_RDONLY, &zipError), &zip_close);
        if (!archive) {
            throw std::runtime_error(std::format("Unable to open the replay archive ({})", zipError));
        }
        std::filesystem::create_directories(embedded, ec);
        if (ec) throw std::runtime_error("Unable to create " + toUtf8(embedded) + ": " + ec.message());
        try {
            files = extractEmbeddedPacks(archive.get(), path, inspected.index, embedded);
        } catch (...) {
            std::filesystem::remove_all(root, ec);
            throw;
        }
    }

    // Release reads this to decide where the extraction is kept; the complete marker is only written then.
    std::filesystem::remove(root / std::string(CacheCompleteFile), ec);
    {
        std::ofstream keyOut(root / std::string(CacheKeyFile), std::ios::binary | std::ios::trunc);
        keyOut << cacheKey;
    }

    size_t mountedFolders = 0;
    for (auto const& folder : inspected.index.folders) {
        if (std::filesystem::is_regular_file(embedded / folder / "manifest.json", ec)) {
            ++mountedFolders;
        } else {
            std::filesystem::remove_all(embedded / folder, ec);
        }
    }
    if (mountedFolders == 0) {
        std::filesystem::remove_all(root, ec);
        log::debug(game::activeContext(), "Replay embeds no resource packs: noManifest");
        return std::nullopt;
    }

    return PreparedPackMount{
        std::move(root),
        std::move(embedded),
        std::move(localCache),
        inspected.index,
        files,
        fromCache,
        mountedFolders
    };
}

std::optional<PreparedPackMount>
prepareReplayPackMount(std::filesystem::path const& replayFile, std::filesystem::path const& sharedTempDir) {
    auto inspected = inspectReplayEmbeddedPacks(replayFile);
    if (!inspected) return std::nullopt;
    return materializeReplayPackMount(replayFile, *inspected, sharedTempDir);
}

void releaseReplayPackMount(std::filesystem::path const& mountDir, std::filesystem::path const& sharedTempDir) {
    std::error_code ec;

    // Keep the extraction for the next load of the same replay; anything unexpected falls back to deleting it.
    std::string key;
    {
        std::ifstream input(mountDir / std::string(CacheKeyFile), std::ios::binary);
        std::getline(input, key);
    }
    while (!key.empty() && (key.back() == '\r' || key.back() == '\n')) key.pop_back();

    bool cached = false;
    if (isFolderName(key) && std::filesystem::is_directory(mountDir / "embedded", ec)) {
        std::filesystem::remove_all(mountDir / "local_cache", ec);
        {
            std::ofstream completeOut(mountDir / std::string(CacheCompleteFile), std::ios::binary | std::ios::trunc);
            completeOut << CacheFormat;
        }
        auto const cacheRoot = cacheParent(sharedTempDir);
        auto const target    = cacheRoot / key;
        std::filesystem::create_directories(cacheRoot, ec);
        std::filesystem::remove_all(target, ec);
        std::error_code renameError;
        std::filesystem::rename(mountDir, target, renameError);
        cached = !renameError;
        if (cached) pruneCache(sharedTempDir, target);
    }
    if (!cached) {
        ec.clear();
        std::filesystem::remove_all(mountDir, ec);
        if (ec)
            log::warn(
                game::activeContext(),
                "Unable to remove mounted resource packs {}: {}",
                toUtf8(mountDir),
                ec.message()
            );
    }
}

} // namespace playback::core::io::packs
