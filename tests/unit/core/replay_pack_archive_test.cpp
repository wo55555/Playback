#include "playback/core/io/ReplayPackArchive.h"
#include "playback/ports/IArchiveEntryWriter.h"

#include "testing/test_framework.h"

#include "zip.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

namespace packs = playback::core::io::packs;

class ScopedTempDir {
public:
    explicit ScopedTempDir(std::string_view tag) {
        static std::atomic<uint64_t> counter{0};
        auto const                   seq   = counter.fetch_add(1, std::memory_order_relaxed) + 1;
        auto const                   ticks = std::chrono::steady_clock::now().time_since_epoch().count();
        mPath                              = std::filesystem::temp_directory_path()
              / std::format("pb_replay_pack_archive_test_{}_{}_{}", tag, ticks, seq);
        std::error_code ec;
        std::filesystem::remove_all(mPath, ec);
        std::filesystem::create_directories(mPath, ec);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(mPath, ec);
    }

    ScopedTempDir(ScopedTempDir const&)            = delete;
    ScopedTempDir& operator=(ScopedTempDir const&) = delete;

    [[nodiscard]] std::filesystem::path const& path() const noexcept { return mPath; }

private:
    std::filesystem::path mPath;
};

void writeBytes(std::filesystem::path const& filePath, std::string_view content) {
    std::error_code ec;
    std::filesystem::create_directories(filePath.parent_path(), ec);
    std::ofstream out(filePath, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    ASSERT_TRUE(out.good());
}

[[nodiscard]] std::string readBytes(std::filesystem::path const& filePath) {
    std::ifstream in(filePath, std::ios::binary);
    if (!in.is_open()) return {};
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

[[nodiscard]] bool isLowercaseHex12(std::string_view text) {
    if (text.size() != 12) return false;
    return std::all_of(text.begin(), text.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

class ZipArchiveEntryWriter final : public playback::ports::IArchiveEntryWriter {
public:
    explicit ZipArchiveEntryWriter(zip_t* archive) : mArchive(archive) {}

    [[nodiscard]] bool writeBuffer(
        std::string_view                    entryName,
        std::span<uint8_t const>            data,
        playback::ports::ArchiveCompression compression = playback::ports::ArchiveCompression::DeflateFast
    ) override {
        auto* copy = static_cast<char*>(std::malloc(data.empty() ? 1u : data.size()));
        if (copy == nullptr) return false;
        if (!data.empty()) std::memcpy(copy, data.data(), data.size());
        auto* source = zip_source_buffer(mArchive, copy, data.size(), 1);
        if (source == nullptr) {
            std::free(copy);
            return false;
        }
        auto const index =
            zip_file_add(mArchive, std::string(entryName).c_str(), source, ZIP_FL_OVERWRITE | ZIP_FL_ENC_UTF_8);
        if (index < 0) {
            zip_source_free(source);
            return false;
        }
        bool const store = compression == playback::ports::ArchiveCompression::Store;
        return zip_set_file_compression(
                   mArchive,
                   static_cast<zip_uint64_t>(index),
                   store ? ZIP_CM_STORE : ZIP_CM_DEFLATE,
                   store ? 0 : 1
               )
            == 0;
    }

    [[nodiscard]] bool writeFile(
        std::string_view                    entryName,
        std::filesystem::path const&        file,
        playback::ports::ArchiveCompression compression = playback::ports::ArchiveCompression::DeflateFast
    ) override {
        std::ifstream in(file, std::ios::binary);
        if (!in.is_open()) return false;
        std::vector<char> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        if (!in.good() && !in.eof()) return false;
        return writeBuffer(
            entryName,
            std::span<uint8_t const>(reinterpret_cast<uint8_t const*>(bytes.data()), bytes.size()),
            compression
        );
    }

private:
    zip_t* mArchive;
};

void addZipEntry(zip_t* archive, std::string const& name, std::string const& content) {
    auto* source = zip_source_buffer(archive, content.data(), content.size(), 0);
    ASSERT_NE(source, nullptr);
    auto const index = zip_file_add(archive, name.c_str(), source, ZIP_FL_OVERWRITE | ZIP_FL_ENC_UTF_8);
    if (index < 0) {
        zip_source_free(source);
    }
    ASSERT_GE(index, 0);
}

TEST(ReplayPackArchiveTest, PackKeyAndFolderNormalization) {
    EXPECT_EQ(
        packs::packKey("A1B2C3D4-E5F6-7890-ABCD-EF1234567890", "1.2.3-Beta"),
        "a1b2c3d4-e5f6-7890-abcd-ef1234567890_1.2.3-Beta"
    );

    auto const keyA    = packs::packKey("11111111-2222-3333-4444-555555555555", "1.0.0");
    auto const keyB    = packs::packKey("11111111-2222-3333-4444-555555555555", "1.0.1");
    auto const folderA = packs::folderFor(keyA);
    auto const folderB = packs::folderFor(keyB);

    EXPECT_TRUE(isLowercaseHex12(folderA));
    EXPECT_TRUE(isLowercaseHex12(folderB));
    EXPECT_EQ(folderA, packs::folderFor(keyA));
    EXPECT_NE(folderA, folderB);

    // Reject empty, dot segments, trailing dot/space.
    EXPECT_FALSE(packs::isSafeComponent(""));
    EXPECT_FALSE(packs::isSafeComponent("."));
    EXPECT_FALSE(packs::isSafeComponent(".."));
    EXPECT_FALSE(packs::isSafeComponent("pack."));
    EXPECT_FALSE(packs::isSafeComponent("pack "));

    // Reject control and illegal path characters.
    EXPECT_FALSE(
        packs::isSafeComponent(
            std::string(
                "a\x01"
                "b"
            )
        )
    );
    EXPECT_FALSE(
        packs::isSafeComponent(
            std::string(
                "a\x1f"
                "b"
            )
        )
    );
    EXPECT_FALSE(packs::isSafeComponent("a<b"));
    EXPECT_FALSE(packs::isSafeComponent("a>b"));
    EXPECT_FALSE(packs::isSafeComponent("a:b"));
    EXPECT_FALSE(packs::isSafeComponent("a\"b"));
    EXPECT_FALSE(packs::isSafeComponent("a\\b"));
    EXPECT_FALSE(packs::isSafeComponent("a|b"));
    EXPECT_FALSE(packs::isSafeComponent("a?b"));
    EXPECT_FALSE(packs::isSafeComponent("a*b"));

    // Reject Windows reserved device names (case-insensitive, with or without extension).
    EXPECT_FALSE(packs::isSafeComponent("CON"));
    EXPECT_FALSE(packs::isSafeComponent("con"));
    EXPECT_FALSE(packs::isSafeComponent("PRN"));
    EXPECT_FALSE(packs::isSafeComponent("AUX"));
    EXPECT_FALSE(packs::isSafeComponent("nul.txt"));
    EXPECT_FALSE(packs::isSafeComponent("COM1"));
    EXPECT_FALSE(packs::isSafeComponent("LPT9"));

    EXPECT_TRUE(packs::isSafeComponent("manifest.json"));
    EXPECT_TRUE(packs::isSafeComponent("my pack_1"));

    // isFolderName allows only safe [A-Za-z0-9._-] names.
    EXPECT_TRUE(packs::isFolderName(folderA));
    EXPECT_TRUE(packs::isFolderName("pack-01_v2.0"));
    EXPECT_FALSE(packs::isFolderName("my pack"));
    EXPECT_FALSE(packs::isFolderName("a/b"));
    EXPECT_FALSE(packs::isFolderName("CON"));
    EXPECT_FALSE(packs::isFolderName(".."));

    // splitSafePath rejects unsafe or malformed relative paths and accepts clean ones.
    EXPECT_FALSE(packs::splitSafePath("").has_value());
    EXPECT_FALSE(packs::splitSafePath("/leading").has_value());
    EXPECT_FALSE(packs::splitSafePath("trailing/").has_value());
    EXPECT_FALSE(packs::splitSafePath("a//b").has_value());
    EXPECT_FALSE(packs::splitSafePath("a/../b").has_value());
    EXPECT_FALSE(packs::splitSafePath("a/./b").has_value());
    EXPECT_FALSE(packs::splitSafePath("a/CON/b").has_value());
    EXPECT_FALSE(packs::splitSafePath("a/nul.txt").has_value());
    EXPECT_FALSE(packs::splitSafePath("a/bad:char/b").has_value());
    EXPECT_FALSE(packs::splitSafePath("a/bad\\slash").has_value());
    EXPECT_FALSE(packs::splitSafePath("a/bad*glob").has_value());

    auto const parts = packs::splitSafePath("textures/blocks/stone.png");
    ASSERT_TRUE(parts.has_value());
    ASSERT_EQ(parts->size(), 3u);
    EXPECT_EQ((*parts)[0], "textures");
    EXPECT_EQ((*parts)[1], "blocks");
    EXPECT_EQ((*parts)[2], "stone.png");
}

TEST(ReplayPackArchiveTest, ManifestKeyParsesArrayAndStringVersions) {
    ScopedTempDir temp("manifest_key");

    auto const arrayPackDir = temp.path() / "array_pack";
    writeBytes(
        arrayPackDir / "manifest.json",
        R"({"format_version":2,"header":{"uuid":"AABBCCDD-1122-3344-5566-778899AABBCC","version":[1,2,3]}})"
    );
    auto const arrayKey = packs::manifestKey(arrayPackDir);
    ASSERT_TRUE(arrayKey.has_value());
    EXPECT_EQ(*arrayKey, "aabbccdd-1122-3344-5566-778899aabbcc_1.2.3");

    auto const stringPackDir = temp.path() / "string_pack";
    writeBytes(
        stringPackDir / "manifest.json",
        R"({"format_version":2,"header":{"uuid":"11223344-AaBb-CcDd-EeFf-001122334455","version":"2.0.1"}})"
    );
    auto const stringKey = packs::manifestKey(stringPackDir);
    ASSERT_TRUE(stringKey.has_value());
    EXPECT_EQ(*stringKey, "11223344-aabb-ccdd-eeff-001122334455_2.0.1");

    // Missing manifest.json.
    auto const missingDir = temp.path() / "missing_pack";
    std::filesystem::create_directories(missingDir);
    EXPECT_FALSE(packs::manifestKey(missingDir).has_value());

    // Malformed JSON.
    auto const malformedDir = temp.path() / "malformed_pack";
    writeBytes(malformedDir / "manifest.json", "{not valid json");
    EXPECT_FALSE(packs::manifestKey(malformedDir).has_value());

    // Invalid version shape.
    auto const badVersionDir = temp.path() / "bad_version_pack";
    writeBytes(
        badVersionDir / "manifest.json",
        R"({"format_version":2,"header":{"uuid":"11223344-5566-7788-99aa-bbccddeeff00","version":[1,2]}})"
    );
    EXPECT_FALSE(packs::manifestKey(badVersionDir).has_value());
}

constexpr std::string_view kSinglePackIndex =
    R"({"formatVersion":1,"packs":[{"uuid":"11111111-1111-1111-1111-111111111111","version":"1.0.0","folder":"abcdef012345"}]})";

TEST(ReplayPackArchiveTest, ParsesIndexedFolderAndRejectsMalformedIndex) {
    auto const index = packs::parseEmbeddedPackIndex(kSinglePackIndex);
    ASSERT_TRUE(index.has_value());
    EXPECT_EQ(index->folders.size(), 1u);
    EXPECT_TRUE(index->folders.contains("abcdef012345"));
    EXPECT_FALSE(packs::parseEmbeddedPackIndex(R"({"packs":[)").has_value());
    EXPECT_FALSE(packs::parseEmbeddedPackIndex(R"({"packs":{}})").has_value());
}

TEST(ReplayPackArchiveTest, ExportThrowsForMissingOrUnreadableIndexedZip) {
    ScopedTempDir temp("broken_pack");
    auto const    root = temp.path() / "resource_packs";
    writeBytes(root / "index.json", kSinglePackIndex);
    auto* archive = zip_open(packs::toUtf8(temp.path() / "out.zip").c_str(), ZIP_CREATE, nullptr);
    ASSERT_NE(archive, nullptr);
    ZipArchiveEntryWriter writer(archive);
    EXPECT_THROW((void)packs::writeReplayResourcePacks(writer, temp.path()), std::runtime_error);
    writeBytes(root / "abcdef012345.zip", "not a zip");
    EXPECT_THROW((void)packs::writeReplayResourcePacks(writer, temp.path()), std::runtime_error);
    zip_discard(archive);
}

TEST(ReplayPackArchiveTest, ExportRejectsIndexedZipWithoutManifest) {
    ScopedTempDir temp("missing_manifest");
    auto const    root = temp.path() / "resource_packs";
    writeBytes(root / "index.json", kSinglePackIndex);
    auto* pack = zip_open(packs::toUtf8(root / "abcdef012345.zip").c_str(), ZIP_CREATE, nullptr);
    ASSERT_NE(pack, nullptr);
    std::string const payload = "texture";
    addZipEntry(pack, "textures/example.png", payload);
    ASSERT_EQ(zip_close(pack), 0);

    auto* archive = zip_open(packs::toUtf8(temp.path() / "out.zip").c_str(), ZIP_CREATE, nullptr);
    ASSERT_NE(archive, nullptr);
    ZipArchiveEntryWriter writer(archive);
    EXPECT_THROW((void)packs::writeReplayResourcePacks(writer, temp.path()), std::runtime_error);
    zip_discard(archive);
}

TEST(ReplayPackArchiveTest, EmbedCompleteWriteMountAndCacheRoundTrip) {
    ScopedTempDir temp("round_trip");

    auto const loadedPackDir = temp.path() / "loaded_pack";
    auto const cacheRoot     = temp.path() / "cache_root";
    auto const cachedPackDir = cacheRoot / "cached_pack";
    auto const recordDir     = temp.path() / "record";
    auto const mountTempDir  = temp.path() / "mount_tmp";
    auto const replayFile    = temp.path() / "sample.mcpr";

    std::string const uuid1     = "11111111-2222-3333-4444-555555555555";
    std::string const version1  = "1.0.0";
    std::string const folder1   = packs::folderFor(packs::packKey(uuid1, version1));
    std::string const manifest1 = R"({"format_version":2,"header":{"uuid":")" + uuid1 + R"(","version":[1,0,0]}})";
    std::string const texture1  = std::string("\x89PNG\r\n\x1a\nfake-sword-texture-bytes", 32);
    writeBytes(loadedPackDir / "manifest.json", manifest1);
    writeBytes(loadedPackDir / "textures" / "items" / "sword.png", texture1);

    std::string const uuid2     = "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE";
    std::string const version2  = "2.1.0";
    std::string const folder2   = packs::folderFor(packs::packKey(uuid2, version2));
    std::string const manifest2 = R"({"format_version":2,"header":{"uuid":")" + uuid2 + R"(","version":"2.1.0"}})";
    std::string const texture2  = std::string("\x89PNG\r\n\x1a\nfake-grass-texture-bytes", 32);
    writeBytes(cachedPackDir / "manifest.json", manifest2);
    writeBytes(cachedPackDir / "textures" / "blocks" / "grass.png", texture2);

    packs::ServerPackSnapshot snapshot;
    snapshot.announced.push_back(packs::ServerPackSource{uuid1, version1, folder1, loadedPackDir, 0});
    snapshot.announced.push_back(packs::ServerPackSource{uuid2, version2, folder2, {}, 1});
    snapshot.cacheDirectories.push_back(cacheRoot);

    auto const firstEmbed = packs::embedServerPacks(recordDir, snapshot);
    EXPECT_EQ(firstEmbed.zipped, 1u);
    EXPECT_EQ(firstEmbed.present, 0u);
    EXPECT_EQ(firstEmbed.failed, 0u);

    auto const secondEmbed = packs::embedServerPacks(recordDir, snapshot);
    EXPECT_EQ(secondEmbed.present, 1u);
    EXPECT_EQ(secondEmbed.zipped, 0u);
    EXPECT_EQ(secondEmbed.failed, 0u);

    EXPECT_EQ(packs::completeServerPacks(recordDir), 0u);
    EXPECT_TRUE(std::filesystem::is_regular_file(recordDir / "resource_packs" / (folder1 + ".zip")));
    EXPECT_TRUE(std::filesystem::is_regular_file(recordDir / "resource_packs" / (folder2 + ".zip")));

    int   zipError = 0;
    auto* archive  = zip_open(packs::toUtf8(replayFile).c_str(), ZIP_CREATE | ZIP_TRUNCATE, &zipError);
    ASSERT_NE(archive, nullptr);
    ZipArchiveEntryWriter writer(archive);
    auto const            exportStats = packs::writeReplayResourcePacks(writer, recordDir);
    EXPECT_EQ(exportStats.packs, 2u);
    EXPECT_EQ(exportStats.entries, 4u);
    EXPECT_GT(exportStats.bytes, 0u);
    ASSERT_EQ(zip_close(archive), 0);

    auto const inspected = packs::inspectReplayEmbeddedPacks(replayFile);
    ASSERT_TRUE(inspected.has_value());
    EXPECT_EQ(inspected->index.folders.size(), 2u);
    EXPECT_TRUE(inspected->index.folders.contains(folder1));
    EXPECT_TRUE(inspected->index.folders.contains(folder2));

    auto const mountedFirst = packs::prepareReplayPackMount(replayFile, mountTempDir);
    ASSERT_TRUE(mountedFirst.has_value());
    EXPECT_FALSE(mountedFirst->fromCache);
    EXPECT_EQ(mountedFirst->mountedFolders, 2u);
    EXPECT_EQ(readBytes(mountedFirst->embeddedDir / folder1 / "manifest.json"), manifest1);
    EXPECT_EQ(readBytes(mountedFirst->embeddedDir / folder1 / "textures" / "items" / "sword.png"), texture1);
    EXPECT_EQ(readBytes(mountedFirst->embeddedDir / folder2 / "manifest.json"), manifest2);
    EXPECT_EQ(readBytes(mountedFirst->embeddedDir / folder2 / "textures" / "blocks" / "grass.png"), texture2);

    packs::releaseReplayPackMount(mountedFirst->mountDir, mountTempDir);

    auto const mountedSecond = packs::prepareReplayPackMount(replayFile, mountTempDir);
    ASSERT_TRUE(mountedSecond.has_value());
    EXPECT_TRUE(mountedSecond->fromCache);
    EXPECT_EQ(mountedSecond->mountedFolders, 2u);
    EXPECT_EQ(readBytes(mountedSecond->embeddedDir / folder1 / "manifest.json"), manifest1);
    EXPECT_EQ(readBytes(mountedSecond->embeddedDir / folder1 / "textures" / "items" / "sword.png"), texture1);
    EXPECT_EQ(readBytes(mountedSecond->embeddedDir / folder2 / "manifest.json"), manifest2);
    EXPECT_EQ(readBytes(mountedSecond->embeddedDir / folder2 / "textures" / "blocks" / "grass.png"), texture2);

    packs::releaseReplayPackMount(mountedSecond->mountDir, mountTempDir);
}

TEST(ReplayPackArchiveTest, RejectsUnsafeZipTraversalEntry) {
    ScopedTempDir temp("unsafe_zip");

    auto const        replayFile   = temp.path() / "unsafe.mcpr";
    auto const        mountTempDir = temp.path() / "mount_tmp";
    std::string const indexContent =
        R"({"formatVersion":1,"packs":[{"uuid":"11111111-1111-1111-1111-111111111111","version":"1.0.0","folder":"abc"}]})";
    std::string const escapePayload = "should not escape";

    int   zipError = 0;
    auto* archive  = zip_open(packs::toUtf8(replayFile).c_str(), ZIP_CREATE | ZIP_TRUNCATE, &zipError);
    ASSERT_NE(archive, nullptr);
    addZipEntry(archive, "resource_packs/index.json", indexContent);
    addZipEntry(archive, "resource_packs/abc/../escape.txt", escapePayload);
    ASSERT_EQ(zip_close(archive), 0);

    EXPECT_THROW((void)packs::prepareReplayPackMount(replayFile, mountTempDir), std::runtime_error);

    EXPECT_FALSE(std::filesystem::exists(temp.path() / "escape.txt"));
    EXPECT_FALSE(std::filesystem::exists(mountTempDir / "escape.txt"));
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(temp.path(), ec);
         !ec && it != std::filesystem::recursive_directory_iterator();
         it.increment(ec)) {
        EXPECT_NE(it->path().filename(), "escape.txt");
    }
}

TEST(ReplayPackArchiveTest, PackEmbedWorkerEmbedsAndDeduplicates) {
    ScopedTempDir temp("embed_worker");

    auto const        packDir   = temp.path() / "worker_pack";
    auto const        recordDir = temp.path() / "record";
    std::string const uuid      = "22222222-3333-4444-5555-666666666666";
    std::string const version   = "3.4.5";
    std::string const folder    = packs::folderFor(packs::packKey(uuid, version));

    writeBytes(
        packDir / "manifest.json",
        R"({"format_version":2,"header":{"uuid":")" + uuid + R"(","version":[3,4,5]}})"
    );
    writeBytes(packDir / "textures" / "icon.png", "icon-bytes");

    packs::ServerPackSnapshot snapshot;
    snapshot.announced.push_back(packs::ServerPackSource{uuid, version, folder, packDir, 0});

    {
        packs::PackEmbedWorker worker(recordDir);
        worker.submit(snapshot);
        worker.submit(snapshot);
        worker.finish();
    }

    auto const root = recordDir / "resource_packs";
    EXPECT_TRUE(std::filesystem::is_regular_file(root / (folder + ".zip")));
    ASSERT_TRUE(std::filesystem::is_regular_file(root / "index.json"));

    auto const indexJson = nlohmann::json::parse(readBytes(root / "index.json"), nullptr, false);
    ASSERT_FALSE(indexJson.is_discarded());
    ASSERT_TRUE(indexJson.contains("packs") && indexJson["packs"].is_array());
    ASSERT_EQ(indexJson["packs"].size(), 1u);
    EXPECT_EQ(indexJson["packs"][0].value("folder", std::string{}), folder);
    EXPECT_EQ(indexJson["packs"][0].value("uuid", std::string{}), uuid);
    EXPECT_EQ(indexJson["packs"][0].value("version", std::string{}), version);
}

} // namespace
