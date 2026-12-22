#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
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

    // ---- RESEARCH (branch research/parallel-distribution only): candidate plans ----
    // Selected at run time so the base and the candidates run in one binary. Never merged.
    namespace Research
    {
        enum PlanPolicy : int { PlanBaseline = 0, PlanEven = 1, PlanFactoring = 2, PlanPerChunk = 9 };
        enum SparsePolicy : int { SparseFixed1024 = 0, SparseGrain = 1, SparseFactoring = 2 };
        enum DispatchPolicy : int { DispatchScheduler = 0, DispatchCursor = 1 };

        // Defaults come from ASTRA_PARDIST_PLAN / _SPARSE / _DISPATCH, so the unmodified test
        // suites can run under a candidate.
        inline int PolicyFromEnv(const char* name, int fallback) noexcept
        {
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
            const char* v = std::getenv(name);
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
            return (v && *v >= '0' && *v <= '9') ? (*v - '0') : fallback;
        }

        inline std::atomic<int> g_planPolicy{PolicyFromEnv("ASTRA_PARDIST_PLAN", PlanBaseline)};
        inline std::atomic<int> g_sparsePolicy{PolicyFromEnv("ASTRA_PARDIST_SPARSE", SparseFixed1024)};
        inline std::atomic<int> g_dispatchPolicy{PolicyFromEnv("ASTRA_PARDIST_DISPATCH", DispatchScheduler)};

        /**
         * Builds a plan from global cut targets over the concatenated stream of visited
         * slots (chunk after chunk). A target cut c in chunk j (start S, count n) moves to
         * S + min(round64(c - S), n): the nearest 64-multiple inside the chunk, or the chunk
         * end. Cuts that land on the same position, or on 0 / total, are dropped. So every
         * range boundary inside a chunk is a multiple of 64, an item may span chunks, and
         * each cut moves by at most 32 slots (or to the chunk end when the chunk's tail
         * is shorter than that).
         */
        inline void BuildPlanFromCuts(std::span<const uint32_t> chunkCounts, const std::vector<size_t>& targets,
                                      size_t grainLabel, ParallelRangePlan& out)
        {
            out.Clear();
            size_t total = 0;
            for (uint32_t c : chunkCounts)
                total += c;
            out.totalEntities = total;
            out.grain = grainLabel;
            if (total == 0)
                return;

            // Effective cuts, non-decreasing because rounding is monotone inside a chunk and
            // never passes the chunk end.
            std::vector<size_t> cuts;
            cuts.reserve(targets.size());
            {
                size_t slot = 0, start = 0;
                for (size_t t : targets)
                {
                    if (t == 0 || t >= total)
                        continue;
                    while (slot < chunkCounts.size() && t >= start + chunkCounts[slot])
                        start += chunkCounts[slot++];
                    const size_t n = chunkCounts[slot];
                    size_t o = (t - start + kParallelAlign / 2) / kParallelAlign * kParallelAlign;
                    if (o > n) o = n;
                    const size_t e = start + o;
                    if (e == 0 || e >= total || (!cuts.empty() && cuts.back() >= e))
                        continue;
                    cuts.push_back(e);
                }
            }

            out.itemStarts.push_back(0);
            size_t next = 0;      // next cut index
            size_t start = 0;     // global position of the current chunk's slot 0
            for (size_t slot = 0; slot < chunkCounts.size(); ++slot)
            {
                const size_t n = chunkCounts[slot];
                if (n == 0)
                    continue;
                // A cut at this chunk's start closes the current item (never empty: cuts are > 0 and distinct).
                if (next < cuts.size() && cuts[next] == start)
                {
                    out.itemStarts.push_back(static_cast<uint32_t>(out.ranges.size()));
                    ++next;
                }
                size_t pos = start;
                while (next < cuts.size() && cuts[next] < start + n)
                {
                    out.ranges.push_back({static_cast<uint32_t>(slot), static_cast<uint32_t>(pos - start), static_cast<uint32_t>(cuts[next] - start)});
                    out.itemStarts.push_back(static_cast<uint32_t>(out.ranges.size()));
                    pos = cuts[next++];
                }
                out.ranges.push_back({static_cast<uint32_t>(slot), static_cast<uint32_t>(pos - start), static_cast<uint32_t>(n)});
                start += n;
            }
            out.itemStarts.push_back(static_cast<uint32_t>(out.ranges.size()));
        }

        // Even: K = ceil(total / ParallelGrain) items of equal size (the same item count as
        // the baseline aims at), cut over the stream instead of per chunk.
        inline void BuildEvenPlan(std::span<const uint32_t> chunkCounts, uint32_t workers, ParallelRangePlan& out)
        {
            size_t total = 0;
            for (uint32_t c : chunkCounts)
                total += c;
            const size_t grain = ParallelGrain(total, workers);
            const size_t k = total == 0 ? 0 : (total + grain - 1) / grain;
            std::vector<size_t> targets;
            for (size_t i = 1; i < k; ++i)
                targets.push_back(i * total / k);
            BuildPlanFromCuts(chunkCounts, targets, grain, out);
        }

        /**
         * Factoring (Hummel, Schonberg, Flynn 1992): batches of W equal items, each batch
         * taking half of what remains: size = clamp(roundUp64(ceil(R / 2W)), 256, 16384).
         * Big items first (few dispatches), small items last (a short tail when workers
         * finish at different times). A pure function of the counts and W.
         */
        inline std::vector<size_t> FactoringSizes(size_t total, uint32_t workers)
        {
            const size_t w = workers == 0 ? 1 : workers;
            std::vector<size_t> sizes;
            size_t remaining = total;
            while (remaining > 0)
            {
                size_t s = RoundUpToParallelAlign((remaining + 2 * w - 1) / (2 * w));
                if (s < kParallelMinGrain) s = kParallelMinGrain;
                if (s > kParallelMaxGrain) s = kParallelMaxGrain;
                for (size_t i = 0; i < w && remaining > 0; ++i)
                {
                    const size_t take = s < remaining ? s : remaining;
                    sizes.push_back(take);
                    remaining -= take;
                }
            }
            // A last item shorter than half the floor joins its neighbour.
            if (sizes.size() >= 2 && sizes.back() < kParallelMinGrain / 2)
            {
                sizes[sizes.size() - 2] += sizes.back();
                sizes.pop_back();
            }
            return sizes;
        }

        /**
         * Factoring needs room to shrink: its first item is total / 2W. Below four floors
         * (total <= 8 * W * kParallelMinGrain; 40960 entities at W = 20) the batches reach the
         * floor at once, the simulation shows no robust gain over the baseline (mixed, up to
         * +18 % worst case between 10K and 30K at W = 20), and the baseline plan is used
         * unchanged.
         */
        inline constexpr size_t kFactoringMinFloors = 4;

        inline bool FactoringHasRoom(size_t total, uint32_t workers) noexcept
        {
            const size_t w = workers == 0 ? 1 : workers;
            return total > 2 * w * kFactoringMinFloors * kParallelMinGrain;
        }

        inline void BuildFactoringPlan(std::span<const uint32_t> chunkCounts, uint32_t workers, ParallelRangePlan& out)
        {
            size_t total = 0;
            for (uint32_t c : chunkCounts)
                total += c;
            if (!FactoringHasRoom(total, workers))
            {
                BuildParallelRangePlan(chunkCounts, workers, out);
                return;
            }
            const std::vector<size_t> sizes = FactoringSizes(total, workers);
            std::vector<size_t> targets;
            size_t acc = 0;
            for (size_t i = 0; i + 1 < sizes.size(); ++i)
                targets.push_back(acc += sizes[i]);
            BuildPlanFromCuts(chunkCounts, targets, sizes.empty() ? 0 : sizes.front(), out);
        }

        // Probe only: one item per visited chunk (exposes the chunk counts).
        inline void BuildPerChunkPlan(std::span<const uint32_t> chunkCounts, ParallelRangePlan& out)
        {
            out.Clear();
            for (size_t slot = 0; slot < chunkCounts.size(); ++slot)
            {
                if (chunkCounts[slot] == 0)
                    continue;
                out.totalEntities += chunkCounts[slot];
                out.itemStarts.push_back(static_cast<uint32_t>(out.ranges.size()));
                out.ranges.push_back({static_cast<uint32_t>(slot), 0, chunkCounts[slot]});
            }
            if (!out.ranges.empty())
                out.itemStarts.push_back(static_cast<uint32_t>(out.ranges.size()));
        }

        // Probe hook: when set, BuildPlan copies its input (the visited slot counts) here.
        inline std::vector<uint32_t>* g_captureCounts = nullptr;

        inline void BuildPlan(std::span<const uint32_t> chunkCounts, uint32_t workers, ParallelRangePlan& out)
        {
            if (g_captureCounts)
                g_captureCounts->assign(chunkCounts.begin(), chunkCounts.end());
            switch (g_planPolicy.load(std::memory_order_relaxed))
            {
            case PlanEven:      BuildEvenPlan(chunkCounts, workers, out); return;
            case PlanFactoring: BuildFactoringPlan(chunkCounts, workers, out); return;
            case PlanPerChunk:  BuildPerChunkPlan(chunkCounts, out); return;
            default:            BuildParallelRangePlan(chunkCounts, workers, out); return;
            }
        }

        // Sparse-driven items: [itemBegin[w], itemBegin[w + 1]) dense entries; size = items + 1.
        inline void SparseItems(size_t n, uint32_t workers, std::vector<size_t>& itemBegin)
        {
            itemBegin.clear();
            if (n == 0)
                return;
            const int policy = g_sparsePolicy.load(std::memory_order_relaxed);
            if (policy == SparseFixed1024)
            {
                for (size_t b = 0; b < n; b += SparseParallelItemEntries())
                    itemBegin.push_back(b);
                itemBegin.push_back(n);
                return;
            }
            ParallelRangePlan plan;
            const uint32_t one[1] = {static_cast<uint32_t>(n)};
            if (policy == SparseFactoring)
                BuildFactoringPlan(one, workers, plan);
            else
                BuildParallelRangePlan(one, workers, plan);
            for (size_t k = 0; k < plan.ItemCount(); ++k)
                itemBegin.push_back(plan.ranges[plan.itemStarts[k]].begin);
            itemBegin.push_back(n);
        }
    }
}
