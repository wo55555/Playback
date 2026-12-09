#include "playback/exporting/ExportTypes.h"
#include "playback/exporting/PngSequenceWriter.h"
#include "playback/visuals/FrameCaptureTypes.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback::exporting {
namespace {

using testing::ScopedTempDir;

CompiledExportPlan makePngPlan(std::filesystem::path const& outputDirectory) {
    CompiledExportPlan plan;
    plan.settings.outputDirectory       = outputDirectory.parent_path();
    plan.settings.outputName            = outputDirectory.filename().string();
    plan.settings.frameRate             = {60, 1};
    plan.settings.resolutionX           = 2;
    plan.settings.resolutionY           = 2;
    plan.settings.container             = ExportContainer::PngSequence;
    plan.settings.videoCodec            = ExportVideoCodec::Png;
    plan.settings.format                = ExportFormat::PngSequence;
    plan.settings.transparentBackground = false;
    plan.outputPath                     = outputDirectory;
    plan.frameCount                     = 3;
    return plan;
}

visuals::CapturedFrame makeTinyFrame(uint64_t frameIndex, uint8_t red) {
    visuals::CapturedFrame frame;
    frame.ticket.frameIndex     = frameIndex;
    frame.ticket.ptsNumerator   = static_cast<int64_t>(frameIndex);
    frame.ticket.ptsDenominator = 1;
    frame.width                 = 2;
    frame.height                = 2;
    frame.rowPitch              = 8;
    frame.pixelFormat           = visuals::FramePixelFormat::Rgba8;
    frame.colorSpace            = visuals::FrameColorSpace::SdrSrgb;
    frame.pixels.assign(16, std::byte{0});
    for (uint32_t i = 0; i < 4; ++i) {
        auto* pixel = reinterpret_cast<uint8_t*>(frame.pixels.data()) + static_cast<size_t>(i) * 4;
        pixel[0]    = red;
        pixel[3]    = 255;
    }
    return frame;
}

std::vector<uint8_t> readAllBytes(std::filesystem::path const& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) return {};
    auto const size = in.tellg();
    if (size <= 0) return {};
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    in.seekg(0, std::ios::beg);
    in.read(reinterpret_cast<char*>(bytes.data()), size);
    return bytes;
}

bool hasPngSignature(std::filesystem::path const& path) {
    auto const           bytes       = readAllBytes(path);
    static uint8_t const signature[] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    return bytes.size() >= sizeof(signature) && std::memcmp(bytes.data(), signature, sizeof(signature)) == 0;
}

TEST(PngSequenceWriterTest, WritesSequentialZeroPaddedPngFiles) {
    ScopedTempDir const temp("png_sequence_write");
    auto const          output = temp.child("frames");
    PngSequenceWriter   writer(4);
    ASSERT_TRUE(writer.open(makePngPlan(output)));

    for (uint64_t index = 0; index < 3; ++index) {
        auto frame = makeTinyFrame(index, static_cast<uint8_t>(index + 1));
        EXPECT_EQ(writer.trySubmit(frame), FrameWriterSubmitResult::Accepted);
    }
    ASSERT_TRUE(writer.requestFinish());
    writer.wait();

    auto const done = writer.status();
    EXPECT_EQ(done.state, FrameWriterState::Completed);
    EXPECT_EQ(done.error, ExportError::None);
    EXPECT_EQ(done.submittedFrames, 3u);
    EXPECT_EQ(done.writtenFrames, 3u);

    for (uint64_t index = 0; index < 3; ++index) {
        auto name = std::string("frame_") + (index < 10 ? "00000" : "0000") + std::to_string(index) + ".png";
        auto path = output / name;
        EXPECT_TRUE(std::filesystem::is_regular_file(path));
        EXPECT_TRUE(hasPngSignature(path));
    }
    EXPECT_EQ(done.latestFramePath.filename().string(), "frame_000002.png");
}

TEST(PngSequenceWriterTest, CancelStopsAndReportsStatus) {
    ScopedTempDir const temp("png_sequence_cancel");
    auto const          output = temp.child("frames");
    PngSequenceWriter   writer(4);
    ASSERT_TRUE(writer.open(makePngPlan(output)));

    auto frame = makeTinyFrame(0, 9);
    EXPECT_EQ(writer.trySubmit(frame), FrameWriterSubmitResult::Accepted);
    writer.requestCancel();
    writer.wait();

    auto const done = writer.status();
    EXPECT_EQ(done.state, FrameWriterState::Cancelled);
    EXPECT_EQ(done.error, ExportError::None);
    EXPECT_FALSE(std::filesystem::exists(output));
    EXPECT_EQ(writer.trySubmit(frame), FrameWriterSubmitResult::Closed);
}

TEST(PngSequenceWriterTest, FinishFlushesQueuedFrames) {
    ScopedTempDir const temp("png_sequence_finish");
    auto const          output = temp.child("frames");
    PngSequenceWriter   writer(1);
    ASSERT_TRUE(writer.open(makePngPlan(output)));

    auto first = makeTinyFrame(0, 4);
    ASSERT_EQ(writer.trySubmit(first), FrameWriterSubmitResult::Accepted);
    ASSERT_TRUE(writer.requestFinish());

    auto extra = makeTinyFrame(1, 5);
    EXPECT_EQ(writer.trySubmit(extra), FrameWriterSubmitResult::Closed);
    writer.wait();

    auto const done = writer.status();
    EXPECT_EQ(done.state, FrameWriterState::Completed);
    EXPECT_EQ(done.writtenFrames, 1u);
    EXPECT_TRUE(hasPngSignature(output / "frame_000000.png"));
    EXPECT_FALSE(std::filesystem::exists(output / "frame_000001.png"));
}

TEST(PngSequenceWriterTest, RejectsOutOfOrderFrameIndex) {
    ScopedTempDir const temp("png_sequence_order");
    auto const          output = temp.child("frames");
    PngSequenceWriter   writer(4);
    ASSERT_TRUE(writer.open(makePngPlan(output)));

    auto skipped = makeTinyFrame(2, 7);
    EXPECT_EQ(writer.trySubmit(skipped), FrameWriterSubmitResult::Failed);
    writer.wait();

    auto const done = writer.status();
    EXPECT_EQ(done.state, FrameWriterState::Faulted);
    EXPECT_EQ(done.error, ExportError::FrameOutOfOrder);
    EXPECT_EQ(done.writtenFrames, 0u);
    EXPECT_FALSE(std::filesystem::exists(output));
}

} // namespace
} // namespace playback::exporting
