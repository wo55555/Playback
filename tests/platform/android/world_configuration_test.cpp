#include "playback/platform/android/mc/WorldConfiguration.h"

#include "playback/core/format/ByteBuffer.h"
#include "testing/test_framework.h"

#include <limits>

namespace playback::platform::android::mc {
namespace {

using core::format::ByteBuffer;

std::string registry() {
    ByteBuffer out;
    out.writeUnsignedVarInt(2);
    for (auto name : {"minecraft:stone", "test:wand"}) {
        out.writeString(name);
        out.writeByte(1);
        out.writeByte(0);
        out.writeBool(true);
        out.writeVarInt(1);
        out.writeByte(10);
        out.writeString("");
        out.writeByte(3);
        out.writeString("value");
        out.writeVarInt(-51);
        out.writeByte(0);
    }
    return out.mBuffer;
}

void dimension(ByteBuffer& out, std::string_view name, int32_t minY, int32_t maxY) {
    out.writeString(name);
    out.writeVarInt(maxY);
    out.writeVarInt(minY);
    out.writeVarInt(2);
}

std::string custom(int32_t minY = -128, int32_t maxY = 512) {
    ByteBuffer out;
    out.writeUnsignedVarInt(1);
    dimension(out, "test:sky", minY, maxY);
    return out.mBuffer;
}

TEST(WorldConfigurationTest, StoresValidatedPacketsUntilSessionReset) {
    WorldConfigurationStore store;
    ByteBuffer              start;
    start.writeVarInt64(-42);
    start.writeUnsignedVarInt64(456);
    start.writeVarInt(0);
    for (float value : {1.f, 80.f, -3.f, 0.f, 90.f}) start.writeFloat(value);
    ASSERT_TRUE(store.setStartGamePacket(start.view()));
    ASSERT_TRUE(store.setItemRegistryPacket(registry()));
    ASSERT_TRUE(store.setDimensionDataPacket(custom()));
    EXPECT_FALSE(store.setStartGamePacket({}));
    EXPECT_FALSE(store.setStartGamePacket(start.view().substr(0, start.view().size() - 1)));
    EXPECT_FALSE(store.setItemRegistryPacket("\x80"));
    EXPECT_FALSE(store.setDimensionDataPacket(custom(0, 0)));
    EXPECT_EQ(store.startGamePacket(), start.mBuffer);
    EXPECT_EQ(store.itemRegistryPacket(), registry());
    EXPECT_EQ(store.dimensionDataPacket(), custom());
    EXPECT_EQ(store.profiles().size(), 1u);
    store.reset();
    EXPECT_TRUE(store.startGamePacket().empty());
    EXPECT_TRUE(store.itemRegistryPacket().empty());
    EXPECT_TRUE(store.dimensionDataPacket().empty());
    EXPECT_TRUE(store.profiles().empty());
}

TEST(WorldConfigurationTest, RejectsCorruptRegistryWithDiagnostics) {
    auto reject = [](std::string_view bytes) {
        std::string error;
        EXPECT_FALSE(validateItemRegistryPacket(bytes, &error));
        EXPECT_FALSE(error.empty());
    };
    auto bytes = registry();
    for (size_t i = 0; i < bytes.size(); ++i) reject(std::string_view(bytes).substr(0, i));
    reject(bytes + "extra");
    bytes.back() = 99;
    reject(bytes);
    reject(std::string(1, '\0'));
    reject("\xff\xff\xff\xff\x10");
    ByteBuffer count;
    count.writeUnsignedVarInt(262145);
    reject(count.view());
    std::string oversized(32u * 1024u * 1024u + 1, '\0');
    reject(oversized);
    EXPECT_FALSE(validateStartGamePacket(oversized));
}

TEST(WorldConfigurationTest, MapsNamesAndPrefersLiveHeights) {
    ByteBuffer out;
    out.writeUnsignedVarInt(5);
    dimension(out, "test:sky", -128, 512);
    dimension(out, "minecraft:the_end", 0, 256);
    dimension(out, "minecraft:overworld", -64, 384);
    dimension(out, "minecraft:nether", 0, 128);
    dimension(out, "test:caves", -256, 16);
    WorldConfigurationStore store;
    ASSERT_TRUE(store.setDimensionDataPacket(out.view()));
    auto const& profiles = store.profiles();
    ASSERT_EQ(profiles.size(), 5u);
    EXPECT_EQ(profiles[0].dimensionId, 4);
    EXPECT_EQ(profiles[0].generatorType, 2);
    EXPECT_EQ(profiles[1].dimensionId, 2);
    EXPECT_EQ(profiles[2].dimensionId, 0);
    EXPECT_EQ(profiles[3].dimensionId, 1);
    EXPECT_EQ(profiles[4].dimensionId, 3);
    EXPECT_EQ(store.resolveHeightBounds(0).maxY, 384);
    EXPECT_EQ(store.resolveHeightBounds(4).minY, -128);
    EXPECT_TRUE(store.resolveHeightBounds(4).custom);
    EXPECT_EQ(store.resolveHeightBounds(4, std::pair{64, 0}).maxY, 512);
    auto const live = store.resolveHeightBounds(4, std::pair{-16, 128});
    EXPECT_EQ(live.minY, -16);
    EXPECT_EQ(live.maxY, 128);
    EXPECT_FALSE(live.degraded);
    EXPECT_TRUE(store.resolveHeightBounds(50).degraded);
    EXPECT_FALSE(store.resolveHeightBounds(50, std::pair{0, 128}).degraded);
}

TEST(WorldConfigurationTest, RejectsInvalidDimensionData) {
    std::vector<DimensionProfile> profiles;
    auto                          truncated = custom();
    truncated.pop_back();
    for (auto const& bytes :
         {custom(16, 0),
          custom(0, 0),
          custom(-1, 128),
          custom(0, 129),
          custom(-2064, 0),
          custom(0, 2064),
          truncated,
          custom() + "extra"}) {
        std::string error;
        EXPECT_FALSE(parseDimensionDataPacket(bytes, profiles, &error));
        EXPECT_FALSE(error.empty());
        EXPECT_TRUE(profiles.empty());
    }
}

TEST(WorldConfigurationTest, BuildsDimensionSpecificLaunchSpecs) {
    WorldConfigurationStore store;
    ASSERT_TRUE(store.setDimensionDataPacket(custom()));
    game::LaunchWorldRequest request;
    request.worldName        = "Replay";
    request.seed             = -1234567890123LL;
    request.worldTime        = 23000;
    request.networkVersion   = 900;
    request.voidGenerator    = false;
    request.spawnX           = (std::numeric_limits<int32_t>::min)();
    request.spawnY           = 10000;
    request.spawnZ           = (std::numeric_limits<int32_t>::max)();
    int32_t const expected[] = {319, 127, 255, 511};
    for (int32_t id = 0; id < 4; ++id) {
        request.initialDimensionId = id;
        auto const spec            = store.buildReplayWorldSpec(request);
        ASSERT_TRUE(spec.has_value());
        EXPECT_EQ(spec->levelName, request.worldName);
        EXPECT_EQ(spec->spawnX, -30000000);
        EXPECT_EQ(spec->spawnY, expected[id]);
        EXPECT_EQ(spec->spawnZ, 30000000);
        EXPECT_EQ(spec->randomSeed, request.seed);
        EXPECT_EQ(spec->timeOfDay, request.worldTime);
        EXPECT_EQ(spec->networkVersion, request.networkVersion);
        EXPECT_FALSE(spec->useVoidGenerator);
    }
}

TEST(WorldConfigurationTest, RejectsInvalidLaunchInputs) {
    WorldConfigurationStore  store;
    game::LaunchWorldRequest request;
    for (auto name : {"", "   ", "../world", "bad\nname"}) {
        request.worldName = name;
        EXPECT_FALSE(store.buildReplayWorldSpec(request).has_value());
    }
    request.worldName = "Replay";
    for (int id : {-1, 3, 999}) {
        request.initialDimensionId = id;
        EXPECT_FALSE(store.buildReplayWorldSpec(request).has_value());
    }
    request.initialDimensionId = 0;
    request.networkVersion     = -1;
    EXPECT_FALSE(store.buildReplayWorldSpec(request).has_value());
}

} // namespace
} // namespace playback::platform::android::mc
