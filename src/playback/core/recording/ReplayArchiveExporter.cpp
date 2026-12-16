#include "playback/core/recording/ReplayArchiveExporter.h"

#include "playback/core/format/ChunkCacheCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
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
#include <sstream>
#include <stdexcept>
#include <system_error>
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
};

std::string readStagedFile(fs::path const& root, std::string const& name, std::vector<StagedFile>& staged) {
    auto const path = root / name;
    if (!fs::is_regular_file(path)) throw std::runtime_error("Missing replay file: " + name);
    auto const size = fs::file_size(path);
    if (!size) throw std::runtime_error("Empty replay file: " + name);
    std::string   bytes(static_cast<size_t>(size), '\0');
    std::ifstream input(path, std::ios::binary);
    if (!input.read(bytes.data(), static_cast<std::streamsize>(size))) {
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

size_t stageCaches(fs::path const& root, std::vector<StagedFile>& staged) {
    auto const directory = root / "level_chunk_caches";
    if (!fs::exists(directory)) {
        if (!fs::exists(root / "level_chunk_cache")) return 0;
        return countCacheEntries(readStagedFile(root, "level_chunk_cache", staged), "level_chunk_cache");
    }

    std::map<size_t, std::string> shards;
    for (auto const& entry : fs::directory_iterator(directory)) {
        auto const file = core::util::pathToUtf8(entry.path().filename());
        if (!file.ends_with(".bin")) continue;
        size_t     index{};
        auto const end       = file.data() + file.size() - 4;
        auto const [ptr, ec] = std::from_chars(file.data(), end, index);
        if (ec != std::errc{} || ptr != end || file != std::to_string(index) + ".bin") {
            throw std::runtime_error("Unexpected cache shard name: " + file);
        }
        shards.emplace(index, "level_chunk_caches/" + file);
    }
    size_t total = 0;
    size_t next  = 0;
    for (auto const& [index, name] : shards) {
        if (index != next) throw std::runtime_error("Missing cache shard: " + std::to_string(next) + ".bin");
        total += countCacheEntries(readStagedFile(root, name, staged), name);
        ++next;
    }
    return total;
}

struct CacheReferenceSink final : format::IPlaybackActionSink {
    explicit CacheReferenceSink(size_t count) : total(count) {}

    void onLevelChunkCached(int32_t idx) override { check(idx); }
    void onSubChunkCached(int32_t idx) override { check(idx); }
    void onPersistentChunkCached(int32_t idx) override { check(idx); }

    void check(int32_t idx) {
        if (idx < 0 || static_cast<size_t>(idx) >= total) invalid = idx;
    }

    size_t                 total;
    std::optional<int32_t> invalid;
};

void validateChunk(std::string const& name, std::string_view bytes, size_t totalCacheEntries) {
    format::PlaybackChunkReader reader;
    CacheReferenceSink          sink(totalCacheEntries);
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

void verifyArchive(
    std::string const&             path,
    std::string const&             metadata,
    size_t                         chunks,
    std::vector<StagedFile> const& files
) {
    int       verifyErr{};
    ZipHandle zip(zip_open(path.c_str(), ZIP_RDONLY, &verifyErr), &zip_discard);
    if (!zip) throw std::runtime_error("Cannot reopen exported replay: " + std::to_string(verifyErr));

    std::unique_ptr<zip_file_t, decltype(&zip_fclose)> file(zip_fopen(zip.get(), "metadata.json", 0), &zip_fclose);
    if (!file) throw std::runtime_error("Missing archived metadata.json");
    std::string json(metadata.size(), '\0');
    size_t      offset = 0;
    while (offset < json.size()) {
        auto const n = zip_fread(file.get(), json.data() + offset, json.size() - offset);
        if (n <= 0) throw std::runtime_error("Cannot read archived metadata.json");
        offset += static_cast<size_t>(n);
    }
    char extra{};
    if (zip_fread(file.get(), &extra, 1) != 0 || zip_fclose(file.release()) != 0 || json != metadata
        || format::PlaybackMeta::fromJson(json).chunks.size() != chunks) {
        throw std::runtime_error("Invalid archived metadata.json");
    }
    for (auto const& [name, size] : files) {
        zip_stat_t stat{};
        zip_stat_init(&stat);
        if (zip_stat(zip.get(), name.c_str(), 0, &stat) != 0 || !(stat.valid & ZIP_STAT_SIZE) || !stat.size
            || stat.size != size) {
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
    bool removeOutput = false;
    auto fail         = [&](char const* message) {
        if (removeOutput) {
            std::error_code ignored;
            fs::remove(outputFile, ignored);
        }
        if (error) *error = message;
        ports::logError("Cannot export replay: {}", message);
        return false;
    };
    try {
        auto meta = tryReadMeta(recordDir / "metadata.json");
        if (!meta) meta = tryReadMeta(recordDir / "metadata.json.old");
        if (!meta) throw std::runtime_error("Missing or invalid metadata.json and metadata.json.old");
        if (meta->chunks.empty()) throw std::runtime_error("Replay metadata has no chunks");
        if (!name.empty()) meta->name = name;

        std::vector<StagedFile> staged;
        auto const              totalCacheEntries = stageCaches(recordDir, staged);
        for (auto const& [chunkName, _] : meta->chunks) {
            validateChunk(chunkName, readStagedFile(recordDir, chunkName, staged), totalCacheEntries);
        }

        auto const metadata   = meta->toJson();
        auto const outputPath = core::util::pathToUtf8(outputFile);
        // The verified archive must survive cleanup of the staging directory.
        auto const relative = fs::relative(fs::absolute(outputFile), fs::absolute(recordDir));
        if (!relative.empty() && *relative.begin() != "..") {
            return fail("Replay output must be outside the recording directory");
        }
        if (!outputFile.parent_path().empty()) fs::create_directories(outputFile.parent_path());
        int       zipError{};
        ZipHandle archive(zip_open(outputPath.c_str(), ZIP_CREATE | ZIP_TRUNCATE, &zipError), &zip_discard);
        if (!archive) throw std::runtime_error("Cannot create replay archive: " + std::to_string(zipError));
        removeOutput = true;

        LibzipArchiveEntryWriter    implementation(archive.get());
        ports::IArchiveEntryWriter& writer   = implementation;
        bool                        closeZip = writer.writeBuffer("metadata.json", asBytes(metadata));
        for (auto const& file : staged) {
            if (!closeZip) break;
            closeZip = writer.writeFile(file.name, recordDir / file.name);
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
        verifyArchive(outputPath, metadata, meta->chunks.size(), staged);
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
    std::ifstream metadata(file, std::ios::binary);
    if (!metadata.is_open()) {
        ports::logError("Metadata JSON doesn't exist!");
        return std::nullopt;
    }

    std::stringstream buffer;
    buffer << metadata.rdbuf();

    try {
        std::string const json = buffer.str();
        if (json.empty()) {
            ports::logError("Metadata JSON is empty");
            return std::nullopt;
        }
        return format::PlaybackMeta::fromJson(json);
    } catch (std::exception const& e) {
        ports::logError("Failed to read playback metadata: {}", e.what());
        return std::nullopt;
    }
}

} // namespace playback::core::recording
