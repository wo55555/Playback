#include "playback/core/format/AsyncArchiveWriter.h"
#include "playback/core/format/ChunkCacheCodec.h"
#include "playback/core/format/ModDataCodec.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/ReplayArchiveExporter.h"
#include "playback/platform/io/LibzipArchive.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::format {
namespace {

namespace PacketIds = playback::core::protocol::PacketIds;
using playback::core::recording::ReplayArchiveExporter;
using playback::platform::io::LibzipArchive;
using playback::testing::ScopedTempDir;

[[nodiscard]] std::span<uint8_t const> asBytes(std::string_view sv) noexcept {
    return {reinterpret_cast<uint8_t const*>(sv.data()), sv.size()};
}

[[nodiscard]] std::string readBinaryFile(std::filesystem::path const& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        return {};
    }
    auto const size = in.tellg();
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(size), '\0');
    in.seekg(0, std::ios::beg);
    in.read(out.data(), size);
    return out;
}

[[nodiscard]] PlaybackMeta makeSingleChunkMeta(std::string_view name, int totalTicks) {
    PlaybackMeta meta;
    meta.schemaVersion   = PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "async-writer-test-uuid";
    meta.name            = std::string(name);
    meta.worldName       = "AsyncTestWorld";
    meta.totalTicks      = totalTicks;
    meta.gameVersion     = "1.26.60";
    meta.protocolVersion = 2225;
    meta.storageVersion  = 1;
    meta.chunks.insert("chunk_0.bin", PlaybackChunkMeta{totalTicks, false});
    return meta;
}

struct CapturedChunkActions {
    std::vector<SerializedPacket> configPackets;
    std::vector<SerializedPacket> gamePackets;
    std::vector<int32_t>          levelChunkIndices;
    std::vector<int32_t>          subChunkIndices;
    int                           nextTickCount{0};
};

class ChunkActionCollector final : public IPlaybackActionSink {
public:
    explicit ChunkActionCollector(CapturedChunkActions& out) : mOut(out) {}

    void onConfigurationPacket(uint16_t packetId, std::string_view payload) override {
        mOut.configPackets.push_back(SerializedPacket{packetId, std::string(payload)});
    }

    void onGamePacket(uint16_t packetId, std::string_view payload) override {
        mOut.gamePackets.push_back(SerializedPacket{packetId, std::string(payload)});
    }

    void onLevelChunkCached(int32_t cacheIndex) override { mOut.levelChunkIndices.push_back(cacheIndex); }

    void onSubChunkCached(int32_t cacheIndex) override { mOut.subChunkIndices.push_back(cacheIndex); }

    void onNextTick() override { ++mOut.nextTickCount; }

private:
    CapturedChunkActions& mOut;
};

TEST(AsyncArchiveWriterTest, DeduplicatesUnifiedChunkCacheAndIsolatesPayloadTypes) {
    ScopedTempDir               temp("async_writer_unified");
    std::filesystem::path const stagingDir = temp.child("staging");

    AsyncArchiveWriter writer(stagingDir);
    EXPECT_TRUE(writer.isRunning());
    EXPECT_EQ(writer.recordPath(), stagingDir);
    EXPECT_FALSE(writer.hasError());
    ASSERT_TRUE(writer.submit([](PlaybackChunkWriter& chunkWriter) {
        chunkWriter.startSnapshot();
        chunkWriter.endSnapshot();
    }));

    ASSERT_TRUE(writer.writeConfigurationPackets({
        SerializedPacket{PacketIds::StartGame,         "start_game_payload"    },
        SerializedPacket{PacketIds::ResourcePacksInfo, "resource_packs_payload"},
    }));

    std::string const sharedBytes = "identical_chunk_payload_bytes";
    ASSERT_TRUE(writer.writeGamePackets({
        SerializedPacket{PacketIds::SetTime,        "set_time_payload"},
        SerializedPacket{PacketIds::FullChunkData,  sharedBytes       },
        SerializedPacket{PacketIds::FullChunkData,  sharedBytes       },
        SerializedPacket{PacketIds::SubChunkPacket, sharedBytes       },
        SerializedPacket{PacketIds::SubChunkPacket, sharedBytes       },
        SerializedPacket{PacketIds::SubChunkPacket, "subchunk_unique" },
    }));

    ASSERT_TRUE(writer.writePersistentChunks({
        sharedBytes,
        sharedBytes,
        "persistent_unique",
    }));

    ASSERT_TRUE(writer.submit([](PlaybackChunkWriter& chunkWriter) { chunkWriter.writeNextTick(); }));
    ASSERT_TRUE(writer.writeReplayChunk("chunk_0.bin", makeSingleChunkMeta("UnifiedCacheTest", 1).toJson()));

    std::filesystem::path const finishedPath = writer.finish();
    EXPECT_EQ(finishedPath, stagingDir);
    EXPECT_FALSE(writer.isRunning());
    EXPECT_FALSE(writer.hasError()) << writer.error().value_or("");

    EXPECT_TRUE(std::filesystem::is_regular_file(stagingDir / "chunk_0.bin"));
    EXPECT_TRUE(std::filesystem::is_regular_file(stagingDir / "metadata.json"));
    EXPECT_TRUE(std::filesystem::is_regular_file(stagingDir / "level_chunk_caches" / "0.bin"));
    EXPECT_FALSE(std::filesystem::exists(stagingDir / "sub_chunk_caches"));

    std::string const cacheBytes = readBinaryFile(stagingDir / "level_chunk_caches" / "0.bin");
    ASSERT_FALSE(cacheBytes.empty());
    std::vector<std::string> cachedPayloads;
    ASSERT_TRUE(decodeChunkCache(
        std::span<uint8_t const>(reinterpret_cast<uint8_t const*>(cacheBytes.data()), cacheBytes.size()),
        cachedPayloads
    ));
    // Expect 5 entries: FullChunk(shared), SubChunk(shared), SubChunk(unique), Persistent(shared), Persistent(unique).
    ASSERT_EQ(cachedPayloads.size(), 5u);
    EXPECT_EQ(cachedPayloads[0], sharedBytes);
    EXPECT_EQ(cachedPayloads[1], sharedBytes);
    EXPECT_EQ(cachedPayloads[2], "subchunk_unique");
    EXPECT_EQ(cachedPayloads[3], sharedBytes);
    EXPECT_EQ(cachedPayloads[4], "persistent_unique");

    std::string const   chunkBytes = readBinaryFile(stagingDir / "chunk_0.bin");
    PlaybackChunkReader chunkReader;
    std::string         err;
    ASSERT_TRUE(chunkReader.open(chunkBytes, &err)) << err;

    CapturedChunkActions captured;
    ChunkActionCollector collector(captured);
    bool                 reachedEnd = false;
    ASSERT_TRUE(chunkReader.readUntilNextTick(collector, reachedEnd, &err)) << err;

    ASSERT_EQ(captured.configPackets.size(), 2u);
    EXPECT_EQ(captured.configPackets[0].packetId, PacketIds::StartGame);
    EXPECT_EQ(captured.configPackets[0].payload, "start_game_payload");
    EXPECT_EQ(captured.configPackets[1].packetId, PacketIds::ResourcePacksInfo);
    EXPECT_EQ(captured.configPackets[1].payload, "resource_packs_payload");

    ASSERT_EQ(captured.gamePackets.size(), 1u);
    EXPECT_EQ(captured.gamePackets[0].packetId, PacketIds::SetTime);
    EXPECT_EQ(captured.gamePackets[0].payload, "set_time_payload");

    ASSERT_EQ(captured.levelChunkIndices.size(), 2u);
    EXPECT_EQ(captured.levelChunkIndices[0], 0);
    EXPECT_EQ(captured.levelChunkIndices[1], 0);

    ASSERT_EQ(captured.subChunkIndices.size(), 3u);
    EXPECT_EQ(captured.subChunkIndices[0], 1);
    EXPECT_EQ(captured.subChunkIndices[1], 1);
    EXPECT_EQ(captured.subChunkIndices[2], 2);
    EXPECT_EQ(captured.nextTickCount, 1);
}

// An empty payload is a packet whose native object was gone. It writes no action and takes no cache index, including
// across the 10000-entry slice boundary, so the packet after it lands in the next slice at index 10000.
TEST(AsyncArchiveWriterTest, SkipsEmptyGamePacketWithoutConsumingCacheSlice) {
    ScopedTempDir               temp("async_writer_skip_empty");
    std::filesystem::path const stagingDir = temp.child("staging");

    AsyncArchiveWriter writer(stagingDir);
    ASSERT_TRUE(writer.isRunning());
    ASSERT_TRUE(writer.submit([](PlaybackChunkWriter& chunkWriter) {
        chunkWriter.startSnapshot();
        chunkWriter.endSnapshot();
    }));

    std::vector<SerializedPacket> first;
    first.reserve(static_cast<std::size_t>(kAsyncChunkCacheSliceSize) + 1u);
    for (int32_t index = 0; index < kAsyncChunkCacheSliceSize - 1; ++index) {
        first.push_back(SerializedPacket{PacketIds::FullChunkData, "slice0_" + std::to_string(index)});
    }
    first.push_back(SerializedPacket{PacketIds::FullChunkData, {}});
    first.push_back(SerializedPacket{PacketIds::FullChunkData, "last_of_slice_0"});
    ASSERT_TRUE(writer.writeGamePackets(std::move(first)));

    ASSERT_TRUE(writer.writeGamePackets({
        SerializedPacket{PacketIds::SubChunkPacket, {}                    },
        SerializedPacket{PacketIds::FullChunkData,  "first_of_slice_1"    },
        SerializedPacket{PacketIds::UpdateBlock,    {}                    },
        SerializedPacket{PacketIds::UpdateBlock,    "update_after_skipped"},
    }));

    ASSERT_TRUE(writer.submit([](PlaybackChunkWriter& chunkWriter) { chunkWriter.writeNextTick(); }));
    ASSERT_TRUE(writer.writeReplayChunk("chunk_0.bin", makeSingleChunkMeta("SkipEmpty", 1).toJson()));

    std::filesystem::path const finishedPath = writer.finish();
    EXPECT_EQ(finishedPath, stagingDir);
    EXPECT_FALSE(writer.hasError()) << writer.error().value_or("");

    EXPECT_TRUE(std::filesystem::is_regular_file(stagingDir / "level_chunk_caches" / "0.bin"));
    EXPECT_TRUE(std::filesystem::is_regular_file(stagingDir / "level_chunk_caches" / "1.bin"));
    EXPECT_FALSE(std::filesystem::exists(stagingDir / "level_chunk_caches" / "2.bin"));

    auto const decodeSlice = [](std::filesystem::path const& path) {
        std::string const        bytes = readBinaryFile(path);
        std::vector<std::string> payloads;
        EXPECT_TRUE(decodeChunkCache(
            std::span<uint8_t const>(reinterpret_cast<uint8_t const*>(bytes.data()), bytes.size()),
            payloads
        ));
        return payloads;
    };

    std::vector<std::string> const slice0 = decodeSlice(stagingDir / "level_chunk_caches" / "0.bin");
    ASSERT_EQ(slice0.size(), static_cast<std::size_t>(kAsyncChunkCacheSliceSize));
    EXPECT_EQ(slice0.back(), "last_of_slice_0");
    EXPECT_TRUE(std::none_of(slice0.begin(), slice0.end(), [](std::string const& payload) { return payload.empty(); }));

    std::vector<std::string> const slice1 = decodeSlice(stagingDir / "level_chunk_caches" / "1.bin");
    ASSERT_EQ(slice1.size(), 1u);
    EXPECT_EQ(slice1.front(), "first_of_slice_1");

    std::string const   chunkBytes = readBinaryFile(stagingDir / "chunk_0.bin");
    PlaybackChunkReader chunkReader;
    std::string         err;
    ASSERT_TRUE(chunkReader.open(chunkBytes, &err)) << err;

    CapturedChunkActions captured;
    ChunkActionCollector collector(captured);
    bool                 reachedEnd = false;
    ASSERT_TRUE(chunkReader.readUntilNextTick(collector, reachedEnd, &err)) << err;

    ASSERT_EQ(captured.gamePackets.size(), 1u);
    EXPECT_EQ(captured.gamePackets[0].packetId, PacketIds::UpdateBlock);
    EXPECT_EQ(captured.gamePackets[0].payload, "update_after_skipped");

    ASSERT_EQ(captured.levelChunkIndices.size(), static_cast<std::size_t>(kAsyncChunkCacheSliceSize) + 1u);
    EXPECT_EQ(captured.levelChunkIndices[kAsyncChunkCacheSliceSize - 1], kAsyncChunkCacheSliceSize - 1);
    EXPECT_EQ(captured.levelChunkIndices.back(), kAsyncChunkCacheSliceSize);
    EXPECT_TRUE(captured.subChunkIndices.empty());
}

TEST(AsyncArchiveWriterTest, WritesMemorySoundsModDataAndPersistentUpdates) {
    ScopedTempDir               temp("async_writer_extras");
    std::filesystem::path const stagingDir = temp.child("staging");

    AsyncArchiveWriter writer(stagingDir);
    ASSERT_TRUE(writer.isRunning());
    ASSERT_TRUE(writer.submit([](PlaybackChunkWriter& chunkWriter) {
        chunkWriter.startSnapshot();
        chunkWriter.endSnapshot();
    }));

    uint64_t const hashA = 0x1234567890ABCDEFULL;
    uint64_t const hashB = 0xFEDCBA0987654321ULL;
    ASSERT_TRUE(writer.writeMemorySounds({
        AsyncArchiveWriter::
            MemorySoundEvent{hashA, "sound.alpha", true,  2.0f, 16.0f, 0.9f, 1.0f, false, false, "pcm_a"},
        AsyncArchiveWriter::MemorySoundEvent{hashA, "sound.alpha", false, 0.0f, 0.0f,  0.5f, 1.2f, true,  true,  "pcm_a"},
        AsyncArchiveWriter::MemorySoundEvent{hashB, "sound.beta",  true,  1.0f, 32.0f, 1.0f, 0.8f, false, false, "pcm_b"},
    }));

    ASSERT_TRUE(writer.writeModData(
        {
            ModChannelDictEntry{1u, 0u, 2u, "mod:state"}
    },
        {ModDataEntry{1u, true, 42, {0x01, 0x02, 0x03}}}
    ));

    PersistentBlockUpdates blockUpdates;
    blockUpdates.dimensionId = 0;
    blockUpdates.entries.push_back(PersistentBlockUpdateEntry{10, 64, -5, 0u, "block_nbt"});
    ASSERT_TRUE(writer.writePersistentBlockUpdates(std::move(blockUpdates)));

    PersistentItemUpdates itemUpdates;
    itemUpdates.entries.push_back(
        PersistentItemUpdateEntry{42, 42ULL, PersistentItemSlotKind::MainHand, true, "item_nbt"}
    );
    ASSERT_TRUE(writer.writePersistentItemUpdates(std::move(itemUpdates)));

    ASSERT_TRUE(writer.writeReplayChunk("chunk_0.bin", makeSingleChunkMeta("ExtrasTest", 1).toJson()));

    std::filesystem::path const finishedPath = writer.finish();
    EXPECT_EQ(finishedPath, stagingDir);
    EXPECT_FALSE(writer.hasError()) << writer.error().value_or("");
    EXPECT_FALSE(writer.isRunning());

    std::filesystem::path const soundA = stagingDir / "sounds" / "1234567890abcdef.bin";
    std::filesystem::path const soundB = stagingDir / "sounds" / "fedcba0987654321.bin";
    EXPECT_TRUE(std::filesystem::is_regular_file(soundA));
    EXPECT_TRUE(std::filesystem::is_regular_file(soundB));
    EXPECT_EQ(readBinaryFile(soundA), "pcm_a");
    EXPECT_EQ(readBinaryFile(soundB), "pcm_b");

    std::string const   chunkBytes = readBinaryFile(stagingDir / "chunk_0.bin");
    PlaybackChunkReader chunkReader;
    std::string         err;
    ASSERT_TRUE(chunkReader.open(chunkBytes, &err)) << err;

    struct CapturedExtras {
        int                                     unknownActionCount{0};
        std::vector<MemorySoundRecord>          memorySounds;
        int                                     modChannelDictBatches{0};
        std::vector<ModChannelDictEntry>        modChannelDict;
        int                                     modStateBaselineBatches{0};
        std::vector<ModDataEntry>               modStateBaselines;
        std::vector<ModDataEntry>               modDataEntries;
        std::vector<int32_t>                    persistentChunkCachedIndices;
        std::vector<PersistentBlockUpdateEntry> persistentBlockUpdates;
        std::vector<PersistentItemUpdateEntry>  persistentItemUpdates;
    } captured;

    class ExtrasCollectorSink final : public IPlaybackActionSink {
    public:
        explicit ExtrasCollectorSink(CapturedExtras& out) : mOut(out) {}

        void onMemorySound(MemorySoundRecord const& record) override { mOut.memorySounds.push_back(record); }

        void onModChannelDict(std::span<ModChannelDictEntry const> entries) override {
            ++mOut.modChannelDictBatches;
            mOut.modChannelDict.insert(mOut.modChannelDict.end(), entries.begin(), entries.end());
        }

        void onModStateBaseline(std::span<ModDataEntry const> entries) override {
            ++mOut.modStateBaselineBatches;
            mOut.modStateBaselines.insert(mOut.modStateBaselines.end(), entries.begin(), entries.end());
        }

        void onModData(ModDataEntry const& entry) override { mOut.modDataEntries.push_back(entry); }

        void onPersistentChunkCached(int32_t cacheIndex) override {
            mOut.persistentChunkCachedIndices.push_back(cacheIndex);
        }

        void onPersistentBlockUpdate(PersistentBlockUpdateEntry const& entry) override {
            mOut.persistentBlockUpdates.push_back(entry);
        }

        void onPersistentItemUpdate(PersistentItemUpdateEntry const& entry) override {
            mOut.persistentItemUpdates.push_back(entry);
        }

        void onUnknownAction(std::string_view, std::string_view) override { ++mOut.unknownActionCount; }

    private:
        CapturedExtras& mOut;
    } collectorSink(captured);

    bool reachedEnd = false;
    ASSERT_TRUE(chunkReader.readUntilNextTick(collectorSink, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    EXPECT_EQ(captured.unknownActionCount, 0);

    ASSERT_EQ(captured.memorySounds.size(), 3u);
    EXPECT_EQ(captured.memorySounds[0].contentHash, hashA);
    EXPECT_EQ(captured.memorySounds[0].soundName, "sound.alpha");
    EXPECT_TRUE(captured.memorySounds[0].is3D);
    EXPECT_NEAR(captured.memorySounds[0].minDistance, 2.0f, 1e-6f);
    EXPECT_NEAR(captured.memorySounds[0].maxDistance, 16.0f, 1e-6f);
    EXPECT_NEAR(captured.memorySounds[0].volume, 0.9f, 1e-6f);
    EXPECT_NEAR(captured.memorySounds[0].pitch, 1.0f, 1e-6f);
    EXPECT_FALSE(captured.memorySounds[0].useLegacyMaxDistance);
    EXPECT_FALSE(captured.memorySounds[0].isTTS);

    EXPECT_EQ(captured.memorySounds[1].contentHash, hashA);
    EXPECT_EQ(captured.memorySounds[1].soundName, "sound.alpha");
    EXPECT_FALSE(captured.memorySounds[1].is3D);
    EXPECT_NEAR(captured.memorySounds[1].volume, 0.5f, 1e-6f);
    EXPECT_NEAR(captured.memorySounds[1].pitch, 1.2f, 1e-6f);
    EXPECT_TRUE(captured.memorySounds[1].useLegacyMaxDistance);
    EXPECT_TRUE(captured.memorySounds[1].isTTS);

    EXPECT_EQ(captured.memorySounds[2].contentHash, hashB);
    EXPECT_EQ(captured.memorySounds[2].soundName, "sound.beta");
    EXPECT_TRUE(captured.memorySounds[2].is3D);
    EXPECT_NEAR(captured.memorySounds[2].minDistance, 1.0f, 1e-6f);
    EXPECT_NEAR(captured.memorySounds[2].maxDistance, 32.0f, 1e-6f);
    EXPECT_NEAR(captured.memorySounds[2].volume, 1.0f, 1e-6f);
    EXPECT_NEAR(captured.memorySounds[2].pitch, 0.8f, 1e-6f);
    EXPECT_FALSE(captured.memorySounds[2].useLegacyMaxDistance);
    EXPECT_FALSE(captured.memorySounds[2].isTTS);

    EXPECT_EQ(captured.modChannelDictBatches, 1);
    ASSERT_EQ(captured.modChannelDict.size(), 1u);
    EXPECT_EQ(captured.modChannelDict[0].channelId, 1u);
    EXPECT_EQ(captured.modChannelDict[0].kind, 0u);
    EXPECT_EQ(captured.modChannelDict[0].version, 2u);
    EXPECT_EQ(captured.modChannelDict[0].name, "mod:state");

    EXPECT_EQ(captured.modStateBaselineBatches, 0);
    EXPECT_TRUE(captured.modStateBaselines.empty());

    ASSERT_EQ(captured.modDataEntries.size(), 1u);
    EXPECT_EQ(captured.modDataEntries[0].channelId, 1u);
    EXPECT_TRUE(captured.modDataEntries[0].isLocalPlayer);
    EXPECT_EQ(captured.modDataEntries[0].actorRuntimeId, 42);
    EXPECT_EQ(captured.modDataEntries[0].payload, (std::vector<uint8_t>{0x01, 0x02, 0x03}));

    EXPECT_TRUE(captured.persistentChunkCachedIndices.empty());

    ASSERT_EQ(captured.persistentBlockUpdates.size(), 1u);
    EXPECT_EQ(captured.persistentBlockUpdates[0].x, 10);
    EXPECT_EQ(captured.persistentBlockUpdates[0].y, 64);
    EXPECT_EQ(captured.persistentBlockUpdates[0].z, -5);
    EXPECT_EQ(captured.persistentBlockUpdates[0].layer, 0u);
    EXPECT_EQ(captured.persistentBlockUpdates[0].blockNbt, "block_nbt");

    ASSERT_EQ(captured.persistentItemUpdates.size(), 1u);
    EXPECT_EQ(captured.persistentItemUpdates[0].actorUniqueId, 42);
    EXPECT_EQ(captured.persistentItemUpdates[0].actorRuntimeId, 42ULL);
    EXPECT_EQ(captured.persistentItemUpdates[0].slot, PersistentItemSlotKind::MainHand);
    EXPECT_TRUE(captured.persistentItemUpdates[0].wasNonEmpty);
    EXPECT_EQ(captured.persistentItemUpdates[0].itemNbt, "item_nbt");

    ASSERT_TRUE(chunkReader.readUntilNextTick(collectorSink, reachedEnd, &err)) << err;
    EXPECT_TRUE(reachedEnd);
}

TEST(AsyncArchiveWriterTest, FailedFinishPreservesCommittedFilesUnlessExplicitlyCancelled) {
    ScopedTempDir temp("async_writer_failed_finish");
    auto const    metadata = makeSingleChunkMeta("Committed", 1).toJson();
    for (bool cancel : {false, true}) {
        auto const  staging = temp.child(cancel ? "discard" : "recover");
        std::string committed;
        {
            AsyncArchiveWriter writer(staging);
            // Block the final cache flush without interfering with the earlier chunk commit.
            ASSERT_TRUE(std::filesystem::create_directories(staging / "level_chunk_caches" / "0.bin"));
            ASSERT_TRUE(writer.submit([](PlaybackChunkWriter& chunk) {
                chunk.startSnapshot();
                chunk.endSnapshot();
                chunk.writeNextTick();
            }));
            ASSERT_TRUE(writer.writeReplayChunk("chunk_0.bin", metadata));
            ASSERT_TRUE(writer.writePersistentChunks({"pending"}));
            ASSERT_TRUE(writer.finish().empty());
            ASSERT_TRUE(writer.hasError());
            committed = readBinaryFile(staging / "chunk_0.bin");
            ASSERT_FALSE(committed.empty());
            ASSERT_EQ(readBinaryFile(staging / "metadata.json"), metadata);
            if (cancel) {
                writer.cancel();
                EXPECT_FALSE(std::filesystem::exists(staging));
            }
        }
        if (!cancel) {
            EXPECT_EQ(readBinaryFile(staging / "chunk_0.bin"), committed);
            EXPECT_EQ(readBinaryFile(staging / "metadata.json"), metadata);
        }
    }
}

TEST(AsyncArchiveWriterTest, CancelStopsWorkerAndDeletesStagingDirectory) {
    ScopedTempDir               temp("async_writer_cancel");
    std::filesystem::path const stagingDir = temp.child("staging_to_cancel");

    AsyncArchiveWriter writer(stagingDir);
    ASSERT_TRUE(writer.isRunning());
    EXPECT_TRUE(std::filesystem::exists(stagingDir));

    ASSERT_TRUE(writer.writeGamePackets({
        SerializedPacket{PacketIds::SetTime, "pending_packet"},
    }));
    writer.cancel();

    EXPECT_FALSE(writer.isRunning());
    EXPECT_FALSE(writer.hasError()) << writer.error().value_or("");
    EXPECT_TRUE(writer.recordPath().empty());
    EXPECT_FALSE(std::filesystem::exists(stagingDir));
}

TEST(AsyncArchiveWriterTest, ExportsStagedDirectoryAndReadsBackViaArchiveReader) {
    ScopedTempDir               temp("async_writer_export");
    std::filesystem::path const stagingDir = temp.child("staging");
    std::filesystem::path const outputZip  = temp.child("exported.playback");

    AsyncArchiveWriter writer(stagingDir);
    ASSERT_TRUE(writer.isRunning());
    ASSERT_TRUE(writer.submit([](PlaybackChunkWriter& chunkWriter) {
        chunkWriter.startSnapshot();
        chunkWriter.endSnapshot();
    }));

    ASSERT_TRUE(writer.writeConfigurationPackets({
        SerializedPacket{PacketIds::StartGame,    "cfg_start_game"   },
        SerializedPacket{PacketIds::CraftingData, "cfg_crafting_data"},
    }));
    ASSERT_TRUE(writer.writeGamePackets({
        SerializedPacket{PacketIds::FullChunkData,  "full_chunk_0_bytes"},
        SerializedPacket{PacketIds::SubChunkPacket, "sub_chunk_0_bytes" },
        SerializedPacket{PacketIds::SetTime,        "normal_set_time"   },
    }));
    ASSERT_TRUE(writer.submit([](PlaybackChunkWriter& chunkWriter) { chunkWriter.writeNextTick(); }));
    ASSERT_TRUE(writer.writeReplayChunk("chunk_0.bin", makeSingleChunkMeta("StagedRoundtrip", 1).toJson()));

    std::filesystem::path const finishedDir = writer.finish();
    ASSERT_EQ(finishedDir, stagingDir);
    ASSERT_FALSE(writer.hasError()) << writer.error().value_or("");

    ASSERT_TRUE(ReplayArchiveExporter::exportReplay(stagingDir, outputZip, "Exported Async Replay"));
    ASSERT_TRUE(std::filesystem::is_regular_file(outputZip));

    LibzipArchive         zip;
    PlaybackArchiveReader reader;
    std::string           err;
    ASSERT_TRUE(reader.open(zip, outputZip, &err)) << err;
    EXPECT_EQ(reader.meta().name, "Exported Async Replay");
    EXPECT_EQ(reader.meta().protocolVersion, 2225);
    EXPECT_EQ(reader.meta().storageVersion, 1);
    EXPECT_EQ(reader.totalTicks(), 1);

    ReplayTickBatch batch;
    bool            reachedEnd = false;
    ASSERT_TRUE(reader.readNextTick(batch, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    EXPECT_EQ(batch.tickIndex, 0);
    ASSERT_EQ(batch.packets.size(), 5u);

    EXPECT_EQ(batch.packets[0].packetId, PacketIds::StartGame);
    EXPECT_EQ(batch.packets[0].payload, "cfg_start_game");
    EXPECT_EQ(batch.packets[1].packetId, PacketIds::CraftingData);
    EXPECT_EQ(batch.packets[1].payload, "cfg_crafting_data");
    EXPECT_EQ(batch.packets[2].packetId, PacketIds::FullChunkData);
    EXPECT_EQ(batch.packets[2].payload, "full_chunk_0_bytes");
    EXPECT_EQ(batch.packets[3].packetId, PacketIds::SubChunkPacket);
    EXPECT_EQ(batch.packets[3].payload, "sub_chunk_0_bytes");
    EXPECT_EQ(batch.packets[4].packetId, PacketIds::SetTime);
    EXPECT_EQ(batch.packets[4].payload, "normal_set_time");
}

TEST(ChunkCacheCodecTest, WriterSplitsAtRawByteLimitIncludingLengthPrefixes) {
    static_assert(kMaxCacheShardRawBytes == 256u * 1024u * 1024u);
    constexpr size_t       byteLimit = 12;
    testing::ScopedTempDir dir;
    AsyncArchiveWriter     writer(dir.path(), byteLimit);
    ASSERT_TRUE(writer.writePersistentChunks({"abc", "x", "abc", "12345678", "z"}));
    ASSERT_EQ(writer.finish(), dir.path());

    auto const                                  cacheDir = dir.child("level_chunk_caches");
    std::vector<std::vector<std::string>> const expected{
        {"abc", "x"},
        {"12345678"},
        {"z"}
    };
    for (size_t i = 0; i < expected.size(); ++i) {
        std::ifstream file(cacheDir / (std::to_string(i) + ".bin"), std::ios::binary);
        ASSERT_TRUE(file.is_open());
        std::string              compressed{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        std::vector<std::string> decoded;
        ASSERT_TRUE(decodeChunkCache(asBytes(compressed), decoded, byteLimit));
        EXPECT_EQ(decoded, expected[i]);
    }
    EXPECT_FALSE(std::filesystem::exists(cacheDir / "3.bin"));
}

TEST(ChunkCacheCodecTest, WriterRejectsSingleEntryExceedingRawByteLimit) {
    testing::ScopedTempDir dir;
    AsyncArchiveWriter     writer(dir.path(), 8);
    ASSERT_TRUE(writer.writePersistentChunks({"12345"}));
    EXPECT_TRUE(writer.finish().empty());
    EXPECT_TRUE(writer.hasError());
    EXPECT_FALSE(std::filesystem::exists(dir.child("level_chunk_caches/0.bin")));
}

} // namespace
} // namespace playback::core::format
