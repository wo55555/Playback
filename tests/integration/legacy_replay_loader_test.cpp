#include "playback/core/replay/LegacyReplayLoader.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "playback/core/format/PlaybackMeta.h"
#include "playback/platform/io/LibzipArchive.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"
#include "testing/builders/test_data_builders.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

class ScopedLibzipPort {
public:
    ScopedLibzipPort() noexcept
    : mHadPrevious(ports::hasZipArchive()),
      mPrevious(mHadPrevious ? &ports::zipArchive() : nullptr) {
        ports::setZipArchive(&mArchive);
    }

    ~ScopedLibzipPort() { ports::setZipArchive(mHadPrevious ? mPrevious : nullptr); }

    ScopedLibzipPort(ScopedLibzipPort const&)            = delete;
    ScopedLibzipPort& operator=(ScopedLibzipPort const&) = delete;

    [[nodiscard]] platform::io::LibzipArchive& get() noexcept { return mArchive; }

private:
    platform::io::LibzipArchive mArchive;
    bool                        mHadPrevious{false};
    ports::IZipArchive*         mPrevious{nullptr};
};

[[nodiscard]] std::vector<uint8_t> toBytes(std::string_view text) {
    return {reinterpret_cast<uint8_t const*>(text.data()), reinterpret_cast<uint8_t const*>(text.data()) + text.size()};
}

void writeRawBytes(std::filesystem::path const& path, std::string_view bytes) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.flush();
}

TEST(LegacyReplayLoaderTest, LoadsValidLegacyMcprWithTrackAndEntities) {
    testing::ScopedTempDir           temp("legacy_replay_valid");
    testing::fakes::FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    testing::fakes::ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort                       zipPort;

    auto meta       = testing::builders::makeSampleMeta("Android Legacy Run", "1.26.60", 944);
    meta.worldName  = "Bedrock Mobile World";
    meta.totalTicks = 120;

    std::string_view const trackJson = R"({
        "samples": [
            {"tick": 0.0, "x": 10.5, "y": 72.0, "z": -4.25, "yaw": 90.0, "pitch": -5.0, "fov": 75.0},
            {"tick": 60.0, "x": 20.5, "y": 74.0, "z": 6.75, "yaw": 135.0, "pitch": 10.0, "fov": 65.0}
        ]
    })";

    std::string_view const entitiesJson = R"([
        {"id": "", "name": "RecorderPlayer", "x": 10.5, "y": 70.38, "z": -4.25, "isPlayer": true, "isRecorder": true},
        {"id": "mob-1", "name": "Zombie", "x": 14.0, "y": 64.0, "z": 2.0, "isPlayer": false, "isRecorder": false}
    ])";

    std::filesystem::path const mcprPath = temp.child("legacy_mobile.mcpr");
    std::string                 zipErr;
    ASSERT_TRUE(zipPort.get().writeArchive(
        mcprPath,
        {
            ports::ZipWriteEntry{"metadata.json",      toBytes(meta.toJson())},
            ports::ZipWriteEntry{"android_track.json", toBytes(trackJson)    },
            ports::ZipWriteEntry{"entities.json",      toBytes(entitiesJson) },
    },
        zipErr
    ));

    LegacyReplayData data;
    std::string      err;
    ASSERT_TRUE(loadLegacyReplay(mcprPath, data, err, "1.26.60", 944));
    EXPECT_TRUE(err.empty());
    EXPECT_EQ(data.displayName, "Bedrock Mobile World");
    EXPECT_EQ(data.gameVersion, "1.26.60");
    EXPECT_EQ(data.protocolVersion, 944);
    EXPECT_EQ(data.totalTicks, 200); // synthesizeFallbackBaseline clamps minimum totalTicks to 200
    EXPECT_EQ(data.compatibility.mode, core::format::ReplayCompatibilityMode::SameProtocol);

    ASSERT_EQ(data.samples.size(), 2u);
    EXPECT_NEAR(data.samples[0].x, 10.5f, 1e-4f);
    EXPECT_NEAR(data.samples[0].fov, 75.0f, 1e-4f);
    EXPECT_NEAR(data.samples[1].tick, 60.0f, 1e-4f);
    EXPECT_NEAR(data.samples[1].x, 20.5f, 1e-4f);
    EXPECT_NEAR(data.samples[1].fov, 65.0f, 1e-4f);

    ASSERT_EQ(data.entities.size(), 2u);
    ASSERT_EQ(data.players.size(), 1u);
    EXPECT_EQ(data.players[0].name, "RecorderPlayer");
    EXPECT_TRUE(data.players[0].recorder);
}

TEST(LegacyReplayLoaderTest, FallsBackToSynthesizedBaselineWhenTrackMissingOrMalformed) {
    testing::ScopedTempDir           temp("legacy_replay_fallback");
    testing::fakes::FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    testing::fakes::ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort                       zipPort;

    auto const meta = testing::builders::makeSampleMeta("No Track Archive", "1.26.60", 944);

    // Archive with metadata.json only (no android_track.json).
    std::filesystem::path const noTrackPath = temp.child("missing_track.mcpr");
    std::string                 zipErr;
    ASSERT_TRUE(zipPort.get().writeArchive(
        noTrackPath,
        {
            ports::ZipWriteEntry{"metadata.json", toBytes(meta.toJson())}
    },
        zipErr
    ));

    LegacyReplayData noTrackData;
    std::string      err;
    ASSERT_TRUE(loadLegacyReplay(noTrackPath, noTrackData, err, "1.26.60", 944));
    EXPECT_FALSE(noTrackData.samples.empty());
    EXPECT_FALSE(noTrackData.entities.empty());
    EXPECT_FALSE(noTrackData.players.empty());

    // Archive with malformed android_track.json logs a warning and degrades to synthesized baseline.
    std::filesystem::path const badTrackPath = temp.child("malformed_track.mcpr");
    ASSERT_TRUE(zipPort.get().writeArchive(
        badTrackPath,
        {
            ports::ZipWriteEntry{"metadata.json",      toBytes(meta.toJson())    },
            ports::ZipWriteEntry{"android_track.json", toBytes("{not valid json")},
    },
        zipErr
    ));

    LegacyReplayData badTrackData;
    ASSERT_TRUE(loadLegacyReplay(badTrackPath, badTrackData, err, "1.26.60", 944));
    EXPECT_FALSE(badTrackData.samples.empty());
    EXPECT_FALSE(host.logs.empty());
}

TEST(LegacyReplayLoaderTest, RejectsMaxTicksBeforeSynthesizingMissingTrack) {
    testing::ScopedTempDir                 temp("legacy_max_ticks");
    testing::fakes::FakePlatformHost       host(temp.path());
    testing::fakes::ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort                       zipPort;
    auto                                   meta = testing::builders::makeSampleMeta();
    meta.totalTicks                             = (std::numeric_limits<int>::max)();
    auto const  path                            = temp.child("max_ticks.mcpr");
    std::string err;
    ASSERT_TRUE(zipPort.get().writeArchive(
        path,
        {
            {"meta.json", toBytes(meta.toJson())}
    },
        err
    )) << err;

    LegacyReplayData data;
    EXPECT_FALSE(loadLegacyReplay(path, data, err, "1.26.60", 944));
    EXPECT_FALSE(err.empty());
    EXPECT_TRUE(data.samples.empty());
}

TEST(LegacyReplayLoaderTest, RejectsModernArchiveWithMissingOrCorruptChunk) {
    testing::ScopedTempDir                 temp("legacy_modern_chunks");
    testing::fakes::FakePlatformHost       host(temp.path());
    testing::fakes::ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort                       zipPort;
    auto                                   meta = testing::builders::makeSampleMeta();
    meta.chunks.insert("chunk_0.bin", format::PlaybackChunkMeta{meta.totalTicks, false});
    for (bool corrupt : {false, true}) {
        auto const                        path = temp.child(corrupt ? "corrupt.mcpr" : "missing.mcpr");
        std::vector<ports::ZipWriteEntry> entries{
            {"metadata.json",      toBytes(meta.toJson())},
            {"android_track.json", toBytes("[]")         },
        };
        if (corrupt) entries.push_back({"chunk_0.bin", toBytes("invalid chunk")});
        std::string err;
        ASSERT_TRUE(zipPort.get().writeArchive(path, entries, err)) << err;
        EXPECT_FALSE(isLegacyReplayArchive(path));
        LegacyReplayData data;
        EXPECT_FALSE(loadLegacyReplay(path, data, err, "1.26.60", 944));
        EXPECT_FALSE(err.empty());
        EXPECT_TRUE(data.samples.empty());
    }
}

TEST(LegacyReplayLoaderTest, FailsCleanlyOnInvalidArchiveMetadataOrProtocol) {
    testing::ScopedTempDir           temp("legacy_replay_errors");
    testing::fakes::FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    testing::fakes::ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort                       zipPort;

    LegacyReplayData data;
    std::string      err;

    // 1. Missing archive file.
    EXPECT_FALSE(loadLegacyReplay(temp.child("missing.mcpr"), data, err, "1.26.60", 944));
    EXPECT_FALSE(err.empty());

    // 2. Corrupt non-ZIP archive.
    std::filesystem::path const corruptZip = temp.child("corrupt.mcpr");
    writeRawBytes(corruptZip, "not a zip archive");
    err.clear();
    EXPECT_FALSE(loadLegacyReplay(corruptZip, data, err, "1.26.60", 944));
    EXPECT_FALSE(err.empty());

    // 3. Valid ZIP missing metadata.json / meta.json.
    std::filesystem::path const missingMeta = temp.child("missing_meta.mcpr");
    std::string                 zipErr;
    ASSERT_TRUE(zipPort.get().writeArchive(
        missingMeta,
        {
            ports::ZipWriteEntry{"android_track.json", toBytes("[]")}
    },
        zipErr
    ));
    err.clear();
    EXPECT_FALSE(loadLegacyReplay(missingMeta, data, err, "1.26.60", 944));
    EXPECT_FALSE(err.empty());

    // 4. Malformed metadata.json.
    std::filesystem::path const badMeta = temp.child("malformed_meta.mcpr");
    ASSERT_TRUE(zipPort.get().writeArchive(
        badMeta,
        {
            ports::ZipWriteEntry{"metadata.json", toBytes("{broken json")}
    },
        zipErr
    ));
    err.clear();
    EXPECT_FALSE(loadLegacyReplay(badMeta, data, err, "1.26.60", 944));
    EXPECT_FALSE(err.empty());

    // 5. Incompatible protocolVersion (0).
    auto                        incompatibleMeta = testing::builders::makeSampleMeta("Old", "1.20.0", 0);
    std::filesystem::path const incompatPath     = temp.child("incompatible_proto.mcpr");
    ASSERT_TRUE(zipPort.get().writeArchive(
        incompatPath,
        {
            ports::ZipWriteEntry{"metadata.json", toBytes(incompatibleMeta.toJson())}
    },
        zipErr
    ));
    err.clear();
    EXPECT_FALSE(loadLegacyReplay(incompatPath, data, err, "1.26.60", 944));
    EXPECT_FALSE(err.empty());
}

} // namespace
} // namespace playback::core::replay
