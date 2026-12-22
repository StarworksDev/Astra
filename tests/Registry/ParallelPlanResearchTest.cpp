#include <gtest/gtest.h>
#include <Astra/Registry/ParallelPlan.hpp>
#include <algorithm>
#include <random>
#include <vector>

// RESEARCH (research/parallel-distribution): invariants of the candidate plans.
namespace
{
    namespace R = Astra::Detail::Research;
    using Astra::Detail::ParallelRange;
    using Astra::Detail::ParallelRangePlan;

    std::vector<size_t> Totals(const ParallelRangePlan& plan)
    {
        std::vector<size_t> totals;
        for (size_t k = 0; k < plan.ItemCount(); ++k)
        {
            size_t sum = 0;
            for (uint32_t r = plan.itemStarts[k]; r < plan.itemStarts[k + 1]; ++r)
                sum += plan.ranges[r].end - plan.ranges[r].begin;
            totals.push_back(sum);
        }
        return totals;
    }

    // Coverage in walk order, 64-aligned boundaries inside chunks, non-empty items, dense
    // item starts. Returns the item totals.
    std::vector<size_t> CheckShape(const std::vector<uint32_t>& counts, const ParallelRangePlan& plan, int layout)
    {
        size_t total = 0;
        for (uint32_t c : counts) total += c;
        EXPECT_EQ(plan.totalEntities, total) << layout;
        if (total == 0)
        {
            EXPECT_EQ(plan.ItemCount(), 0u) << layout;
            return {};
        }
        EXPECT_EQ(plan.itemStarts.front(), 0u) << layout;
        EXPECT_EQ(plan.itemStarts.back(), plan.ranges.size()) << layout;
        std::vector<uint32_t> covered(counts.size(), 0);
        uint32_t lastSlot = 0;
        for (const ParallelRange& r : plan.ranges)
        {
            EXPECT_LT(r.chunkSlot, counts.size()) << layout;
            EXPECT_GE(r.chunkSlot, lastSlot) << layout;
            lastSlot = r.chunkSlot;
            EXPECT_LT(r.begin, r.end) << layout;
            EXPECT_EQ(r.begin, covered[r.chunkSlot]) << layout;
            EXPECT_EQ(r.begin % 64, 0u) << layout;
            if (r.end != counts[r.chunkSlot])
                EXPECT_EQ(r.end % 64, 0u) << layout;
            covered[r.chunkSlot] = r.end;
        }
        for (size_t s = 0; s < counts.size(); ++s)
            EXPECT_EQ(covered[s], counts[s]) << layout << " slot " << s;
        const std::vector<size_t> totals = Totals(plan);
        for (size_t k = 0; k < totals.size(); ++k)
        {
            EXPECT_GT(totals[k], 0u) << layout << " item " << k;
            EXPECT_LT(plan.itemStarts[k], plan.itemStarts[k + 1]) << layout;
        }
        return totals;
    }

    std::vector<uint32_t> RandomLayout(std::mt19937& rng)
    {
        std::uniform_int_distribution<int> chunkCount(1, 60);
        std::uniform_int_distribution<int> kind(0, 4);
        std::vector<uint32_t> counts(static_cast<size_t>(chunkCount(rng)));
        for (uint32_t& c : counts)
        {
            switch (kind(rng))
            {
            case 0: c = 0; break;
            case 1: c = std::uniform_int_distribution<uint32_t>(1, 63)(rng); break;
            case 2: c = std::uniform_int_distribution<uint32_t>(64, 2000)(rng); break;
            case 3: c = std::uniform_int_distribution<uint32_t>(2000, 40000)(rng); break;
            default: c = 64 * std::uniform_int_distribution<uint32_t>(1, 300)(rng); break;
            }
        }
        return counts;
    }

    TEST(ParallelPlanResearch, EvenPlanShapeAndSizes)
    {
        std::mt19937 rng(11);
        for (int layout = 0; layout < 500; ++layout)
        {
            const std::vector<uint32_t> counts = RandomLayout(rng);
            const uint32_t w = std::uniform_int_distribution<uint32_t>(1, 64)(rng);
            ParallelRangePlan plan;
            R::BuildEvenPlan(counts, w, plan);
            const std::vector<size_t> totals = CheckShape(counts, plan, layout);
            if (totals.empty()) continue;
            const size_t total = plan.totalEntities;
            const size_t k = (total + plan.grain - 1) / plan.grain;
            EXPECT_LE(totals.size(), k) << layout;
            // A cut moves by at most 32 slots, or to its chunk's end: an item exceeds its
            // share total / k by less than 64 plus the tails of short chunks it absorbs (< 64).
            for (size_t t : totals)
                EXPECT_LT(t, total / k + 1 + 128) << layout;

            ParallelRangePlan again;
            R::BuildEvenPlan(counts, w, again);
            EXPECT_EQ(Totals(again), totals) << layout;   // a pure function of (counts, W)
        }
    }

    TEST(ParallelPlanResearch, FactoringPlanShapeAndSizes)
    {
        std::mt19937 rng(13);
        for (int layout = 0; layout < 500; ++layout)
        {
            const std::vector<uint32_t> counts = RandomLayout(rng);
            const uint32_t w = std::uniform_int_distribution<uint32_t>(1, 64)(rng);
            ParallelRangePlan plan;
            R::BuildFactoringPlan(counts, w, plan);
            const std::vector<size_t> totals = CheckShape(counts, plan, layout);
            if (totals.empty()) continue;
            if (!R::FactoringHasRoom(plan.totalEntities, w))
            {
                // No room to shrink: exactly the baseline plan.
                ParallelRangePlan base;
                Astra::Detail::BuildParallelRangePlan(counts, w, base);
                ASSERT_EQ(plan.ranges.size(), base.ranges.size()) << layout;
                for (size_t i = 0; i < base.ranges.size(); ++i)
                {
                    EXPECT_EQ(plan.ranges[i].chunkSlot, base.ranges[i].chunkSlot) << layout;
                    EXPECT_EQ(plan.ranges[i].begin, base.ranges[i].begin) << layout;
                    EXPECT_EQ(plan.ranges[i].end, base.ranges[i].end) << layout;
                }
                EXPECT_EQ(plan.itemStarts, base.itemStarts) << layout;
                continue;
            }
            const std::vector<size_t> sizes = R::FactoringSizes(plan.totalEntities, w);
            EXPECT_LE(totals.size(), sizes.size()) << layout;
            for (size_t t : totals)
                EXPECT_LE(t, Astra::Detail::kParallelMaxGrain + 128) << layout;
        }
    }

    TEST(ParallelPlanResearch, FactoringSizesHalveTheRemainderPerBatch)
    {
        for (size_t total : {1u, 63u, 255u, 256u, 1000u, 10000u, 100000u, 1000000u, 3000000u})
        {
            for (uint32_t w : {1u, 2u, 7u, 20u, 64u})
            {
                const std::vector<size_t> sizes = R::FactoringSizes(total, w);
                size_t sum = 0;
                for (size_t s : sizes) sum += s;
                EXPECT_EQ(sum, total) << total << " " << w;
                // All but the last two are whole 64-blocks, non-increasing and capped (the last
                // may be a partial remainder, the one before it may have absorbed it).
                for (size_t i = 0; i + 2 < sizes.size(); ++i)
                {
                    EXPECT_EQ(sizes[i] % 64, 0u) << total << " " << w;
                    EXPECT_LE(sizes[i], Astra::Detail::kParallelMaxGrain) << total << " " << w;
                    if (i + 3 < sizes.size())
                        EXPECT_GE(sizes[i], sizes[i + 1]) << total << " " << w;
                }
                for (size_t sz : sizes)
                    EXPECT_LE(sz, Astra::Detail::kParallelMaxGrain + Astra::Detail::kParallelMinGrain / 2) << total << " " << w;
            }
        }
        // W = 20, 1M: the first batch is capped at 16384, the tail batches are small.
        const std::vector<size_t> s = R::FactoringSizes(1000000, 20);
        EXPECT_EQ(s.front(), 16384u);
        EXPECT_LE(s.back(), 512u);
    }

    // The probed 1M Position+Velocity layout (74 chunks, full chunks of 16381 slots): the
    // baseline leaves half-chunk items next to packed full-grain ones; factoring's items
    // shrink to a tail at most two floors long.
    TEST(ParallelPlanResearch, FactoringTailIsSmallOnTheMillionLayout)
    {
        std::vector<uint32_t> counts{125, 125, 125, 188, 282, 423, 635, 952, 1428, 2142, 3213, 4820, 7230, 10845};
        size_t total = 0;
        for (uint32_t c : counts) total += c;
        while (total + 16381 <= 1000000) { counts.push_back(16381); total += 16381; }
        counts.push_back(static_cast<uint32_t>(1000000 - total));

        ParallelRangePlan base, fact;
        Astra::Detail::BuildParallelRangePlan(counts, 20, base);
        R::BuildFactoringPlan(counts, 20, fact);
        const std::vector<size_t> b = Totals(base), f = Totals(fact);
        const size_t bMax = *std::max_element(b.begin(), b.end());
        const double bMean = 1000000.0 / double(b.size());
        EXPECT_GT(double(bMax) / bMean, 1.3);   // the known 1M weakness
        for (size_t k = f.size() - 20; k < f.size(); ++k)
            EXPECT_LE(f[k], 2 * Astra::Detail::kParallelMinGrain + 64) << k;
        for (size_t k = 0; k + 1 < f.size(); ++k)
            EXPECT_LE(f[k + 1], f[k] + 128) << k;   // non-increasing up to 64-rounding
    }

    TEST(ParallelPlanResearch, TinyAndOddTotals)
    {
        for (const std::vector<uint32_t>& counts : std::vector<std::vector<uint32_t>>{
                 {1}, {63}, {64}, {65}, {0, 1, 0}, {1, 1, 1, 1}, {32767}, {40, 40, 40, 40, 40, 40, 40, 40}})
        {
            for (uint32_t w : {1u, 2u, 20u})
            {
                ParallelRangePlan plan;
                R::BuildEvenPlan(counts, w, plan);
                CheckShape(counts, plan, -1);
                R::BuildFactoringPlan(counts, w, plan);
                CheckShape(counts, plan, -2);
            }
        }
    }

    TEST(ParallelPlanResearch, SparseItemsCoverTheDenseArray)
    {
        const int saved = R::g_sparsePolicy.load();
        for (int policy : {0, 1, 2})
        {
            R::g_sparsePolicy.store(policy);
            for (size_t n : {0u, 1u, 1023u, 1024u, 1025u, 5000u, 50000u, 500000u})
            {
                for (uint32_t w : {1u, 4u, 20u})
                {
                    std::vector<size_t> begins;
                    R::SparseItems(n, w, begins);
                    if (n == 0) { EXPECT_TRUE(begins.empty()); continue; }
                    ASSERT_GE(begins.size(), 2u);
                    EXPECT_EQ(begins.front(), 0u);
                    EXPECT_EQ(begins.back(), n);
                    for (size_t k = 0; k + 1 < begins.size(); ++k)
                    {
                        EXPECT_LT(begins[k], begins[k + 1]) << policy << " " << n << " " << w;
                        EXPECT_EQ(begins[k] % 64, 0u) << policy << " " << n << " " << w;
                    }
                    if (policy == 0)
                        EXPECT_EQ(begins.size() - 1, (n + 1023) / 1024);
                }
            }
        }
        R::g_sparsePolicy.store(saved);
    }
}
