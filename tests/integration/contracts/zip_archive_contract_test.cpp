#include "playback/ports/ZipArchive.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "playback/core/util/PathUtf8.h"
#include "playback/platform/io/LibzipArchive.h"

#include "testing/fakes/fake_zip_archive.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback::ports {
namespace {

using playback::testing::ScopedTempDir;
using playback::testing::fakes::FakeZipArchive;
using playback::testing::fakes::ScopedFakeZipArchive;

class ScopedZipPortRestore {
public:
    ScopedZipPortRestore() noexcept
    : mHadPrevious(hasZipArchive()),
      mPrevious(mHadPrevious ? &zipArchive() : nullptr) {}

    ~ScopedZipPortRestore() { setZipArchive(mHadPrevious ? mPrevious : nullptr); }

    ScopedZipPortRestore(ScopedZipPortRestore const&)            = delete;
    ScopedZipPortRestore& operator=(ScopedZipPortRestore const&) = delete;

private:
    bool         mHadPrevious{false};
    IZipArchive* mPrevious{nullptr};
};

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

template <typename Archive>
void verifyZipArchiveContract(Archive& archive, std::filesystem::path const& workDir, std::string_view backendName) {
    SCOPED_TRACE(backendName);

    std::filesystem::path const archivePath = workDir / "contract_roundtrip.playback";
    std::vector<uint8_t> const  binaryBytes = makeAllByteValuesPayload();
    std::string const           binaryString(reinterpret_cast<char const*>(binaryBytes.data()), binaryBytes.size());
    std::string const           utf8Text = "Hello, \xE4\xB8\x96\xE7\x95\x8C! line1\nline2";

    std::string err;
    ASSERT_TRUE(archive.writeArchive(
        archivePath,
        {
            ZipWriteEntry{"text/meta.json",  toBytes(utf8Text)},
            ZipWriteEntry{"bin/payload.bin", binaryBytes      },
            ZipWriteEntry{"empty.dat",       {}               },
    },
        err
    ));

    // Binary, UTF-8 text, and empty entry roundtrips.
    EXPECT_TRUE(archive.hasEntry(archivePath, "empty.dat"));
    EXPECT_FALSE(archive.hasEntry(archivePath, "does/not/exist.txt"));
    auto const readText = archive.readEntryDetailed(archivePath, "text/meta.json", utf8Text.size());
    ASSERT_EQ(readText.status, ZipEntryReadStatus::Ok);
    EXPECT_EQ(readText.data, utf8Text);
    EXPECT_TRUE(readText.error.empty());

    auto const readBin = archive.readEntry(archivePath, "bin/payload.bin", 4096, &err);
    ASSERT_TRUE(readBin.has_value());
    EXPECT_EQ(*readBin, binaryString);

    auto const readEmpty = archive.readEntry(archivePath, "empty.dat", 4096, &err);
    ASSERT_TRUE(readEmpty.has_value());
    EXPECT_TRUE(readEmpty->empty());

    // Only an absent entry in a readable archive is NotFound.
    auto const missing = archive.readEntryDetailed(archivePath, "does/not/exist.txt", 4096);
    EXPECT_EQ(missing.status, ZipEntryReadStatus::NotFound);
    EXPECT_TRUE(missing.data.empty());
    err.clear();
    EXPECT_FALSE(archive.readEntry(archivePath, "does/not/exist.txt", 4096, &err).has_value());
    EXPECT_FALSE(err.empty());

    auto const unavailable = archive.readEntryDetailed(workDir / "missing_archive.playback", "text/meta.json", 4096);
    EXPECT_EQ(unavailable.status, ZipEntryReadStatus::Error);
    EXPECT_TRUE(unavailable.data.empty());
    EXPECT_FALSE(unavailable.error.empty());

    // Rejects entry exceeding maxBytes.
    auto const oversized = archive.readEntryDetailed(archivePath, "bin/payload.bin", 16);
    EXPECT_EQ(oversized.status, ZipEntryReadStatus::TooLarge);
    EXPECT_TRUE(oversized.data.empty());
    EXPECT_FALSE(oversized.error.empty());
    EXPECT_TRUE(archive.hasEntry(archivePath, "bin/payload.bin"));

    // replaceEntry updates target entry while preserving untouched entries.
    std::string const updatedMeta = "{\"schemaVersion\":1,\"updated\":true}";
    ASSERT_TRUE(archive.replaceEntry(archivePath, "text/meta.json", updatedMeta, err));

    auto const readUpdated = archive.readEntry(archivePath, "text/meta.json", 4096, &err);
    ASSERT_TRUE(readUpdated.has_value());
    EXPECT_EQ(*readUpdated, updatedMeta);

    auto const readPreservedBin = archive.readEntry(archivePath, "bin/payload.bin", 4096, &err);
    ASSERT_TRUE(readPreservedBin.has_value());
    EXPECT_EQ(*readPreservedBin, binaryString);

    // writeArchive overwrites an existing archive cleanly without stale entries.
    ASSERT_TRUE(archive.writeArchive(
        archivePath,
        {
            ZipWriteEntry{"fresh/only.txt", toBytes("clean overwrite")},
    },
        err
    ));

    auto const readFresh = archive.readEntry(archivePath, "fresh/only.txt", 4096, &err);
    ASSERT_TRUE(readFresh.has_value());
    EXPECT_EQ(*readFresh, "clean overwrite");
    EXPECT_FALSE(archive.readEntry(archivePath, "text/meta.json", 4096, nullptr).has_value());
    EXPECT_FALSE(archive.readEntry(archivePath, "bin/payload.bin", 4096, nullptr).has_value());

    // UTF-8 / CJK archive filename roundtrip.
    std::filesystem::path const cjkPath =
        workDir / playback::core::util::utf8ToPath("\xE5\xBD\x95\xE5\x83\x8F_\xE6\xB5\x8B\xE8\xAF\x95.playback");
    ASSERT_TRUE(archive.writeArchive(
        cjkPath,
        {
            ZipWriteEntry{"cjk.txt", toBytes("\xE4\xB8\xAD\xE6\x96\x87\xE5\x86\x85\xE5\xAE\xB9")},
    },
        err
    ));
    auto const readCjk = archive.readEntry(cjkPath, "cjk.txt", 4096, &err);
    ASSERT_TRUE(readCjk.has_value());
    EXPECT_EQ(*readCjk, "\xE4\xB8\xAD\xE6\x96\x87\xE5\x86\x85\xE5\xAE\xB9");
}

TEST(ZipArchiveContractTest, FakeZipArchiveSatisfiesContract) {
    ScopedTempDir  temp("zip_contract_fake");
    FakeZipArchive fakeArchive;
    verifyZipArchiveContract(fakeArchive, temp.path(), "FakeZipArchive");
}

TEST(ZipArchiveContractTest, FakeZipEntryLookupIgnoresPayloadSize) {
    FakeZipArchive              archive;
    std::filesystem::path const path = "large.playback";
    archive.archives[path]["large.bin"].resize(64u * 1024u * 1024u + 1u);
    EXPECT_TRUE(archive.hasEntry(path, "large.bin"));
}

TEST(ZipArchiveContractTest, LibzipArchiveSatisfiesContract) {
    ScopedTempDir                         temp("zip_contract_libzip");
    playback::platform::io::LibzipArchive libzipArchive;
    verifyZipArchiveContract(libzipArchive, temp.path(), "LibzipArchive");
}

TEST(ZipArchiveContractTest, GlobalZipArchivePortAndNullFallback) {
    ScopedZipPortRestore restoreGuard;
    ScopedTempDir        temp("zip_port_fallback");
    FakeZipArchive       fakeArchive;

    setZipArchive(nullptr);
    EXPECT_FALSE(hasZipArchive());

    EXPECT_FALSE(zipArchive().hasEntry(temp.child("x.playback"), "a"));

    std::string err;
    EXPECT_FALSE(zipArchive().readEntry(temp.child("x.playback"), "a", 128, &err).has_value());
    EXPECT_EQ(err, "ZIP archive backend unavailable");

    err.clear();
    EXPECT_FALSE(zipArchive().replaceEntry(temp.child("x.playback"), "a", "b", err));
    EXPECT_EQ(err, "ZIP archive backend unavailable");

    EXPECT_EQ(zipArchive().readEntryDetailed(temp.child("x.playback"), "a", 128).status, ZipEntryReadStatus::Error);

    {
        ScopedFakeZipArchive scopedFake(fakeArchive);
        EXPECT_TRUE(hasZipArchive());
        EXPECT_EQ(&zipArchive(), &fakeArchive);

        ASSERT_TRUE(fakeArchive.writeArchive(
            temp.child("port.playback"),
            {
                ZipWriteEntry{"hello.txt", toBytes("world")}
        },
            err
        ));
        auto const entry = zipArchive().readEntry(temp.child("port.playback"), "hello.txt", 128, &err);
        ASSERT_TRUE(entry.has_value());
        EXPECT_EQ(*entry, "world");
    }

    EXPECT_FALSE(hasZipArchive());
}

} // namespace
} // namespace playback::ports
