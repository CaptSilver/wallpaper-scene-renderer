#include <doctest.h>
#include <cstring>
#include <cstdlib>
#include <vector>
#include <random>
#include <atomic>

#include <malloc.h>
#include <memory>

#include "Vulkan/StagingBuffer.hpp"
#include "Vulkan/Device.hpp"
#include "Vulkan/StagingBufferDetail.hpp"

using wallpaper::vulkan::detail::commandRecordSucceeded;
using wallpaper::vulkan::detail::copyStagingPayload;
using wallpaper::vulkan::detail::growStagingPayload;
using wallpaper::vulkan::detail::stageSlotMappable;

namespace
{
// Counts bytes allocated via alloc() and tracks the peak outstanding
// allocation across alloc/free pairs.  Used to pin the MEM3 invariant:
// growing a staging buffer must allocate exactly newsize bytes (one
// buffer) and never briefly hold 2*newsize live.
struct CountingAllocator {
    std::atomic<std::size_t> bytes_allocated { 0 };
    std::atomic<std::size_t> peak_outstanding { 0 };
    std::atomic<std::size_t> outstanding { 0 };

    uint8_t* alloc(std::size_t n) {
        uint8_t* p = static_cast<uint8_t*>(std::malloc(n));
        bytes_allocated.fetch_add(n, std::memory_order_relaxed);
        std::size_t cur       = outstanding.fetch_add(n, std::memory_order_relaxed) + n;
        std::size_t prev_peak = peak_outstanding.load(std::memory_order_relaxed);
        while (cur > prev_peak && ! peak_outstanding.compare_exchange_weak(
                                      prev_peak, cur, std::memory_order_relaxed)) {
        }
        return p;
    }
    void free(uint8_t* p, std::size_t n) {
        std::free(p);
        outstanding.fetch_sub(n, std::memory_order_relaxed);
    }
};
} // namespace

TEST_SUITE("StagingBuffer increaseBuf peak alloc") {
    TEST_CASE("copyStagingPayload identity: same-size copy preserves all bytes") {
        std::mt19937                       rng(42);
        std::uniform_int_distribution<int> dist(0, 255);
        constexpr std::size_t              N = 4096;
        std::vector<uint8_t>               src(N);
        std::vector<uint8_t>               dst(N);
        for (auto& b : src) b = static_cast<uint8_t>(dist(rng));

        copyStagingPayload(src.data(), src.size(), dst.data(), dst.size());

        for (std::size_t i = 0; i < N; ++i) {
            CHECK(dst[i] == src[i]);
        }
    }

    TEST_CASE("copyStagingPayload growth: first old_size bytes preserved, remainder untouched") {
        // increaseBuf shape: src is the old (smaller) buffer, dst the new
        // (larger) buffer.  Only src_size bytes of dst must match src.
        constexpr std::size_t src_size = 1024;
        constexpr std::size_t dst_size = 4096;
        std::vector<uint8_t>  src(src_size, 0xAA);
        std::vector<uint8_t>  dst(dst_size, 0xBB);

        copyStagingPayload(src.data(), src_size, dst.data(), dst_size);

        for (std::size_t i = 0; i < src_size; ++i) {
            CHECK(dst[i] == 0xAA);
        }
        for (std::size_t i = src_size; i < dst_size; ++i) {
            CHECK(dst[i] == 0xBB);
        }
    }

    TEST_CASE("copyStagingPayload clamp: copy size is min(src_size, dst_size)") {
        std::vector<uint8_t> src(2048, 0xCC);
        std::vector<uint8_t> dst(512, 0x00);

        copyStagingPayload(src.data(), src.size(), dst.data(), dst.size());

        for (std::size_t i = 0; i < dst.size(); ++i) {
            CHECK(dst[i] == 0xCC);
        }
    }

    TEST_CASE("copyStagingPayload empty: zero-size copy is a no-op") {
        uint8_t b = 0x55;
        copyStagingPayload(&b, 0, &b, 0);
        CHECK(b == 0x55);
    }

    // ── Peak-allocation invariant (MEM3 load-bearing contract) ───────────────
    //
    // MEM3 pins: growing a staging buffer of newsize bytes must NOT briefly
    // allocate ≈3× peak (old + temp + new).  The two-map design copies old →
    // new directly; the only transient allocation during the grow is the new
    // buffer itself (the old buffer already exists; the new is what we are
    // growing to).
    //
    // We exercise the data-movement seam (growStagingPayload) with a
    // counting allocator and assert the total bytes allocated during the
    // grow equal newsize (one buffer), NOT 2*newsize (temp + new).
    //
    // The grow simulator's "direct" parameter mirrors the production code
    // path: direct=true is the MEM3 path (no temp); direct=false is the
    // pre-MEM3 path (temp vector).  The production StagingBuffer::increaseBuf
    // is wired to the direct=true shape (see Vulkan/StagingBuffer.cpp).

    TEST_CASE("grow allocates only newsize bytes (no 3x temp)") {
        // Seed: old buffer of 1024 bytes filled with 0x42.  Grow to 4096.
        constexpr std::size_t old_size = 1024;
        constexpr std::size_t newsize  = 4096;

        CountingAllocator    alloc;
        std::vector<uint8_t> old_buf(old_size, 0x42);

        // Track per-allocation sizes so we can free correctly.
        std::vector<std::pair<uint8_t*, std::size_t>> live_allocs;

        auto alloc_cb = [&](std::size_t n) -> uint8_t* {
            uint8_t* p = alloc.alloc(n);
            live_allocs.emplace_back(p, n);
            return p;
        };
        auto free_cb = [&](uint8_t* p) {
            auto it = std::find_if(live_allocs.begin(), live_allocs.end(), [p](const auto& kv) {
                return kv.first == p;
            });
            REQUIRE(it != live_allocs.end());
            alloc.free(it->first, it->second);
            live_allocs.erase(it);
        };

        // MEM3 path: direct=true.  Grow old→new directly, no temp.
        uint8_t* new_buf = growStagingPayload(
            old_buf.data(), old_size, newsize, /*direct=*/true, alloc_cb, free_cb);

        // First old_size bytes of new buffer must match old buffer.
        for (std::size_t i = 0; i < old_size; ++i) {
            CHECK(new_buf[i] == 0x42);
        }

        // The load-bearing MEM3 invariant:  the grow must allocate exactly
        // newsize bytes (the new buffer alone), NOT 2*newsize (temp + new).
        // Peak outstanding allocation during the grow must equal newsize:
        // - direct path: one alloc of newsize, no temp.
        // - pre-MEM3 path: alloc temp(newsize) + alloc new(newsize) →
        //   peak outstanding briefly = 2*newsize before tmp is freed.
        CHECK(alloc.bytes_allocated.load() == newsize);
        CHECK(alloc.peak_outstanding.load() == newsize);

        // Clean up.
        free_cb(new_buf);
        CHECK(alloc.outstanding.load() == 0);
    }

    TEST_CASE("grow correctness with random payload") {
        // Defense-in-depth: random bytes round-trip through the grow path.
        std::mt19937                       rng(1337);
        std::uniform_int_distribution<int> dist(0, 255);
        constexpr std::size_t              old_size = 2048;
        constexpr std::size_t              newsize  = 8192;

        std::vector<uint8_t> old_buf(old_size);
        for (auto& b : old_buf) b = static_cast<uint8_t>(dist(rng));

        CountingAllocator                             alloc;
        std::vector<std::pair<uint8_t*, std::size_t>> live;
        auto                                          alloc_cb = [&](std::size_t n) -> uint8_t* {
            uint8_t* p = alloc.alloc(n);
            live.emplace_back(p, n);
            return p;
        };
        auto free_cb = [&](uint8_t* p) {
            auto it = std::find_if(live.begin(), live.end(), [p](const auto& kv) {
                return kv.first == p;
            });
            REQUIRE(it != live.end());
            alloc.free(it->first, it->second);
            live.erase(it);
        };

        uint8_t* new_buf = growStagingPayload(
            old_buf.data(), old_size, newsize, /*direct=*/true, alloc_cb, free_cb);

        for (std::size_t i = 0; i < old_size; ++i) {
            CHECK(new_buf[i] == old_buf[i]);
        }
        CHECK(alloc.bytes_allocated.load() == newsize);
        CHECK(alloc.peak_outstanding.load() == newsize);

        free_cb(new_buf);
    }

} // TEST_SUITE

using wallpaper::vulkan::detail::stagingWriteSlotRange;

// The staging buffer is N-buffered for frames-in-flight.  A runtime uniform
// re-upload (e.g. a SceneScript day/night grade flipping a material's const
// `multiply`) must broadcast to EVERY slot; if it lands in only the current
// slot, the other slot keeps the stale prepare-time value and the scene
// alternates between the two every frame — the per-FIF A/B "lighting blink".
// This pins the slot-targeting decision that bug came down to.
TEST_SUITE("StagingBuffer per-FIF slot targeting") {
    TEST_CASE("per-frame write targets only the current slot") {
        auto r = stagingWriteSlotRange(/*slot_count*/ 2, /*current*/ 0, /*broadcast*/ false);
        CHECK(r.first == 0);
        CHECK(r.last == 1); // slot 1 is NOT touched -> would go stale for must-persist values
        auto r1 = stagingWriteSlotRange(2, 1, false);
        CHECK(r1.first == 1);
        CHECK(r1.last == 2);
    }

    TEST_CASE("broadcast write reaches every slot regardless of current") {
        for (size_t cur = 0; cur < 2; ++cur) {
            auto r = stagingWriteSlotRange(/*slot_count*/ 2, cur, /*broadcast*/ true);
            CHECK(r.first == 0);
            CHECK(r.last == 2); // both FIF slots patched -> no stale slot, no flicker
        }
    }

    TEST_CASE("single-buffered (slot_count=1): one slot either way, so no flicker possible") {
        // kFramesInFlight=1 collapses the two slots into one, which is why
        // forcing it stops the blink — there is no second slot to go stale.
        CHECK(stagingWriteSlotRange(1, 0, false).first == 0);
        CHECK(stagingWriteSlotRange(1, 0, false).last == 1);
        CHECK(stagingWriteSlotRange(1, 0, true).first == 0);
        CHECK(stagingWriteSlotRange(1, 0, true).last == 1);
    }

    TEST_CASE("higher frame-in-flight counts broadcast to all N slots") {
        auto r = stagingWriteSlotRange(4, 2, true);
        CHECK(r.first == 0);
        CHECK(r.last == 4);
        auto r1 = stagingWriteSlotRange(4, 2, false);
        CHECK(r1.first == 2);
        CHECK(r1.last == 3);
    }
}

namespace wallpaper::vulkan
{
// Befriended by StagingBuffer: creates a virtual block without a GPU allocator.
struct StagingBufferTestAccess {
    static bool addBlock(StagingBuffer& sb, VkDeviceSize size) {
        return sb.newVirtualBlock(size) != nullptr;
    }
};
} // namespace wallpaper::vulkan

TEST_SUITE("StagingBuffer teardown") {
    TEST_CASE("destructor releases virtual blocks without an explicit destroy()") {
        // A failed init skips destroy(); the destructor alone must free the
        // blocks. Virtual blocks are CPU-only, so heap growth shows a leak.
        // mallinfo2 reads glibc's main arena. Under ASAN the sanitizer's own
        // allocator serves these allocations, so the CHECK passes whether or
        // not the leak is fixed; only LSan (detect_leaks=1) catches it there.
        using namespace wallpaper::vulkan;
        auto churn = [](int n) {
            for (int i = 0; i < n; ++i) {
                Device        dev;
                StagingBuffer sb(dev, 4096, 0);
                REQUIRE(StagingBufferTestAccess::addBlock(sb, 4096));
            }
        };
        churn(8); // warm the allocator
        const auto before = mallinfo2().uordblks;
        churn(2000);
        const auto after = mallinfo2().uordblks;
        CHECK(after < before + 64 * 1024);
    }
}

TEST_SUITE("StagingBuffer guards") {
    TEST_CASE("a default-constructed stage slot is not mappable") {
        // A failed allocate() leaves slots like this; mapping one would hand
        // vmaMapMemory a null allocator and allocation.
        wallpaper::vulkan::VmaBufferParameters empty;
        CHECK_FALSE(stageSlotMappable(empty.handle.Allocation()));
    }
    TEST_CASE("a slot with an allocation is mappable") {
        int fake = 0;
        CHECK(stageSlotMappable(&fake));
    }
    TEST_CASE("growing an unallocated staging buffer fails instead of mapping null") {
        using namespace wallpaper::vulkan;
        Device           dev;
        StagingBuffer    sb(dev, 4096, 0);
        StagingBufferRef ref;
        CHECK_FALSE(sb.allocateSubRef(64, ref, 4));
    }
}

TEST_SUITE("command recording result") {
    TEST_CASE("only two successes count as recorded") {
        CHECK(commandRecordSucceeded(VK_SUCCESS, VK_SUCCESS));
    }
    TEST_CASE("a failed begin or end fails the recording") {
        CHECK_FALSE(commandRecordSucceeded(VK_ERROR_OUT_OF_HOST_MEMORY, VK_SUCCESS));
        CHECK_FALSE(commandRecordSucceeded(VK_SUCCESS, VK_ERROR_OUT_OF_DEVICE_MEMORY));
        CHECK_FALSE(commandRecordSucceeded(VK_SUCCESS, VK_ERROR_INVALID_EXTERNAL_HANDLE));
    }
}
