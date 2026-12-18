#include "playback/game/Audio.h"

#include <limits>

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::game {
namespace {

TEST(AudioBoundaryTest, StopClosesProductionAndCompletionReportsDeliveredFramesOnce) {
    std::vector<AudioChunk>   chunks;
    std::vector<AudioReceipt> receipts;
    fake::ScopedFakeContext   ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto result = audio::startCapture(
        ctx,
        [&](AudioChunk chunk) { chunks.push_back(std::move(chunk)); },
        [&](AudioReceipt receipt) { receipts.push_back(std::move(receipt)); }
    );
    const auto ticket = std::get<Ticket>(result);
    EXPECT_EQ(audio::pendingReceiptCount(ctx), 1u);
    fake::emitAudioChunk(
        ctx,
        {
            1,
            100,
            {48000, 2},
            {0.5f, -0.5f, 1.0f, -1.0f}
    }
    );
    fake::emitAudioChunk(
        ctx,
        {
            2,
            200,
            {48000, 2    },
            {0.25f, 0.75f}
    }
    );
    EXPECT_TRUE(isOk(audio::stopCapture(ctx)));
    EXPECT_TRUE(isOk(audio::stopCapture(ctx)));
    fake::emitAudioChunk(
        ctx,
        {
            3,
            300,
            {48000, 2   },
            {0.0f,  0.0f}
    }
    );
    ASSERT_EQ(chunks.size(), 2u);
    EXPECT_EQ(chunks[0].sequence, 1u);
    EXPECT_EQ(chunks[1].sequence, 2u);
    EXPECT_EQ(chunks[1].timestampNs, 200);
    ASSERT_EQ(chunks[1].interleavedPcm.size(), 2u);
    EXPECT_FLOAT_EQ(chunks[1].interleavedPcm[1], 0.75f);
    EXPECT_TRUE(receipts.empty());
    EXPECT_FALSE(system::isSettled(ctx));
    EXPECT_TRUE(fake::completeNextAudioReceipt(ctx));
    EXPECT_FALSE(fake::completeNextAudioReceipt(ctx));
    EXPECT_TRUE(isOk(audio::drainReceipts(ctx)));
    ASSERT_EQ(receipts.size(), 1u);
    EXPECT_EQ(receipts.front().ticket.generation, ticket.generation);
    EXPECT_EQ(receipts.front().ticket.sequence, ticket.sequence);
    EXPECT_EQ(receipts.front().outcome, TaskOutcome::Executed);
    EXPECT_EQ(receipts.front().error.code, ErrorCode::None);
    EXPECT_EQ(receipts.front().framesDelivered, 3u);
    EXPECT_EQ(audio::pendingReceiptCount(ctx), 0u);
    EXPECT_TRUE(system::isSettled(ctx));
    EXPECT_TRUE(isOk(audio::releaseAudioResources(ctx)));
}

TEST(AudioBoundaryTest, DrainDeliversOneShutdownReceiptPerStoppedCapture) {
    std::vector<AudioReceipt> receipts;
    std::vector<std::size_t>  counts;
    fake::ScopedFakeContext   ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    auto done = [&](AudioReceipt receipt) {
        counts.push_back(audio::pendingReceiptCount(ctx));
        receipts.push_back(std::move(receipt));
    };
    auto       start = [&] { return std::get<Ticket>(audio::startCapture(ctx, [](AudioChunk) {}, done)); };
    const auto first = start();
    ASSERT_TRUE(isOk(audio::stopCapture(ctx)));
    const auto second = start();
    ASSERT_TRUE(isOk(audio::stopCapture(ctx)));
    EXPECT_NE(first.sequence, second.sequence);
    EXPECT_EQ(audio::pendingReceiptCount(ctx), 2u);
    EXPECT_EQ(std::get<Error>(audio::releaseAudioResources(ctx)).code, ErrorCode::Busy);
    EXPECT_TRUE(isOk(audio::drainReceipts(ctx)));
    EXPECT_TRUE(isOk(audio::drainReceipts(ctx)));
    EXPECT_FALSE(fake::completeNextAudioReceipt(ctx));
    ASSERT_EQ(receipts.size(), 2u);
    EXPECT_EQ(receipts[0].ticket.sequence, first.sequence);
    EXPECT_EQ(receipts[1].ticket.sequence, second.sequence);
    EXPECT_EQ(counts[0], 2u);
    EXPECT_EQ(counts[1], 1u);
    for (const auto& receipt : receipts) {
        EXPECT_EQ(receipt.outcome, TaskOutcome::Shutdown);
        EXPECT_EQ(receipt.error.code, ErrorCode::Cancelled);
    }
    EXPECT_EQ(audio::pendingReceiptCount(ctx), 0u);
    EXPECT_TRUE(system::isSettled(ctx));
    EXPECT_TRUE(isOk(audio::releaseAudioResources(ctx)));
}

TEST(AudioBoundaryTest, GainRejectsInvalidValuesAndFlushRestoresOriginalState) {
    fake::ScopedFakeContext ctx;
    const auto              original = fake::activeMasterGain(ctx);
    ASSERT_TRUE(isOk(audio::setMasterGain(ctx, 0.0f)));
    EXPECT_FLOAT_EQ(fake::activeMasterGain(ctx).value(), 0.0f);
    ASSERT_TRUE(isOk(audio::setMasterGain(ctx, 1.25f)));
    using Limits = std::numeric_limits<float>;
    for (float invalid : {Limits::quiet_NaN(), Limits::infinity(), -0.5f}) {
        EXPECT_EQ(std::get<Error>(audio::setMasterGain(ctx, invalid)).code, ErrorCode::InvalidArgument);
        EXPECT_FLOAT_EQ(fake::activeMasterGain(ctx).value(), 1.25f);
    }
    EXPECT_EQ(std::get<Error>(audio::releaseAudioResources(ctx)).code, ErrorCode::Busy);
    EXPECT_TRUE(isOk(audio::flushGainRelease(ctx)));
    EXPECT_EQ(fake::activeMasterGain(ctx), original);
    EXPECT_TRUE(isOk(audio::flushGainRelease(ctx)));
    EXPECT_EQ(fake::activeMasterGain(ctx), original);
    EXPECT_TRUE(isOk(audio::releaseAudioResources(ctx)));
}

TEST(AudioBoundaryTest, SpatialListenerRequiresCapabilityOnlyWhileActive) {
    fake::ScopedFakeContext ctx;
    const AudioListenerData listener{1.5f, 72.0f, -4.0f, true, true};
    fake::setAllCapabilitiesAvailable(ctx, false);
    EXPECT_EQ(std::get<Error>(audio::setListener(ctx, listener)).code, ErrorCode::Unavailable);
    EXPECT_FALSE(fake::replayState(ctx).listener.valid);
    CapabilitySnapshot caps;
    caps.nativeSpatialAudio.available = true;
    fake::setCapabilities(ctx, caps);
    ASSERT_TRUE(isOk(audio::setListener(ctx, listener)));
    const auto saved = fake::replayState(ctx).listener;
    EXPECT_TRUE(saved.valid);
    EXPECT_TRUE(saved.followingRecorder);
    EXPECT_FLOAT_EQ(saved.x, listener.x);
    EXPECT_FLOAT_EQ(saved.y, listener.y);
    EXPECT_FLOAT_EQ(saved.z, listener.z);
    fake::setAllCapabilitiesAvailable(ctx, false);
    ASSERT_TRUE(isOk(audio::setListener(ctx, {})));
    EXPECT_FALSE(fake::replayState(ctx).listener.valid);
}

TEST(AudioBoundaryTest, MemorySoundFailuresLeaveCacheAndTraceUntouchedUntilRetry) {
    fake::ScopedFakeContext ctx;
    MemorySoundPlayRequest  request{
        "bell",
        73,
        true,
        2.0f,
        20.0f,
        0.5f,
        1.25f,
        true,
        false,
         {4, 0, 6}
    };
    fake::setAllCapabilitiesAvailable(ctx, false);
    EXPECT_EQ(std::get<Error>(audio::playMemorySound(ctx, request)).code, ErrorCode::Unavailable);
    CapabilitySnapshot caps;
    caps.memoryAudio.available = true;
    fake::setCapabilities(ctx, caps);
    fake::failNextReplayCall(ctx, "playMemorySound", ErrorCode::Failed, "decode failed");
    const auto failure = std::get<Error>(audio::playMemorySound(ctx, request));
    EXPECT_EQ(failure.code, ErrorCode::Failed);
    EXPECT_EQ(failure.primitive, "playMemorySound");
    EXPECT_EQ(failure.reason, "decode failed");
    EXPECT_EQ(failure.version, system::gameVersion(ctx));
    EXPECT_TRUE(fake::traceMemorySounds(ctx).empty());
    EXPECT_TRUE(fake::replayState(ctx).memorySoundCache.empty());
    ASSERT_TRUE(isOk(audio::playMemorySound(ctx, request)));
    const auto bytes = request.bytes;
    request.bytes.clear();
    EXPECT_EQ(fake::replayState(ctx).memorySoundCache.at(request.contentHash), bytes);
    ASSERT_TRUE(isOk(audio::playMemorySound(ctx, request)));
    ASSERT_TRUE(isOk(audio::clearMemorySoundCache(ctx)));
    EXPECT_TRUE(fake::replayState(ctx).memorySoundCache.empty());
    EXPECT_EQ(std::get<Error>(audio::playMemorySound(ctx, request)).code, ErrorCode::Unavailable);
    const auto sounds = fake::traceMemorySounds(ctx);
    ASSERT_EQ(sounds.size(), 2u);
    EXPECT_EQ(sounds.front().soundName, request.soundName);
    EXPECT_EQ(sounds.front().contentHash, request.contentHash);
    EXPECT_TRUE(sounds.front().is3D);
    EXPECT_FLOAT_EQ(sounds.front().minDistance, request.minDistance);
    EXPECT_FLOAT_EQ(sounds.front().maxDistance, request.maxDistance);
    EXPECT_FLOAT_EQ(sounds.front().volume, request.volume);
    EXPECT_FLOAT_EQ(sounds.front().pitch, request.pitch);
    EXPECT_TRUE(sounds.front().useLegacyMaxDistance);
    EXPECT_FALSE(sounds.front().isTTS);
    EXPECT_EQ(sounds.front().bytes, bytes);
    EXPECT_TRUE(sounds.back().bytes.empty());
}

} // namespace
} // namespace playback::game
