#include "playback/core/recording/ReplayArchiveExporter.h"

#include "playback/core/format/ChunkCacheCodec.h"
#include "playback/core/format/PlaybackArchiveLimits.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/io/ReplayPackArchive.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/ports/PlatformHost.h"

#include <snappy.h>
// Streaming libzip is designated shared cross-platform archive infrastructure for multi-megabyte streaming I/O;
// ports::IZipArchive covers testable metadata and small single-entry operations.
#include <zip.h>

#include <charconv>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <stdexcept>
#include <system_error>
#include <unordered_set>
#include <vector>

namespace playback::core::recording {

namespace {

namespace fs = std::filesystem;
using ports::ArchiveCompression;
using ZipHandle = std::unique_ptr<zip_t, decltype(&zip_discard)>;

std::span<uint8_t const> asBytes(std::string_view text) {
    return {reinterpret_cast<uint8_t const*>(text.data()), text.size()};
}

class LibzipArchiveEntryWriter final : public ports::IArchiveEntryWriter {
public:
    explicit LibzipArchiveEntryWriter(zip_t* zip) : mZip(zip) {}

    bool
    writeBuffer(std::string_view entryName, std::span<uint8_t const> data, ArchiveCompression compression) override {
        std::string const name(entryName);
        auto*             copy = std::malloc(data.empty() ? 1u : data.size());
        if (!copy) return fail(name);
        if (!data.empty()) std::memcpy(copy, data.data(), data.size());
        auto* source = zip_source_buffer(mZip, copy, data.size(), 1);
        if (!source) std::free(copy);
        return add(name, source, compression);
    }

    bool writeFile(std::string_view entryName, fs::path const& file, ArchiveCompression compression) override {
        std::string const name(entryName);
        auto const        path = core::util::pathToUtf8(file);
        auto const        size = fs::file_size(file);
        return add(name, zip_source_file(mZip, path.c_str(), 0, static_cast<zip_int64_t>(size)), compression);
    }

    [[nodiscard]] bool good() const noexcept { return mGood; }

private:
    bool fail(std::string const& name) {
        mGood = false;
        ports::logError("Unable to archive {}: {}", name, zip_strerror(mZip));
        return false;
    }

    bool add(std::string const& name, zip_source_t* source, ArchiveCompression compression) {
        if (!source) return fail(name);
        auto const index = zip_file_add(mZip, name.c_str(), source, ZIP_FL_OVERWRITE | ZIP_FL_ENC_UTF_8);
        if (index < 0) {
            zip_source_free(source);
            return fail(name);
        }
        bool const store = compression == ArchiveCompression::Store;
        if (zip_set_file_compression(
                mZip,
                static_cast<zip_uint64_t>(index),
                store ? ZIP_CM_STORE : ZIP_CM_DEFLATE,
                store ? 0 : 1
            )
            != 0) {
            return fail(name);
        }
        return true;
    }

    zip_t* mZip;
    bool   mGood{true};
};

struct StagedFile {
    std::string name;
    uintmax_t   size;

    [[nodiscard]] std::string archiveName() const {
        if (name == "level_chunk_cache" || name == "sub_chunk_cache") return name + "s/0.bin";
        return name;
    }
};

std::string readStagedFile(fs::path const& root, std::string const& name, std::vector<StagedFile>& staged) {
    auto const path = root / name;
    if (!fs::is_regular_file(path)) throw std::runtime_error("Missing replay file: " + name);
    auto const size = fs::file_size(path);
    if (!size || size > format::kMaxArchiveChunkOrCacheBytes) {
        throw std::runtime_error("Empty or oversized replay file: " + name);
    }
    std::string   bytes(static_cast<size_t>(size), '\0');
    std::ifstream input(path, std::ios::binary);
    if (!input.read(bytes.data(), static_cast<std::streamsize>(size))
        || input.peek() != std::char_traits<char>::eof()) {
        throw std::runtime_error("Cannot read replay file: " + name);
    }
    staged.push_back({name, size});
    return bytes;
}

// Count in place: decoding into a vector of payloads would duplicate the entire uncompressed shard.
size_t countCacheEntries(std::string const& compressed, std::string const& name) {
    size_t      size{};
    std::string raw;
    if (!snappy::GetUncompressedLength(compressed.data(), compressed.size(), &size)
        || size > format::kMaxCacheShardRawBytes || !snappy::Uncompress(compressed.data(), compressed.size(), &raw)
        || raw.size() != size) {
        throw std::runtime_error("Invalid or oversized chunk cache: " + name);
    }
    size_t count = 0;
    auto   bytes = asBytes(raw);
    while (!bytes.empty()) {
        if (bytes.size() < 4) throw std::runtime_error("Truncated cache length: " + name);
        uint32_t const len =
            uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8) | (uint32_t(bytes[2]) << 16) | (uint32_t(bytes[3]) << 24);
        bytes = bytes.subspan(4);
        if (len > bytes.size()) throw std::runtime_error("Truncated cache payload: " + name);
        bytes = bytes.subspan(len);
        ++count;
    }
    return count;
}

// Indices are global within each cache family. Recovery tracks shards by their exclusive upper bound.
struct CacheCoverage {
    size_t                 total{};
    std::map<size_t, bool> shards;
    bool                   present{};
};

CacheCoverage
stageCaches(fs::path const& root, std::vector<StagedFile>& staged, std::string const& legacyName, bool recovering) {
    CacheCoverage coverage;
    auto const    stage = [&](std::string const& name) {
        auto const count  = countCacheEntries(readStagedFile(root, name, staged), name);
        coverage.total   += count;
        if (recovering) {
            if (!count) throw std::runtime_error("Empty cache shard during backup recovery: " + name);
            coverage.shards.emplace(coverage.total, false);
        }
    };
    auto const directory = root / (legacyName + "s");
    bool const legacy    = fs::exists(root / legacyName);
    coverage.present     = legacy;
    if (legacy) stage(legacyName);
    if (!fs::exists(directory)) return coverage;
    coverage.present = true;

    std::map<size_t, std::string> shards;
    for (auto const& entry : fs::directory_iterator(directory)) {
        auto const file = core::util::pathToUtf8(entry.path().filename());
        if (!file.ends_with(".bin")) continue;
        if (legacy) throw std::runtime_error("Ambiguous replay cache: both legacy and numbered shards are present");
        size_t     index{};
        auto const end       = file.data() + file.size() - 4;
        auto const [ptr, ec] = std::from_chars(file.data(), end, index);
        if (ec != std::errc{} || ptr != end || file != std::to_string(index) + ".bin") {
            throw std::runtime_error("Unexpected cache shard name: " + file);
        }
        shards.emplace(index, legacyName + "s/" + file);
    }
    size_t next = 0;
    for (auto const& [index, name] : shards) {
        if (index != next) throw std::runtime_error("Missing cache shard: " + std::to_string(next) + ".bin");
        stage(name);
        ++next;
    }
    return coverage;
}

struct CacheReferenceSink final : format::IPlaybackActionSink {
    CacheReferenceSink(CacheCoverage& levelCache, CacheCoverage& subCache)
    : level(levelCache),
      sub(subCache.present ? subCache : levelCache) {}

    void onLevelChunkCached(int32_t idx) override { check(level, idx); }
    void onSubChunkCached(int32_t idx) override { check(sub, idx); }
    void onPersistentChunkCached(int32_t idx) override { check(level, idx); }

    void check(CacheCoverage& cache, int32_t idx) {
        if (idx < 0 || static_cast<size_t>(idx) >= cache.total) {
            invalid = idx;
        } else if (!cache.shards.empty()) {
            cache.shards.upper_bound(static_cast<size_t>(idx))->second = true;
        }
    }

    CacheCoverage&         level;
    CacheCoverage&         sub;
    std::optional<int32_t> invalid;
};

void validateChunk(std::string const& name, std::string_view bytes, CacheCoverage& level, CacheCoverage& sub) {
    format::PlaybackChunkReader reader;
    CacheReferenceSink          sink(level, sub);
    std::string                 chunkErr;
    if (!reader.open(bytes, &chunkErr) || (reader.snapshotSize() > 0 && !reader.readSnapshot(sink, &chunkErr))) {
        throw std::runtime_error("Invalid replay chunk " + name + ": " + chunkErr);
    }
    bool reachedEnd = false;
    while (!reachedEnd) {
        if (!reader.readNextAction(sink, reachedEnd, &chunkErr)) {
            throw std::runtime_error("Invalid replay chunk " + name + ": " + chunkErr);
        }
    }
    if (sink.invalid)
        throw std::runtime_error(name + " references missing cache index " + std::to_string(*sink.invalid));
}

void checkCacheCoverage(CacheCoverage const& coverage) {
    for (auto const& [end, referenced] : coverage.shards) {
        if (!referenced) throw std::runtime_error("Backup metadata leaves a staged cache shard unreferenced");
    }
}

void checkStagingCoverage(fs::path const& root, std::vector<StagedFile> const& staged) {
    std::unordered_set<std::string> included;
    for (auto const& file : staged) {
        if (fs::file_size(root / file.name) != file.size) {
            throw std::runtime_error("Staged replay file changed during export: " + file.name);
        }
        included.insert(file.name);
    }
    auto const check = [&](std::string const& name) {
        if (!included.contains(name)) throw std::runtime_error("Metadata omits staged replay file: " + name);
    };
    for (auto const& entry : fs::directory_iterator(root)) {
        auto const name = core::util::pathToUtf8(entry.path().filename());
        if (name == "level_chunk_caches" || name == "sub_chunk_caches") {
            for (auto const& shard : fs::directory_iterator(entry.path())) {
                check(name + "/" + core::util::pathToUtf8(shard.path().filename()));
            }
        } else if (name == "level_chunk_cache" || name == "sub_chunk_cache" || name.starts_with("chunk_")
                   || name.ends_with(".bin")) {
            check(name);
        }
    }
}

void checkTimeline(format::PlaybackMeta const& meta) {
    std::int64_t duration = 0;
    for (auto const& [name, chunk] : meta.chunks) {
        if (!format::tryAddCheckedDurationMs(duration, chunk.duration)) {
            throw std::runtime_error("Invalid replay timeline duration at " + name);
        }
    }
}

std::string readArchivedJson(zip_t* zip, std::string const& name, size_t size) {
    std::unique_ptr<zip_file_t, decltype(&zip_fclose)> file(zip_fopen(zip, name.c_str(), 0), &zip_fclose);
    if (!file) throw std::runtime_error("Missing archived " + name);
    std::string json(size, '\0');
    size_t      offset = 0;
    while (offset < json.size()) {
        auto const n = zip_fread(file.get(), json.data() + offset, json.size() - offset);
        if (n <= 0) throw std::runtime_error("Cannot read archived " + name);
        offset += static_cast<size_t>(n);
    }
    char extra{};
    if (zip_fread(file.get(), &extra, 1) != 0 || zip_fclose(file.release()) != 0) {
        throw std::runtime_error("Invalid archived " + name);
    }
    return json;
}

void verifyPackCoverage(zip_t* zip, fs::path const& recordDir) {
    constexpr char indexName[] = "resource_packs/index.json";
    auto const     staged      = recordDir / indexName;
    bool const     hasIndex    = fs::exists(staged);
    std::unordered_set<std::string> stagedPacks;
    if (fs::exists(staged.parent_path())) {
        for (auto const& entry : fs::directory_iterator(staged.parent_path())) {
            auto folder = core::util::pathToUtf8(entry.path().filename());
            if (!entry.is_directory()) {
                auto const extension = io::packs::lowercase(core::util::pathToUtf8(entry.path().extension()));
                if (extension != ".zip" && extension != ".mcpack") continue;
                folder = core::util::pathToUtf8(entry.path().stem());
            }
            if (!hasIndex) throw std::runtime_error("Missing resource pack index for staged pack: " + folder);
            if (!stagedPacks.insert(folder).second) throw std::runtime_error("Ambiguous staged pack: " + folder);
        }
    }
    if (!hasIndex && zip_name_locate(zip, indexName, 0) < 0) return;

    zip_stat_t stat{};
    zip_stat_init(&stat);
    if (zip_stat(zip, indexName, 0, &stat) != 0 || !(stat.valid & ZIP_STAT_SIZE) || stat.size > 4ULL * 1024 * 1024) {
        throw std::runtime_error("Missing or invalid archived resource pack index");
    }
    auto const json = readArchivedJson(zip, indexName, static_cast<size_t>(stat.size));
    if (hasIndex) {
        std::ifstream input(staged, std::ios::binary);
        std::string   expected(json.size(), '\0');
        if (!input.read(expected.data(), static_cast<std::streamsize>(expected.size())) || expected != json
            || input.peek() != std::char_traits<char>::eof()) {
            throw std::runtime_error("Archived resource pack index differs from staging");
        }
    }
    auto index = io::packs::parseEmbeddedPackIndex(json);
    if (!index) throw std::runtime_error("Malformed archived resource pack index");
    for (auto const& folder : stagedPacks) {
        if (!index->folders.contains(folder)) throw std::runtime_error("Unindexed staged resource pack: " + folder);
    }
    for (auto const& folder : index->folders) {
        auto const manifest = "resource_packs/" + folder + "/manifest.json";
        if (zip_name_locate(zip, manifest.c_str(), 0) < 0) {
            throw std::runtime_error("Missing archived resource pack manifest: " + folder);
        }
    }
}

void verifyArchive(
    std::string const&             path,
    std::string const&             metadata,
    size_t                         chunks,
    std::vector<StagedFile> const& files,
    fs::path const&                recordDir
) {
    int       verifyErr{};
    ZipHandle zip(zip_open(path.c_str(), ZIP_RDONLY, &verifyErr), &zip_discard);
    if (!zip) throw std::runtime_error("Cannot reopen exported replay: " + std::to_string(verifyErr));
    auto const json = readArchivedJson(zip.get(), "metadata.json", metadata.size());
    if (json != metadata) throw std::runtime_error("Invalid archived metadata.json");
    auto const parsed = format::PlaybackMeta::fromJson(json);
    if (parsed.chunks.size() != chunks) throw std::runtime_error("Invalid archived chunk count");
    checkTimeline(parsed);
    verifyPackCoverage(zip.get(), recordDir);
    for (auto const& file : files) {
        auto const name = file.archiveName();
        zip_stat_t stat{};
        zip_stat_init(&stat);
        if (zip_stat(zip.get(), name.c_str(), 0, &stat) != 0 || !(stat.valid & ZIP_STAT_SIZE) || !stat.size
            || stat.size > format::kMaxArchiveChunkOrCacheBytes || stat.size != file.size) {
            throw std::runtime_error("Missing or incorrectly sized archive entry: " + name);
        }
    }
}

} // namespace

bool ReplayArchiveExporter::exportReplay(
    std::filesystem::path const&      recordDir,
    std::filesystem::path const&      outputFile,
    std::string_view                  name,
    ReplayResourcePackWriterFn const& writeResourcePacks,
    std::string*                      error
) {
    if (error) error->clear();
    fs::path temporary;
    bool     ownsTemporary = false;
    auto     fail          = [&](char const* message) {
        if (ownsTemporary) {
            std::error_code ignored;
            fs::remove(temporary, ignored);
        }
        if (error) *error = message;
        ports::logError("Cannot export replay: {}", message);
        return false;
    };
    try {
        auto       meta       = tryReadMeta(recordDir / "metadata.json");
        bool const recovering = !meta || meta->chunks.empty();
        if (recovering) meta = tryReadMeta(recordDir / "metadata.json.old");
        if (!meta) throw std::runtime_error("Missing or invalid metadata.json and metadata.json.old");
        if (meta->chunks.empty()) throw std::runtime_error("Replay metadata has no chunks");
        if (name.size() > format::kMaxArchiveMetaBytes) throw std::runtime_error("Replay name exceeds metadata limit");
        if (!name.empty()) meta->name = name;
        auto const metadata = meta->toJson();
        if (metadata.empty() || metadata.size() > format::kMaxArchiveMetaBytes) {
            throw std::runtime_error("Invalid exported replay metadata size");
        }

        std::vector<StagedFile> staged;
        auto                    level = stageCaches(recordDir, staged, "level_chunk_cache", recovering);
        auto                    sub   = stageCaches(recordDir, staged, "sub_chunk_cache", recovering);
        for (auto const& [chunkName, _] : meta->chunks) {
            validateChunk(chunkName, readStagedFile(recordDir, chunkName, staged), level, sub);
        }
        if (recovering) {
            checkCacheCoverage(level);
            checkCacheCoverage(sub);
            checkStagingCoverage(recordDir, staged);
        }

        // The verified archive must survive cleanup of the staging directory.
        auto const parent   = fs::absolute(outputFile).parent_path();
        auto const relative = fs::relative(parent, fs::absolute(recordDir));
        if ((!relative.empty() && *relative.begin() != "..") || outputFile.filename().empty()) {
            return fail("Replay output must be outside the recording directory");
        }
        fs::create_directories(parent);
        temporary             = parent / (".playback-" + std::to_string(std::random_device{}()) + ".tmp");
        auto const outputPath = core::util::pathToUtf8(temporary);
        int        zipError{};
        ZipHandle  archive(zip_open(outputPath.c_str(), ZIP_CREATE | ZIP_EXCL, &zipError), &zip_discard);
        if (!archive) throw std::runtime_error("Cannot create replay archive: " + std::to_string(zipError));
        ownsTemporary = true;

        LibzipArchiveEntryWriter    implementation(archive.get());
        ports::IArchiveEntryWriter& writer   = implementation;
        bool                        closeZip = writer.writeBuffer("metadata.json", asBytes(metadata));
        for (auto const& file : staged) {
            if (!closeZip) break;
            closeZip = writer.writeFile(file.archiveName(), recordDir / file.name);
        }
        auto const sounds = recordDir / "sounds";
        if (closeZip && fs::exists(sounds)) {
            for (auto const& entry : fs::directory_iterator(sounds)) {
                if (!entry.is_regular_file()) continue;
                closeZip = writer.writeFile("sounds/" + core::util::pathToUtf8(entry.path().filename()), entry.path());
                if (!closeZip) break;
            }
        }
        auto const icon = recordDir / "icon.png";
        if (closeZip && fs::exists(icon)) closeZip = writer.writeFile("icon.png", icon);
        if (closeZip && writeResourcePacks) {
            auto const stats = writeResourcePacks(writer, recordDir);
            closeZip         = implementation.good();
            if (stats.packs > 0) {
                ports::logDebug(
                    "Added {} resource packs ({} files, {} bytes) to the replay",
                    stats.packs,
                    stats.entries,
                    stats.bytes
                );
            }
        }
        if (!closeZip) throw std::runtime_error("Cannot write replay archive entries");
        if (zip_close(archive.get()) < 0) throw std::runtime_error(zip_strerror(archive.get()));
        (void)archive.release();
        verifyArchive(outputPath, metadata, meta->chunks.size(), staged, recordDir);
        // A failed metadata publication can also leave a readable but stale primary.
        checkStagingCoverage(recordDir, staged);
        // The caller reports this exact path on success. If an import won the race, keep
        // staging for a retry with a fresh name rather than claiming the imported archive.
        std::error_code publishError;
        if (!ports::publishFileNoReplace(temporary, outputFile, publishError)) {
            if (publishError == std::errc::file_exists) return fail("Replay destination already exists");
            throw fs::filesystem_error("Cannot publish replay archive", temporary, outputFile, publishError);
        }
        ownsTemporary = false;
    } catch (std::exception const& e) {
        return fail(e.what());
    } catch (...) {
        return fail("Unknown replay export failure");
    }

    std::error_code ec;
    fs::remove_all(recordDir, ec);
    if (ec) ports::logError("Exception deleting record folder: {}", ec.message());
    return true;
}

std::optional<format::PlaybackMeta> ReplayArchiveExporter::tryReadMeta(std::filesystem::path const& file) {
    try {
        auto const size = fs::file_size(file);
        if (!size || size > format::kMaxArchiveMetaBytes) {
            throw std::runtime_error("Empty or oversized replay metadata");
        }
        std::string   json(static_cast<size_t>(size), '\0');
        std::ifstream metadata(file, std::ios::binary);
        if (!metadata.read(json.data(), static_cast<std::streamsize>(size))
            || metadata.peek() != std::char_traits<char>::eof()) {
            throw std::runtime_error("Cannot read replay metadata");
        }
        auto meta = format::PlaybackMeta::fromJson(json);
        checkTimeline(meta);
        return meta;
    } catch (std::exception const& e) {
        ports::logError("Failed to read playback metadata: {}", e.what());
        return std::nullopt;
    }
}

} // namespace playback::core::recording
