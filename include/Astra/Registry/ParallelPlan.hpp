#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "../Core/Assert.hpp"
#include "../Core/Base.hpp"

/**
 * How a parallel view walk cuts its work (pure, no registry state).
 *
 * The input is one visited-slot count per chunk, in walk order. The output is a flat list
 * of ranges [begin, end) inside those chunks, grouped into work items. Three invariants:
 *   - every work item holds at most one grain of entities;
 *   - every range boundary inside a chunk is a multiple of 64 (the last range of a chunk
 *     ends at its count), so per-chunk bit-word sets split on whole words and two workers
 *     never write the same 64-entity block of a column;
 *   - ranges and items follow the walk order: chunks in the order given, ranges ascending.
 */
namespace Astra::Detail
{
    inline constexpr size_t kParallelAlign          = 64;
    inline constexpr size_t kParallelItemsPerWorker = 4;
    inline constexpr size_t kParallelMinGrain       = 256;
    inline constexpr size_t kParallelMaxGrain       = 16384;
    inline constexpr size_t kParallelMinEntities    = 1024;   // below: run serially

    struct ParallelRange
    {
        uint32_t chunkSlot;   // index into the chunk-count list the plan was built from
        uint32_t begin;
        uint32_t end;
    };

    struct ParallelRangePlan
    {
        size_t grain = 0;
        size_t totalEntities = 0;
        std::vector<ParallelRange> ranges;   // walk order
        std::vector<uint32_t> itemStarts;    // item k = ranges[itemStarts[k], itemStarts[k+1]); size = items + 1, or empty

        ASTRA_NODISCARD size_t ItemCount() const noexcept { return itemStarts.empty() ? 0 : itemStarts.size() - 1; }

        void Clear() noexcept
        {
            grain = 0;
            totalEntities = 0;
            ranges.clear();
            itemStarts.clear();
        }
    };

    ASTRA_NODISCARD constexpr size_t RoundUpToParallelAlign(size_t n) noexcept
    {
        return (n + kParallelAlign - 1) / kParallelAlign * kParallelAlign;
    }

    /**
     * Grain of an archetype-driven parallel walk: the most entities one work item may hold.
     * About kParallelItemsPerWorker items per worker, so a dynamic scheduler can balance,
     * rounded up to whole 64-entity blocks and kept inside [kParallelMinGrain,
     * kParallelMaxGrain] so per-item overhead stays small next to the walk.
     * clamp(roundUp64(ceil(total / (workers * 4))), 256, 16384); 0 workers count as 1.
     * The result is always a multiple of 64.
     */
    ASTRA_NODISCARD inline size_t ParallelGrain(size_t totalEntities, uint32_t workers) noexcept
    {
        const size_t w = workers == 0 ? 1 : workers;
        const size_t perItems = w * kParallelItemsPerWorker;
        const size_t raw = RoundUpToParallelAlign((totalEntities + perItems - 1) / perItems);
        if (raw < kParallelMinGrain) return kParallelMinGrain;
        if (raw > kParallelMaxGrain) return kParallelMaxGrain;
        return raw;
    }

    /**
     * Dense entries per work item of a Sparse-driven parallel walk (the smallest required
     * Sparse set drives, and items are fixed slices of its dense array).
     */
    ASTRA_NODISCARD constexpr size_t SparseParallelItemEntries() noexcept
    {
        return 1024;
    }

    /**
     * Builds the plan from per-chunk visited slot counts (index = chunkSlot; 0 = skipped).
     *   - A chunk of n <= grain slots is one range [0, n).
     *   - Otherwise p = ceil(n / grain) ranges of step roundUp64(ceil(n / p)) slots; the
     *     last one ends at n. Each is at most one grain because the grain is a multiple
     *     of 64.
     *   - Ranges are grouped in order: the current item is closed before a range that
     *     would push it above the grain. An empty item is never closed, so two
     *     neighbouring items always hold more than one grain together.
     * `out` is cleared first.
     */
    inline void BuildParallelRangePlan(std::span<const uint32_t> chunkCounts, uint32_t workers, ParallelRangePlan& out)
    {
        out.Clear();
        size_t total = 0;
        for (uint32_t c : chunkCounts)
            total += c;
        out.totalEntities = total;
        out.grain = ParallelGrain(total, workers);
        if (total == 0)
            return;

        const size_t grain = out.grain;
        size_t itemFill = 0;
        out.itemStarts.push_back(0);
        auto addRange = [&](size_t slot, size_t begin, size_t end)
        {
            const size_t len = end - begin;
            if (itemFill > 0 && itemFill + len > grain)
            {
                out.itemStarts.push_back(static_cast<uint32_t>(out.ranges.size()));
                itemFill = 0;
            }
            out.ranges.push_back({static_cast<uint32_t>(slot), static_cast<uint32_t>(begin), static_cast<uint32_t>(end)});
            itemFill += len;
        };

        ASTRA_ASSERT(chunkCounts.size() <= UINT32_MAX, "BuildParallelRangePlan: more chunks than a range can name");
        for (size_t slot = 0; slot < chunkCounts.size(); ++slot)
        {
            const size_t n = chunkCounts[slot];
            if (n == 0)
                continue;
            if (n <= grain)
            {
                addRange(slot, 0, n);
                continue;
            }
            const size_t parts = (n + grain - 1) / grain;
            const size_t step = RoundUpToParallelAlign((n + parts - 1) / parts);
            for (size_t begin = 0; begin < n; begin += step)
                addRange(slot, begin, begin + step < n ? begin + step : n);
        }
        out.itemStarts.push_back(static_cast<uint32_t>(out.ranges.size()));
    }
}
