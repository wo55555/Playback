#include "playback/io/ZipArchive.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "playback/utils/PathUtf8.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback::io {
namespace {

using playback::testing::ScopedTempDir;

[[nodiscard]] std::vector<uint8_t> toBytes(std::string_view text) {
    return {reinterpret_cast<uint8_t const*>(text.data()), reinterpret_cast<uint8_t const*>(text.data()) + text.size()};
}

[[nodiscard]] std::vector<uint8_t> makeAllByteValuesPayload() {
    std::vector<uint8_t> bytes;
    bytes.reserve(260);
    for (int i = 0; i < 256; ++i) {
        bytes.push_back(static_cast<uint8_t>(i));
    }
    bytes.push_back(0x00);
    bytes.push_back(0xFF);
    bytes.push_back(0x00);
    bytes.push_back(0x7F);
    return bytes;
}

TEST(ZipArchiveContractTest, RoundTripsEntriesAndReportsReadFailures) {
    ScopedTempDir temp("zip_contract");
    auto const&   workDir = temp.path();

    std::filesystem::path const archivePath = workDir / "contract_roundtrip.playback";
    std::vector<uint8_t> const  binaryBytes = makeAllByteValuesPayload();
    std::string const           binaryString(reinterpret_cast<char const*>(binaryBytes.data()), binaryBytes.size());
    std::string const           utf8Text = "Hello, \xE4\xB8\x96\xE7\x95\x8C! line1\nline2";

    std::string err;
    ASSERT_TRUE(
        io::writeArchive(
            archivePath,
            {
                ZipWriteEntry{"text/meta.json",  toBytes(utf8Text)},
                ZipWriteEntry{"bin/payload.bin", binaryBytes      },
                ZipWriteEntry{"empty.dat",       {}               },
    },
            err
        )
    );

    // Binary, UTF-8 text, and empty entry roundtrips.
    EXPECT_TRUE(io::hasEntry(archivePath, "empty.dat"));
    EXPECT_FALSE(io::hasEntry(archivePath, "does/not/exist.txt"));
    auto const readText = io::readEntryDetailed(archivePath, "text/meta.json", utf8Text.size());
    ASSERT_EQ(readText.status, ZipEntryReadStatus::Ok);
    EXPECT_EQ(readText.data, utf8Text);
    EXPECT_TRUE(readText.error.empty());

    auto const readBin = io::readEntry(archivePath, "bin/payload.bin", 4096, &err);
    ASSERT_TRUE(readBin.has_value());
    EXPECT_EQ(*readBin, binaryString);

    auto const readEmpty = io::readEntry(archivePath, "empty.dat", 4096, &err);
    ASSERT_TRUE(readEmpty.has_value());
    EXPECT_TRUE(readEmpty->empty());

    // Only an absent entry in a readable archive is NotFound.
    auto const missing = io::readEntryDetailed(archivePath, "does/not/exist.txt", 4096);
    EXPECT_EQ(missing.status, ZipEntryReadStatus::NotFound);
    EXPECT_TRUE(missing.data.empty());
    err.clear();
    EXPECT_FALSE(io::readEntry(archivePath, "does/not/exist.txt", 4096, &err).has_value());
    EXPECT_FALSE(err.empty());

    auto const unavailable = io::readEntryDetailed(workDir / "missing_archive.playback", "text/meta.json", 4096);
    EXPECT_EQ(unavailable.status, ZipEntryReadStatus::Error);
    EXPECT_TRUE(unavailable.data.empty());
    EXPECT_FALSE(unavailable.error.empty());

    // Rejects entry exceeding maxBytes.
    auto const oversized = io::readEntryDetailed(archivePath, "bin/payload.bin", 16);
    EXPECT_EQ(oversized.status, ZipEntryReadStatus::TooLarge);
    EXPECT_TRUE(oversized.data.empty());
    EXPECT_FALSE(oversized.error.empty());
    EXPECT_TRUE(io::hasEntry(archivePath, "bin/payload.bin"));

    // replaceEntry updates target entry while preserving untouched entries.
    std::string const updatedMeta = "{\"schemaVersion\":1,\"updated\":true}";
    ASSERT_TRUE(io::replaceEntry(archivePath, "text/meta.json", updatedMeta, err));

    auto const readUpdated = io::readEntry(archivePath, "text/meta.json", 4096, &err);
    ASSERT_TRUE(readUpdated.has_value());
    EXPECT_EQ(*readUpdated, updatedMeta);

    auto const readPreservedBin = io::readEntry(archivePath, "bin/payload.bin", 4096, &err);
    ASSERT_TRUE(readPreservedBin.has_value());
    EXPECT_EQ(*readPreservedBin, binaryString);

    // writeArchive overwrites an existing archive cleanly without stale entries.
    ASSERT_TRUE(
        io::writeArchive(
            archivePath,
            {
                ZipWriteEntry{"fresh/only.txt", toBytes("clean overwrite")},
    },
            err
        )
    );

    auto const readFresh = io::readEntry(archivePath, "fresh/only.txt", 4096, &err);
    ASSERT_TRUE(readFresh.has_value());
    EXPECT_EQ(*readFresh, "clean overwrite");
    EXPECT_FALSE(io::readEntry(archivePath, "text/meta.json", 4096, nullptr).has_value());
    EXPECT_FALSE(io::readEntry(archivePath, "bin/payload.bin", 4096, nullptr).has_value());

    // UTF-8 / CJK archive filename roundtrip.
    std::filesystem::path const cjkPath =
        workDir / playback::core::util::utf8ToPath("\xE5\xBD\x95\xE5\x83\x8F_\xE6\xB5\x8B\xE8\xAF\x95.playback");
    ASSERT_TRUE(
        io::writeArchive(
            cjkPath,
            {
                ZipWriteEntry{"cjk.txt", toBytes("\xE4\xB8\xAD\xE6\x96\x87\xE5\x86\x85\xE5\xAE\xB9")},
    },
            err
        )
    );
    auto const readCjk = io::readEntry(cjkPath, "cjk.txt", 4096, &err);
    ASSERT_TRUE(readCjk.has_value());
    EXPECT_EQ(*readCjk, "\xE4\xB8\xAD\xE6\x96\x87\xE5\x86\x85\xE5\xAE\xB9");
}

} // namespace
} // namespace playback::io
