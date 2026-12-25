#include "playback/game/caps/ActorAccessCap.h"
#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/PersistentWorldCap.h"
#include "playback/game/caps/RenderAudioCap.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/game/caps/TerrainAccessCap.h"
#include "playback/game/caps/WorldTypes.h"

#include "playback/game/PlatformHost.h"

#include <array>
#include <set>
#include <string_view>

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::game {
namespace {

TEST(CapsBoundaryTest, DescriptorsMatchSupportedDomainIndices) {
    constexpr std::array<std::string_view, 7> headers{
        "playback/game/caps/SessionCap.h",
        "playback/game/caps/PacketBridgeCap.h",
        "playback/game/caps/ActorAccessCap.h",
        "playback/game/caps/TerrainAccessCap.h",
        "playback/game/caps/PersistentWorldCap.h",
        "playback/game/caps/CameraPresentationCap.h",
        "playback/game/caps/RenderAudioCap.h",
    };
    ASSERT_EQ(kCapabilityDomains.size(), headers.size());
    std::set<std::string_view> names;
    std::set<std::string_view> paths;
    for (std::size_t i = 0; i < headers.size(); ++i) {
        auto const& entry = kCapabilityDomains[i];
        EXPECT_EQ(entry.domain, static_cast<CapabilityDomain>(i));
        EXPECT_FALSE(entry.name.empty());
        EXPECT_TRUE(names.insert(entry.name).second);
        EXPECT_EQ(entry.header, headers[i]);
        EXPECT_TRUE(paths.insert(entry.header).second);
        EXPECT_TRUE(PlatformHost::supportsDomain(entry.domain));
    }
    EXPECT_FALSE(PlatformHost::supportsDomain(CapabilityDomain::Count));
}

TEST(CapsBoundaryTest, HostReadsCapabilitiesFromItsBoundContext) {
    fake::ScopedFakeContext ctx;
    PlatformHost const      host(ctx.get());
    EXPECT_EQ(&host.context(), &ctx.get());

    CapabilityReport report;
    report.revision     = 37;
    report.gameVersion  = "test-version";
    report.clientTick   = {true, "1", "tick", "ready"};
    report.packetReplay = {false, "2", "replay", "disabled"};
    fake::setCapabilities(ctx, report);

    EXPECT_EQ(host.capabilityBits(), client::capabilityBits(ctx));
    auto const actual   = host.capabilityReport();
    auto const expected = client::capabilities(ctx);
    EXPECT_EQ(actual.revision, expected.revision);
    EXPECT_EQ(actual.gameVersion, expected.gameVersion);
    EXPECT_EQ(capabilityBitsOf(actual), capabilityBitsOf(expected));
    for (auto field : {&CapabilityReport::clientTick, &CapabilityReport::packetReplay}) {
        EXPECT_EQ((actual.*field).version, (expected.*field).version);
        EXPECT_EQ((actual.*field).primitive, (expected.*field).primitive);
        EXPECT_EQ((actual.*field).reason, (expected.*field).reason);
    }
}

} // namespace
} // namespace playback::game
