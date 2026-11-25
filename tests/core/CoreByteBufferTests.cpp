#include "playback/core/format/ByteBuffer.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>

namespace {

int gByteBufferFailureCount = 0;

void bbCheck(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL CoreByteBufferTests line " << line << ": " << expr << '\n';
    ++gByteBufferFailureCount;
}

#define BB_CHECK(expr) bbCheck((expr), #expr, __LINE__)

void testByteBufferRoundTrip() {
    using playback::core::format::ByteBuffer;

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

    // Read via non-owning view (mirrors ReplayReader).
    ByteBuffer reader(writer.mBuffer);
    BB_CHECK(reader.getWritePointer() == writer.getWritePointer());
    BB_CHECK(reader.getVarInt().value() == 0x4C4C5042);
    BB_CHECK(reader.getVarInt().value() == 0);
    BB_CHECK(reader.getVarInt().value() == -1);
    BB_CHECK(reader.getVarInt().value() == -64);
    BB_CHECK(reader.getVarInt().value() == std::numeric_limits<int32_t>::min());
    BB_CHECK(reader.getVarInt().value() == std::numeric_limits<int32_t>::max());

    BB_CHECK(reader.getVarInt64().value() == 0);
    BB_CHECK(reader.getVarInt64().value() == -1);
    BB_CHECK(reader.getVarInt64().value() == std::numeric_limits<int64_t>::min());
    BB_CHECK(reader.getVarInt64().value() == std::numeric_limits<int64_t>::max());

    BB_CHECK(reader.getUnsignedInt().value() == 0x12345678u);
    BB_CHECK(std::abs(reader.getFloat().value() - (-123.75f)) < 1e-6f);
    BB_CHECK(reader.getBool().value() == true);
    BB_CHECK(reader.getBool().value() == false);
    BB_CHECK(reader.getByte().value() == 0xABu);
    BB_CHECK(reader.getString(1024).value() == "playback_overworld_中文");
    BB_CHECK(reader.mReadPointer == reader.getWritePointer());
}

void testByteBufferBoundsAndErrors() {
    using playback::core::format::ByteBuffer;

    ByteBuffer empty(std::string_view{});
    BB_CHECK(!empty.getBool().has_value());
    BB_CHECK(!empty.getUnsignedInt().has_value());
    BB_CHECK(!empty.getVarInt().has_value());
    BB_CHECK(!empty.getString(16).has_value());

    ByteBuffer shortStr;
    shortStr.writeString("hello world");
    ByteBuffer reader(shortStr.mBuffer);
    // Reject string longer than maxLength.
    BB_CHECK(!reader.getString(4).has_value());

    // Overlong varint32 (>5 bytes with continuation bit set).
    std::string badVarInt(6, static_cast<char>(0x80));
    ByteBuffer  badReader(badVarInt);
    BB_CHECK(!badReader.getVarInt().has_value());
}

} // namespace

void runCoreByteBufferTests() {
    testByteBufferRoundTrip();
    testByteBufferBoundsAndErrors();
    if (gByteBufferFailureCount != 0) {
        std::cerr << gByteBufferFailureCount << " CoreByteBufferTests failure(s)\n";
        std::exit(EXIT_FAILURE);
    }
}
