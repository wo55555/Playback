#include "playback/core/format/ByteBuffer.h"

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include "testing/test_framework.h"

namespace playback::core::format {
namespace {

TEST(ByteBufferTest, RoundTripsVarIntsPrimitivesStringsAndPatchedOffsets) {
    ByteBuffer writer;
    writer.writeVarInt(0x4C4C5042);
    writer.writeVarInt(0);
    writer.writeVarInt(-1);
    writer.writeVarInt(-64);
    writer.writeVarInt(std::numeric_limits<int32_t>::min());
    writer.writeVarInt(std::numeric_limits<int32_t>::max());

    writer.writeVarInt64(0);
    writer.writeVarInt64(-1);
    writer.writeVarInt64(std::numeric_limits<int64_t>::min());
    writer.writeVarInt64(std::numeric_limits<int64_t>::max());

    uint64_t const patchPos = writer.getWritePointer();
    writer.writeUnsignedInt(0);
    writer.writeFloat(-123.75f);
    writer.writeBool(true);
    writer.writeBool(false);
    writer.writeByte(0xABu);
    writer.writeString("playback_overworld_中文");
    writer.writeAt(patchPos, uint32_t{0x12345678u});

    // Read via non-owning view (mirrors PlaybackChunkReader).
    ByteBuffer reader(writer.mBuffer);
    EXPECT_EQ(reader.getWritePointer(), writer.getWritePointer());
    EXPECT_EQ(reader.getVarInt().value(), 0x4C4C5042);
    EXPECT_EQ(reader.getVarInt().value(), 0);
    EXPECT_EQ(reader.getVarInt().value(), -1);
    EXPECT_EQ(reader.getVarInt().value(), -64);
    EXPECT_EQ(reader.getVarInt().value(), std::numeric_limits<int32_t>::min());
    EXPECT_EQ(reader.getVarInt().value(), std::numeric_limits<int32_t>::max());

    EXPECT_EQ(reader.getVarInt64().value(), 0);
    EXPECT_EQ(reader.getVarInt64().value(), -1);
    EXPECT_EQ(reader.getVarInt64().value(), std::numeric_limits<int64_t>::min());
    EXPECT_EQ(reader.getVarInt64().value(), std::numeric_limits<int64_t>::max());

    EXPECT_EQ(reader.getUnsignedInt().value(), 0x12345678u);
    EXPECT_NEAR(reader.getFloat().value(), -123.75f, 1e-6f);
    EXPECT_TRUE(reader.getBool().value());
    EXPECT_FALSE(reader.getBool().value());
    EXPECT_EQ(reader.getByte().value(), 0xABu);
    EXPECT_EQ(reader.getString(1024).value(), "playback_overworld_中文");
    EXPECT_EQ(reader.mReadPointer, reader.getWritePointer());
}

TEST(ByteBufferTest, RejectsEmptyBuffersOverlongVarIntsAndOversizedStrings) {
    ByteBuffer empty(std::string_view{});
    EXPECT_FALSE(empty.getBool().has_value());
    EXPECT_FALSE(empty.getUnsignedInt().has_value());
    EXPECT_FALSE(empty.getVarInt().has_value());
    EXPECT_FALSE(empty.getString(16).has_value());

    ByteBuffer shortStr;
    shortStr.writeString("hello world");
    ByteBuffer reader(shortStr.mBuffer);
    EXPECT_FALSE(reader.getString(4).has_value());

    // Overlong varint32 (>5 bytes with continuation bit set).
    std::string const badVarInt(6, static_cast<char>(0x80));
    ByteBuffer        badReader(badVarInt);
    EXPECT_FALSE(badReader.getVarInt().has_value());
}

TEST(ByteBufferTest, RebindsNonOwningViewAcrossSsoCopyAndMove) {
    ByteBuffer owned;
    owned.write("hello", 5);

    ByteBuffer copied(owned);
    EXPECT_EQ(copied.view(), "hello");
    EXPECT_EQ(copied.mView.data(), copied.mBuffer.data());

    ByteBuffer moved(std::move(owned));
    EXPECT_EQ(moved.view(), "hello");
    EXPECT_EQ(moved.mView.data(), moved.mBuffer.data());
}

} // namespace
} // namespace playback::core::format
