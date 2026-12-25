#include "playback/core/format/ActionRegistry.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "testing/test_framework.h"

namespace playback::core::action {
namespace {

using format::ByteBuffer;
using format::IPlaybackActionSink;
using format::PlaybackChunkReader;
using format::PlaybackChunkWriter;
using format::PlaybackSnapshotContext;

struct TestActionContext final : public IActionContext {
    int         score{0};
    std::string lastError;
    bool        hasFailed{false};

    void fail(std::string error) override {
        hasFailed = true;
        lastError = std::move(error);
    }

    [[nodiscard]] bool failed() const noexcept override { return hasFailed; }
};

struct CustomAlphaHandler final : public IActionHandler {
    std::string actionName;
    int&        hits;

    CustomAlphaHandler(std::string nameValue, int& hitCount) : actionName(std::move(nameValue)), hits(hitCount) {}

    [[nodiscard]] std::string_view name() const noexcept override { return actionName; }

    void handle(IActionContext& ctx, ByteBuffer& data) override {
        static_cast<TestActionContext&>(ctx).score += 100;
        auto const remaining                        = data.view().substr(static_cast<std::size_t>(data.mReadPointer));
        hits                                       += static_cast<int>(remaining.size());
        data.mReadPointer                           = data.getWritePointer();
    }
};

struct CustomResetHandler final : public IActionHandler {
    int& resetCount;
    int& callCount;

    CustomResetHandler(int& resets, int& calls) : resetCount(resets), callCount(calls) {}

    [[nodiscard]] std::string_view name() const noexcept override { return "custom:reset_probe"; }

    void handle(IActionContext& ctx, ByteBuffer& data) override {
        auto const remaining                        = data.view().substr(static_cast<std::size_t>(data.mReadPointer));
        static_cast<TestActionContext&>(ctx).score += static_cast<int>(remaining.size());
        data.mReadPointer                           = data.getWritePointer();
        ++callCount;
    }

    void onReset() override { ++resetCount; }
};

struct CustomMarkerPulseHandler final : public IActionHandler {
    std::string& observedPulse;
    int&         pulseCalls;

    CustomMarkerPulseHandler(std::string& pulse, int& calls) : observedPulse(pulse), pulseCalls(calls) {}

    [[nodiscard]] std::string_view name() const noexcept override { return "custom:marker_pulse"; }

    void handle(IActionContext& ctx, ByteBuffer& data) override {
        (void)ctx;
        auto const remaining = data.view().substr(static_cast<std::size_t>(data.mReadPointer));
        observedPulse.assign(remaining);
        data.mReadPointer = data.getWritePointer();
        ++pulseCalls;
    }
};

struct CustomChunkSink final : public IPlaybackActionSink {
    int                                              snapshotBegins = 0;
    int                                              snapshotEnds   = 0;
    std::vector<PlaybackSnapshotContext>             contexts;
    int                                              nextTicks = 0;
    std::vector<std::pair<std::string, std::string>> unknownActions;

    void onSnapshotBegin() override { ++snapshotBegins; }
    void onSnapshotEnd() override { ++snapshotEnds; }
    void onSnapshotContext(PlaybackSnapshotContext const& ctx) override { contexts.push_back(ctx); }
    void onNextTick() override { ++nextTicks; }
    void onUnknownAction(std::string_view actionName, std::string_view payload) override {
        unknownActions.emplace_back(std::string(actionName), std::string(payload));
    }
};

TEST(ActionRegistryTest, RejectsNullEmptyAndDuplicateRegistrationsAndFindsHandlers) {
    ActionHandlerRegistry registry;
    int                   alphaHits  = 0;
    int                   dupHits    = 0;
    int                   resetCount = 0;
    int                   probeCalls = 0;

    EXPECT_FALSE(registry.registerHandler(nullptr));
    EXPECT_FALSE(registry.registerHandler(std::make_unique<CustomAlphaHandler>("", dupHits)));
    EXPECT_TRUE(registry.registerHandler(std::make_unique<CustomAlphaHandler>("custom:alpha", alphaHits)));
    EXPECT_FALSE(registry.registerHandler(std::make_unique<CustomAlphaHandler>("custom:alpha", dupHits)));
    EXPECT_TRUE(registry.registerHandler(std::make_unique<CustomResetHandler>(resetCount, probeCalls)));

    EXPECT_NE(registry.find("custom:alpha"), nullptr);
    EXPECT_NE(registry.find("custom:reset_probe"), nullptr);
    EXPECT_EQ(registry.find("custom:missing"), nullptr);
    EXPECT_EQ(dupHits, 0);
}

TEST(ActionRegistryTest, InternsAndBindsChunkTableAndDispatchesByNameAndId) {
    ActionHandlerRegistry registry;
    int                   alphaHits  = 0;
    int                   resetCount = 0;
    int                   probeCalls = 0;
    ASSERT_TRUE(registry.registerHandler(std::make_unique<CustomAlphaHandler>("custom:alpha", alphaHits)));
    ASSERT_TRUE(registry.registerHandler(std::make_unique<CustomResetHandler>(resetCount, probeCalls)));

    ChunkActionTable table;
    uint32_t const   idAlpha = table.intern("custom:alpha");
    uint32_t const   idProbe = table.intern("custom:reset_probe");
    uint32_t const   idMiss  = table.intern("custom:missing");
    EXPECT_EQ(idAlpha, 0u);
    EXPECT_EQ(idProbe, 1u);
    EXPECT_EQ(idMiss, 2u);
    EXPECT_EQ(table.intern("custom:alpha"), 0u);
    EXPECT_EQ(table.size(), 3u);

    auto bound = registry.bindTable(table.names());
    EXPECT_EQ(bound.size(), 3u);
    EXPECT_EQ(table.nameAt(idAlpha), "custom:alpha");
    EXPECT_EQ(table.nameAt(idMiss), "custom:missing");
    EXPECT_TRUE(bound.hasHandler(idAlpha));
    EXPECT_TRUE(bound.hasHandler(idProbe));
    EXPECT_FALSE(bound.hasHandler(idMiss));
    EXPECT_FALSE(bound.hasHandler(99u));

    TestActionContext ctx;
    ByteBuffer        alphaBuf(std::string_view("abcd"));
    ByteBuffer        probeBuf(std::string_view("abcd"));
    ByteBuffer        directAlphaBuf(std::string_view("xy"));
    ByteBuffer        missBuf(std::string_view("abcd"));

    EXPECT_TRUE(bound.tryDispatch(idAlpha, ctx, alphaBuf));
    bound.dispatch(idProbe, ctx, probeBuf);
    EXPECT_FALSE(bound.tryDispatch(idMiss, ctx, missBuf));
    EXPECT_FALSE(bound.tryDispatch(99u, ctx, missBuf));
    registry.dispatch("custom:alpha", ctx, directAlphaBuf);

    EXPECT_EQ(ctx.score, 204);
    EXPECT_EQ(alphaHits, 6);
    EXPECT_EQ(probeCalls, 1);
    EXPECT_FALSE(ctx.failed());
}

TEST(ActionRegistryTest, ThrowsOrFailsContextOnUnknownActionDispatch) {
    ActionHandlerRegistry registry;
    ChunkActionTable      table;
    uint32_t const        idMiss = table.intern("custom:missing");
    auto                  bound  = registry.bindTable(table.names());
    ByteBuffer            missBuf(std::string_view("abcd"));

    // Default IActionContext throws on unhandled actions; non-throwing contexts record failure via fail().
    IActionContext throwingCtx;
    bool           threwOnRegistryUnknown = false;
    try {
        registry.dispatch("custom:missing", throwingCtx, missBuf);
    } catch (std::runtime_error const&) {
        threwOnRegistryUnknown = true;
    }
    EXPECT_TRUE(threwOnRegistryUnknown);

    bool threwOnBoundUnknown = false;
    try {
        bound.dispatch(idMiss, throwingCtx, missBuf);
    } catch (std::runtime_error const&) {
        threwOnBoundUnknown = true;
    }
    EXPECT_TRUE(threwOnBoundUnknown);

    TestActionContext registryFailCtx;
    registry.dispatch("custom:missing", registryFailCtx, missBuf);
    EXPECT_TRUE(registryFailCtx.failed());
    EXPECT_FALSE(registryFailCtx.lastError.empty());

    TestActionContext boundFailCtx;
    bound.dispatch(idMiss, boundFailCtx, missBuf);
    EXPECT_TRUE(boundFailCtx.failed());
    EXPECT_FALSE(boundFailCtx.lastError.empty());
}

TEST(ActionRegistryTest, ResetsRegisteredHandlersAndClearsBoundTable) {
    ActionHandlerRegistry registry;
    int                   alphaHits  = 0;
    int                   resetCount = 0;
    int                   probeCalls = 0;
    ASSERT_TRUE(registry.registerHandler(std::make_unique<CustomAlphaHandler>("custom:alpha", alphaHits)));
    ASSERT_TRUE(registry.registerHandler(std::make_unique<CustomResetHandler>(resetCount, probeCalls)));

    ChunkActionTable table;
    uint32_t const   idAlpha = table.intern("custom:alpha");
    auto             bound   = registry.bindTable(table.names());

    registry.resetAll();
    EXPECT_EQ(resetCount, 1);

    bound.clear();
    EXPECT_EQ(bound.size(), 0u);
    EXPECT_FALSE(bound.hasHandler(idAlpha));
}

TEST(ActionRegistryTest, ValidatesAndResetsChunkActionTables) {
    ChunkActionTable table;
    std::string      tableErr;

    EXPECT_FALSE(table.reset({"dup", "dup"}, &tableErr));
    EXPECT_FALSE(tableErr.empty());

    tableErr.clear();
    EXPECT_FALSE(table.reset({""}, &tableErr));
    EXPECT_FALSE(tableErr.empty());

    tableErr.clear();
    EXPECT_TRUE(table.reset({"one", "two"}, &tableErr));
    EXPECT_TRUE(table.contains(0u));
    EXPECT_TRUE(table.contains(1u));
    EXPECT_FALSE(table.contains(2u));
    EXPECT_EQ(table.nameAt(1u), "two");
    EXPECT_TRUE(table.nameAt(99u).empty());

    table.clear();
    EXPECT_EQ(table.size(), 0u);
    EXPECT_FALSE(table.contains(0u));
}

TEST(ActionRegistryTest, DispatchesCustomAndUnknownActionsInSelfDescribingChunks) {
    PlaybackSnapshotContext expectedCtx{};
    expectedCtx.dimensionId   = 0;
    expectedCtx.x             = 12.0f;
    expectedCtx.y             = 64.0f;
    expectedCtx.z             = -4.0f;
    expectedCtx.dimensionName = "minecraft:overworld";

    PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(expectedCtx);
    writer.endSnapshot();

    writer.startAction("custom:marker_pulse");
    writer.stream().write("pulse_payload_123", 17);
    writer.finishAction("custom:marker_pulse");

    writer.startAction("custom:unhandled_future");
    writer.stream().write("future_bytes", 12);
    writer.finishAction("custom:unhandled_future");

    writer.writeNextTick();
    std::string const chunkBytes = writer.popBuffer();

    PlaybackChunkReader reader;
    std::string         observedPulse;
    int                 pulseCalls = 0;
    EXPECT_TRUE(
        reader.actionRegistry().registerHandler(std::make_unique<CustomMarkerPulseHandler>(observedPulse, pulseCalls))
    );

    std::string err;
    ASSERT_TRUE(reader.open(chunkBytes, &err));
    EXPECT_EQ(reader.actionTable().size(), 4u);

    CustomChunkSink sink;
    ASSERT_TRUE(reader.readSnapshot(sink, &err));
    EXPECT_EQ(sink.snapshotBegins, 1);
    EXPECT_EQ(sink.snapshotEnds, 1);
    ASSERT_EQ(sink.contexts.size(), 1u);
    EXPECT_TRUE(sink.contexts[0] == expectedCtx);

    bool reachedEnd = false;
    ASSERT_TRUE(reader.readUntilNextTick(sink, reachedEnd, &err));
    EXPECT_FALSE(reachedEnd);
    EXPECT_EQ(pulseCalls, 1);
    EXPECT_EQ(observedPulse, "pulse_payload_123");
    ASSERT_EQ(sink.unknownActions.size(), 1u);
    EXPECT_EQ(sink.unknownActions[0].first, "custom:unhandled_future");
    EXPECT_EQ(sink.unknownActions[0].second, "future_bytes");
    EXPECT_EQ(sink.nextTicks, 1);
}

} // namespace
} // namespace playback::core::action
