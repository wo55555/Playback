#include "playback/media/AvRaii.h"
#include "playback/media/AvSupport.h"

#include <string>

#include "testing/test_framework.h"

namespace playback::media {
namespace {

TEST(AvSupportTest, LibraryVersionsAndSummaryAreNonEmpty) {
    EXPECT_GT(avcodec_version(), 0U);
    EXPECT_GT(avformat_version(), 0U);
    EXPECT_GT(avutil_version(), 0U);
    EXPECT_GT(swscale_version(), 0U);
    EXPECT_GT(swresample_version(), 0U);

    std::string const summary = avLibrarySummary();
    EXPECT_FALSE(summary.empty());
    EXPECT_TRUE(summary.find("libavcodec") != std::string::npos);
}

TEST(AvSupportTest, ErrorStringFormatsKnownCode) {
    std::string const msg = avErrorString(AVERROR_EOF);
    EXPECT_FALSE(msg.empty());
}

TEST(AvSupportTest, ExpectedEncodersAreAvailable) {
    EXPECT_TRUE(hasAvEncoder("libx264"));
    EXPECT_TRUE(hasAvEncoder("libvpx-vp9"));
    EXPECT_TRUE(hasAvEncoder("prores_ks"));
    EXPECT_TRUE(hasAvEncoder("gif"));
    EXPECT_TRUE(hasAvEncoder("aac"));
    EXPECT_TRUE(hasAvEncoder("opus"));
    EXPECT_TRUE(hasAvEncoder("flac"));
    EXPECT_FALSE(hasAvEncoder("playback_nonexistent_encoder"));
}

TEST(AvSupportTest, ExpectedDecodersAreAvailable) {
    EXPECT_TRUE(hasAvDecoder("mp3"));
    EXPECT_TRUE(hasAvDecoder("flac"));
    EXPECT_TRUE(hasAvDecoder("aac"));
    EXPECT_TRUE(hasAvDecoder("vorbis"));
    EXPECT_TRUE(hasAvDecoder("opus"));
    EXPECT_FALSE(hasAvDecoder("playback_nonexistent_decoder"));
}

TEST(AvSupportTest, ScopedAvLogCaptureCapturesErrorsAndRestoresCleanly) {
    ensureAvLoggingConfigured();

    {
        ScopedAvLogCapture outer;
        av_log(nullptr, AV_LOG_INFO, "ignored info %d\n", 1);
        av_log(nullptr, AV_LOG_ERROR, "outer error %d\n", 10);

        {
            ScopedAvLogCapture inner;
            av_log(nullptr, AV_LOG_ERROR, "inner error %d\n", 20);
            std::string const innerMsg = inner.message();
            EXPECT_TRUE(innerMsg.find("inner error 20") != std::string::npos);
            EXPECT_TRUE(innerMsg.find("outer error 10") == std::string::npos);
        }

        av_log(nullptr, AV_LOG_ERROR, "outer error %d\n", 30);
        std::string const outerMsg = outer.message();
        EXPECT_TRUE(outerMsg.find("outer error 10") != std::string::npos);
        EXPECT_TRUE(outerMsg.find("outer error 30") != std::string::npos);
        EXPECT_TRUE(outerMsg.find("ignored info") == std::string::npos);
        EXPECT_TRUE(outerMsg.find("inner error 20") == std::string::npos);
    }

    av_log(nullptr, AV_LOG_ERROR, "post-scope error %d\n", 40);
}

} // namespace
} // namespace playback::media
