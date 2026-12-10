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
constexpr uint32_t kPageIndex  = kEntityId >> 11;
constexpr uint32_t kPageOffset = kEntityId & 0x7FFu;
constexpr uint32_t kDenseIndex = 7u;
constexpr uint32_t kDimension  = 3u;

// Packed the way the getter consumes it: top 14 bits are the entity version, low bits the dense slot.
constexpr uint32_t packedSlot(uint32_t entityId, uint32_t denseIndex) {
    return (entityId & 0xFFFC0000u) | (denseIndex & 0x7Fu);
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

struct Layout {
    MemoryImage image;
    uintptr_t   entityContext{0};
};

// registry+0x38/+0x40 bucket span, +0x50 entity table, +0x58 tombstone.
// entry+0 type pointer (tombstone compares the whole pointer), +8 type id, +0x10 pool.
// pool+8/+0x10 page span, +0x50 dense array. Page holds the packed sparse slot.
Layout makeReady() {
    Layout       layout;
    MemoryImage& mem = layout.image;

    layout.entityContext      = mem.alloc(0x20);
    uintptr_t const registry  = mem.alloc(0x60);
    uintptr_t const buckets   = mem.alloc(16);
    uintptr_t const entities  = mem.alloc(32);
    uintptr_t const poolType  = mem.alloc(0x18);
    uintptr_t const pool      = mem.alloc(0x58);
    uintptr_t const pages     = mem.alloc((static_cast<size_t>(kPageIndex) + 1u) * 8u);
    uintptr_t const page      = mem.alloc(0x800 * 4u);
    uintptr_t const dense     = mem.alloc((kDenseIndex + 1u) * 4u);
    uintptr_t const tombstone = mem.alloc(0x18);

    mem.poke64(layout.entityContext + 0x10u, registry);
    mem.poke32(layout.entityContext + 0x18u, kEntityId);
    mem.poke64(registry + 0x38u, buckets);
    mem.poke64(registry + 0x40u, buckets + 16u);
    mem.poke64(registry + 0x50u, entities);
    mem.poke64(registry + 0x58u, tombstone);
    mem.poke64(buckets, 0);
    mem.poke64(entities, poolType);
    mem.poke32(poolType + 8u, kTypeId);
    mem.poke64(poolType + 0x10u, pool);
    mem.poke64(pool + 8u, pages);
    mem.poke64(pool + 0x10u, pages + (static_cast<uintptr_t>(kPageIndex) + 1u) * 8u);
    mem.poke64(pool + 0x50u, dense);
    mem.poke64(pages + static_cast<uintptr_t>(kPageIndex) * 8u, page);
    mem.poke32(page + kPageOffset * 4u, packedSlot(kEntityId, kDenseIndex));
    mem.poke32(dense + kDenseIndex * 4u, kDimension);
    return layout;
}

[[nodiscard]] bool probe(Layout const& layout) {
    return hasDimensionTypeComponent(
        [&](uintptr_t address, size_t bytes, void* out) { return layout.image.read(address, bytes, out); },
        layout.entityContext
    );
}

TEST(EntityComponentProbeTest, ReportsPresentWhenTheSparseSlotMatches) {
    EXPECT_TRUE(probe(makeReady()));
    EXPECT_EQ(kPageIndex, 2u);
}

TEST(EntityComponentProbeTest, RejectsAnUnregisteredType) {
    Layout    layout   = makeReady();
    uintptr_t registry = 0;
    ASSERT_TRUE(layout.image.read(layout.entityContext + 0x10u, sizeof(registry), &registry));
    uintptr_t buckets = 0;
    ASSERT_TRUE(layout.image.read(registry + 0x38u, sizeof(buckets), &buckets));
    layout.image.poke64(buckets, std::numeric_limits<uint64_t>::max());
    EXPECT_FALSE(probe(layout));
}

TEST(EntityComponentProbeTest, RejectsANullPool) {
    Layout    layout   = makeReady();
    uintptr_t registry = 0;
    ASSERT_TRUE(layout.image.read(layout.entityContext + 0x10u, sizeof(registry), &registry));
    uintptr_t entities = 0;
    ASSERT_TRUE(layout.image.read(registry + 0x50u, sizeof(entities), &entities));
    uintptr_t poolType = 0;
    ASSERT_TRUE(layout.image.read(entities, sizeof(poolType), &poolType));
    layout.image.poke64(poolType + 0x10u, 0);
    EXPECT_FALSE(probe(layout));
}

TEST(EntityComponentProbeTest, RejectsAPageOutOfRange) {
    Layout    layout   = makeReady();
    uintptr_t registry = 0;
    ASSERT_TRUE(layout.image.read(layout.entityContext + 0x10u, sizeof(registry), &registry));
    layout.image.poke32(layout.entityContext + 0x18u, 0x00002000u);
    EXPECT_FALSE(probe(layout));
}

TEST(EntityComponentProbeTest, RejectsANullPage) {
    Layout    layout   = makeReady();
    uintptr_t registry = 0;
    ASSERT_TRUE(layout.image.read(layout.entityContext + 0x10u, sizeof(registry), &registry));
    uintptr_t entities = 0;
    ASSERT_TRUE(layout.image.read(registry + 0x50u, sizeof(entities), &entities));
    uintptr_t poolType = 0;
    ASSERT_TRUE(layout.image.read(entities, sizeof(poolType), &poolType));
    uintptr_t pool = 0;
    ASSERT_TRUE(layout.image.read(poolType + 0x10u, sizeof(pool), &pool));
    uintptr_t pages = 0;
    ASSERT_TRUE(layout.image.read(pool + 8u, sizeof(pages), &pages));
    layout.image.poke64(pages + static_cast<uintptr_t>(kPageIndex) * 8u, 0);
    EXPECT_FALSE(probe(layout));
}

TEST(EntityComponentProbeTest, RejectsAVersionMismatch) {
    Layout    layout   = makeReady();
    uintptr_t registry = 0;
    ASSERT_TRUE(layout.image.read(layout.entityContext + 0x10u, sizeof(registry), &registry));
    uintptr_t entities = 0;
    ASSERT_TRUE(layout.image.read(registry + 0x50u, sizeof(entities), &entities));
    uintptr_t poolType = 0;
    ASSERT_TRUE(layout.image.read(entities, sizeof(poolType), &poolType));
    uintptr_t pool = 0;
    ASSERT_TRUE(layout.image.read(poolType + 0x10u, sizeof(pool), &pool));
    uintptr_t pages = 0;
    ASSERT_TRUE(layout.image.read(pool + 8u, sizeof(pages), &pages));
    uintptr_t page = 0;
    ASSERT_TRUE(layout.image.read(pages + static_cast<uintptr_t>(kPageIndex) * 8u, sizeof(page), &page));
    layout.image.poke32(page + kPageOffset * 4u, packedSlot(kEntityId, kDenseIndex) ^ 0x00040000u);
    EXPECT_FALSE(probe(layout));
}

TEST(EntityComponentProbeTest, RejectsANullDenseArray) {
    Layout    layout   = makeReady();
    uintptr_t registry = 0;
    ASSERT_TRUE(layout.image.read(layout.entityContext + 0x10u, sizeof(registry), &registry));
    uintptr_t entities = 0;
    ASSERT_TRUE(layout.image.read(registry + 0x50u, sizeof(entities), &entities));
    uintptr_t poolType = 0;
    ASSERT_TRUE(layout.image.read(entities, sizeof(poolType), &poolType));
    uintptr_t pool = 0;
    ASSERT_TRUE(layout.image.read(poolType + 0x10u, sizeof(pool), &pool));
    layout.image.poke64(pool + 0x50u, 0);
    EXPECT_FALSE(probe(layout));
}

TEST(EntityComponentProbeTest, RejectsAReaderFailure) {
    Layout      layout = makeReady();
    MemoryImage failing(true);
    bool const  ready = hasDimensionTypeComponent(
        [&](uintptr_t address, size_t bytes, void* out) { return failing.read(address, bytes, out); },
        layout.entityContext
    );
    EXPECT_FALSE(ready);
}

} // namespace
} // namespace playback::platform::android
