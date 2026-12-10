#include "playback/platform/android/runtime/EntityComponentProbe.h"

#include <cstdint>
#include <cstring>
#include <limits>
#include <unordered_map>
#include <vector>

#include "testing/test_framework.h"

namespace playback::platform::android {
namespace {

constexpr uint32_t kTypeId     = kDimensionTypeComponentId;
constexpr uint32_t kEntityId   = 0x00001234u;
constexpr uint32_t kPageIndex  = (kEntityId >> 11) & 0x7Fu;
constexpr uint32_t kPageOffset = kEntityId & 0x7FFu;
constexpr uint32_t kDenseSlot  = 7u;
constexpr uint32_t kDimension  = 3u;

// Packed the way the getter consumes it: top 14 bits are the entity version, low bits the slot.
constexpr uint32_t packedSlot(uint32_t entityId, uint32_t denseSlot) {
    return (entityId & 0xFFFC0000u) | (denseSlot & 0x7Fu);
}

class MemoryImage {
public:
    explicit MemoryImage(bool failReads = false) : mFailReads(failReads) {}

    uintptr_t alloc(size_t bytes, size_t align = 8) {
        uintptr_t const base = (mNext + (align - 1u)) & ~(align - 1u);
        mNext                = base + bytes;
        mBytes[base]         = std::vector<uint8_t>(bytes, 0);
        return base;
    }

    void poke64(uintptr_t address, uint64_t value) { poke(address, &value, sizeof(value)); }
    void poke32(uintptr_t address, uint32_t value) { poke(address, &value, sizeof(value)); }

    [[nodiscard]] bool read(uintptr_t address, size_t bytes, void* out) const {
        if (mFailReads || out == nullptr || bytes == 0) return false;
        auto const it = mBytes.find(blockBase(address));
        if (it == mBytes.end()) return false;
        size_t const offset = static_cast<size_t>(address - it->first);
        if (offset + bytes > it->second.size()) return false;
        std::memcpy(out, it->second.data() + offset, bytes);
        return true;
    }

    // Drops one allocation so a later read of it fails the way process_vm_readv would.
    void drop(uintptr_t address) { mBytes.erase(blockBase(address)); }

private:
    [[nodiscard]] uintptr_t blockBase(uintptr_t address) const {
        uintptr_t best = 0;
        for (auto const& [base, bytes] : mBytes) {
            if (base <= address && address < base + bytes.size() && base >= best) best = base;
        }
        return best;
    }

    void poke(uintptr_t address, void const* value, size_t bytes) {
        auto&        block  = mBytes[blockBase(address)];
        size_t const offset = static_cast<size_t>(address - blockBase(address));
        std::memcpy(block.data() + offset, value, bytes);
    }

    bool                                                mFailReads;
    uintptr_t                                           mNext{0x10000};
    std::unordered_map<uintptr_t, std::vector<uint8_t>> mBytes;
};

// Addresses of the image the getter walks, so a case can break exactly one hop.
struct Layout {
    MemoryImage image;
    uintptr_t   entityContext{0};
    uintptr_t   registry{0};
    uintptr_t   buckets{0};
    uintptr_t   node{0};
    uintptr_t   collided{0};
    uintptr_t   tombstone{0};
    uintptr_t   pool{0};
    uintptr_t   pages{0};
    uintptr_t   page{0};
    uintptr_t   dense{0};
    uintptr_t   group{0};
};

// reg+0x38/+0x40 bucket span, +0x50 node table, +0x58 end sentinel.
// node+0 next index, +8 type id, +0x10 pool. pool+8/+0x10 page span, +0x50 dense table.
// dense[((raw >> 4) & 0x3ff8)] is a group pointer; group[(raw & 0x7f)*4] is the value.
Layout makeReady() {
    Layout       layout;
    MemoryImage& mem = layout.image;

    layout.entityContext = mem.alloc(0x20);
    layout.registry      = mem.alloc(0x60);
    layout.buckets       = mem.alloc(16);
    layout.node          = mem.alloc(64);
    layout.tombstone     = mem.alloc(32);
    layout.pool          = mem.alloc(0x58);
    layout.pages         = mem.alloc((static_cast<size_t>(kPageIndex) + 1u) * 8u);
    layout.page          = mem.alloc(0x800 * 4u);
    layout.dense         = mem.alloc(0x8);
    layout.group         = mem.alloc((kDenseSlot + 1u) * 4u);

    uint64_t const nodeIndex = 0;
    mem.poke64(layout.entityContext + 0x10u, layout.registry);
    mem.poke32(layout.entityContext + 0x18u, kEntityId);
    mem.poke64(layout.registry + 0x38u, layout.buckets);
    mem.poke64(layout.registry + 0x40u, layout.buckets + 16u);
    mem.poke64(layout.registry + 0x50u, layout.node);
    mem.poke64(layout.registry + 0x58u, layout.tombstone);
    mem.poke64(layout.buckets, nodeIndex);
    mem.poke64(layout.node + 0u, kEnttNullNode);
    mem.poke32(layout.node + 8u, kTypeId);
    mem.poke64(layout.node + 0x10u, layout.pool);
    mem.poke64(layout.pool + 8u, layout.pages);
    mem.poke64(layout.pool + 0x10u, layout.pages + (static_cast<uintptr_t>(kPageIndex) + 1u) * 8u);
    mem.poke64(layout.pool + 0x50u, layout.dense);
    mem.poke64(layout.pages + static_cast<uintptr_t>(kPageIndex) * 8u, layout.page);
    mem.poke32(layout.page + kPageOffset * 4u, packedSlot(kEntityId, kDenseSlot));
    mem.poke64(
        layout.dense + ((static_cast<uint64_t>(packedSlot(kEntityId, kDenseSlot) >> 4) & 0x3FF8u)),
        layout.group
    );
    mem.poke32(layout.group + kDenseSlot * 4u, kDimension);
    return layout;
}

[[nodiscard]] ProbeResult inspect(Layout const& layout) {
    return probeDimensionTypeComponent(
        [&](uintptr_t address, size_t bytes, void* out) { return layout.image.read(address, bytes, out); },
        layout.entityContext
    );
}

[[nodiscard]] bool probe(Layout const& layout) { return inspect(layout).stage == ProbeStage::ok; }

TEST(EntityComponentProbeTest, HitsInTheFirstBucketSlot) {
    Layout const      layout = makeReady();
    ProbeResult const result = inspect(layout);
    EXPECT_EQ(result.stage, ProbeStage::ok);
    EXPECT_EQ(result.value, kDimension);
    EXPECT_TRUE(hasDimensionTypeComponent(
        [&](uintptr_t address, size_t bytes, void* out) { return layout.image.read(address, bytes, out); },
        layout.entityContext
    ));
    EXPECT_EQ(kPageIndex, 2u);
    EXPECT_EQ(result.entityId, kEntityId);
    EXPECT_EQ(result.bucketCount, 2u);
    EXPECT_EQ(result.nodeIndex, 0u);
    EXPECT_EQ(result.pageIndex, static_cast<uint64_t>(kPageIndex));
    EXPECT_EQ(result.pageCount, static_cast<uint64_t>(kPageIndex) + 1u);
    EXPECT_EQ(result.raw, packedSlot(kEntityId, kDenseSlot));
}

TEST(EntityComponentProbeTest, HitsAfterOneCollisionHopThroughTheNodeNext) {
    Layout layout = makeReady();
    // Node 1 must sit exactly one 32-byte slot after node 0: the table is indexed, not linked by pointer.
    layout.collided = layout.node + 32u;
    layout.image.poke64(layout.node + 0u, 1u);
    layout.image.poke32(layout.node + 8u, kTypeId ^ 0x1u);
    layout.image.poke64(layout.collided + 0u, kEnttNullNode);
    layout.image.poke32(layout.collided + 8u, kTypeId);
    layout.image.poke64(layout.collided + 0x10u, layout.pool);
    ProbeResult const hopped = inspect(layout);
    EXPECT_EQ(hopped.stage, ProbeStage::ok);
    EXPECT_EQ(hopped.value, kDimension);
    EXPECT_EQ(hopped.nodeIndex, 1u);
    EXPECT_TRUE(probe(layout));
}

TEST(EntityComponentProbeTest, RejectsATombstoneBucket) {
    Layout layout = makeReady();
    layout.image.poke64(layout.buckets, kEnttNullNode);
    EXPECT_EQ(inspect(layout).stage, ProbeStage::typeNotRegistered);
    EXPECT_FALSE(probe(layout));
}

TEST(EntityComponentProbeTest, RejectsTheEndSentinelNode) {
    Layout layout = makeReady();
    layout.image.poke64(layout.registry + 0x58u, layout.node);
    EXPECT_EQ(inspect(layout).stage, ProbeStage::typeNotRegistered);
    EXPECT_FALSE(probe(layout));
}

TEST(EntityComponentProbeTest, RejectsANullPool) {
    Layout layout = makeReady();
    layout.image.poke64(layout.node + 0x10u, 0);
    EXPECT_EQ(inspect(layout).stage, ProbeStage::poolNull);
    EXPECT_FALSE(probe(layout));
}

TEST(EntityComponentProbeTest, RejectsAPageOutOfRange) {
    Layout layout = makeReady();
    layout.image.poke32(layout.entityContext + 0x18u, 0x00002000u);
    ProbeResult const ranged = inspect(layout);
    EXPECT_EQ(ranged.stage, ProbeStage::pageOutOfRange);
    EXPECT_EQ(ranged.entityId, 0x00002000u);
    EXPECT_EQ(ranged.pageIndex, (uint64_t{0x00002000u} >> 11) & 0x7Fu);
    EXPECT_FALSE(probe(layout));
}

TEST(EntityComponentProbeTest, KeepsOnlySevenPageBits) {
    // Bits above bit 17 must not change the page: (id >> 11) & 0x7f, not the full id >> 11.
    constexpr uint32_t kHighId = kEntityId | 0x00FC0000u;
    Layout             layout  = makeReady();
    layout.image.poke32(layout.entityContext + 0x18u, kHighId);
    layout.image.poke32(layout.page + (kHighId & 0x7FFu) * 4u, packedSlot(kHighId, kDenseSlot));
    ProbeResult const masked = inspect(layout);
    EXPECT_EQ(masked.stage, ProbeStage::ok);
    EXPECT_EQ(masked.pageIndex, static_cast<uint64_t>(kPageIndex));
    EXPECT_EQ(masked.pageIndex, (static_cast<uint64_t>(kHighId) >> 11) & 0x7Fu);
    EXPECT_NE(masked.pageIndex, static_cast<uint64_t>(kHighId) >> 11);
    EXPECT_EQ(masked.value, kDimension);
    EXPECT_TRUE(probe(layout));
}

TEST(EntityComponentProbeTest, RejectsANullPage) {
    Layout layout = makeReady();
    layout.image.poke64(layout.pages + static_cast<uintptr_t>(kPageIndex) * 8u, 0);
    EXPECT_EQ(inspect(layout).stage, ProbeStage::pageNull);
    EXPECT_FALSE(probe(layout));
}

TEST(EntityComponentProbeTest, RejectsAVersionMismatch) {
    Layout layout = makeReady();
    layout.image.poke32(layout.page + kPageOffset * 4u, packedSlot(kEntityId, kDenseSlot) ^ 0x00040000u);
    ProbeResult const mismatched = inspect(layout);
    EXPECT_EQ(mismatched.stage, ProbeStage::versionMismatch);
    EXPECT_EQ(mismatched.raw, packedSlot(kEntityId, kDenseSlot) ^ 0x00040000u);
    EXPECT_FALSE(probe(layout));
}

TEST(EntityComponentProbeTest, RejectsANullDenseTable) {
    Layout layout = makeReady();
    layout.image.poke64(layout.pool + 0x50u, 0);
    EXPECT_EQ(inspect(layout).stage, ProbeStage::denseNull);
    EXPECT_FALSE(probe(layout));
}

TEST(EntityComponentProbeTest, RejectsANullGroup) {
    Layout layout = makeReady();
    layout.image.poke64(layout.dense, 0);
    EXPECT_EQ(inspect(layout).stage, ProbeStage::groupNull);
    EXPECT_FALSE(probe(layout));
}

TEST(EntityComponentProbeTest, ReturnsTheDimensionIdFromTheGroupSlot) {
    Layout layout = makeReady();
    layout.image.poke32(layout.group + kDenseSlot * 4u, 11u);
    ProbeResult const result = inspect(layout);
    EXPECT_EQ(result.stage, ProbeStage::ok);
    EXPECT_EQ(result.value, 11u);
    EXPECT_TRUE(probe(layout));
}

TEST(EntityComponentProbeTest, RejectsAReaderFailure) {
    Layout            layout = makeReady();
    MemoryImage       failing(true);
    ProbeResult const failed = probeDimensionTypeComponent(
        [&](uintptr_t address, size_t bytes, void* out) { return failing.read(address, bytes, out); },
        layout.entityContext
    );
    EXPECT_EQ(failed.stage, ProbeStage::readCtxFailed);
    EXPECT_FALSE(hasDimensionTypeComponent(
        [&](uintptr_t address, size_t bytes, void* out) { return failing.read(address, bytes, out); },
        layout.entityContext
    ));
}

TEST(EntityComponentProbeTest, RejectsUnreadableMemoryAtEachHop) {
    auto const expectFailed = [](uintptr_t Layout::* member) {
        Layout layout = makeReady();
        layout.image.drop(layout.*member);
        EXPECT_EQ(inspect(layout).stage, ProbeStage::readFailed);
    };
    expectFailed(&Layout::registry);
    expectFailed(&Layout::buckets);
    expectFailed(&Layout::node);
    expectFailed(&Layout::pool);
    expectFailed(&Layout::pages);
    expectFailed(&Layout::page);
    expectFailed(&Layout::dense);
    expectFailed(&Layout::group);
}

TEST(EntityComponentProbeTest, RejectsANullRegistry) {
    Layout layout = makeReady();
    layout.image.poke64(layout.entityContext + 0x10u, 0);
    ProbeResult const result = inspect(layout);
    EXPECT_EQ(result.stage, ProbeStage::registryNull);
    EXPECT_EQ(result.registry, 0u);
    EXPECT_EQ(result.entityId, kEntityId);
}

TEST(EntityComponentProbeTest, RejectsAnEmptyTypeMap) {
    Layout layout = makeReady();
    layout.image.poke64(layout.registry + 0x38u, 0);
    EXPECT_EQ(inspect(layout).stage, ProbeStage::typeMapEmpty);
}

} // namespace
} // namespace playback::platform::android
