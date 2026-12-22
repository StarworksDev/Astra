#include <gtest/gtest.h>
#include <Astra/Registry/ParallelPlan.hpp>
#include <algorithm>
#include <random>
#include <vector>

namespace
{
    using Astra::Detail::BuildParallelRangePlan;
    using Astra::Detail::ParallelGrain;
    using Astra::Detail::ParallelRange;
    using Astra::Detail::ParallelRangePlan;

    std::vector<size_t> ItemTotals(const ParallelRangePlan& plan)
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

    TEST(ParallelPlan, GrainFormula)
    {
        EXPECT_EQ(ParallelGrain(100000, 16), 1600u);
        EXPECT_EQ(ParallelGrain(100000, 8), 3136u);
        EXPECT_EQ(ParallelGrain(100000, 4), 6272u);
        EXPECT_EQ(ParallelGrain(10000, 16), 256u);
        EXPECT_EQ(ParallelGrain(1000000, 16), 15680u);
        EXPECT_EQ(ParallelGrain(1000000, 4), 16384u);
        EXPECT_EQ(ParallelGrain(2000, 8), 256u);
        EXPECT_EQ(ParallelGrain(5000, 4), 320u);
        EXPECT_EQ(ParallelGrain(0, 4), 256u);
        EXPECT_EQ(ParallelGrain(5000, 0), ParallelGrain(5000, 1));
    }

    TEST(ParallelPlan, SparseItemSizeIsFixed)
    {
        EXPECT_EQ(Astra::Detail::SparseParallelItemEntries(), 1024u);
    }

    TEST(ParallelPlan, SplitsAHugeChunkAt64AlignedSteps)
    {
        const std::vector<uint32_t> counts{32767};
        ParallelRangePlan plan;
        BuildParallelRangePlan(counts, 16, plan);

        EXPECT_EQ(plan.grain, 512u);
        EXPECT_EQ(plan.totalEntities, 32767u);
        ASSERT_EQ(plan.ranges.size(), 64u);
        uint32_t next = 0;
        for (size_t i = 0; i < plan.ranges.size(); ++i)
        {
            const ParallelRange& r = plan.ranges[i];
            EXPECT_EQ(r.chunkSlot, 0u);
            EXPECT_EQ(r.begin, next);
            EXPECT_EQ(r.begin % 64, 0u);
            EXPECT_EQ(r.end - r.begin, i + 1 < plan.ranges.size() ? 512u : 511u);
            next = r.end;
        }
        EXPECT_EQ(next, 32767u);
        EXPECT_EQ(plan.ItemCount(), 64u);
    }

    TEST(ParallelPlan, HundredKPositionLayout)
    {
        const std::vector<uint32_t> counts{255, 255, 255, 381, 572, 858, 1287, 1930, 2895, 4343, 6514, 9771, 14657, 21985, 32767, 1275};
        struct Expect { uint32_t workers; size_t grain, ranges, items, largest; };
        const Expect cases[] = {
            {16, 1600, 72, 68, 1600},
            {8, 3136, 43, 38, 3008},
            {4, 6272, 28, 21, 5793},
        };
        for (const Expect& c : cases)
        {
            ParallelRangePlan plan;
            BuildParallelRangePlan(counts, c.workers, plan);
            EXPECT_EQ(plan.grain, c.grain) << c.workers;
            EXPECT_EQ(plan.ranges.size(), c.ranges) << c.workers;
            EXPECT_EQ(plan.ItemCount(), c.items) << c.workers;

            const std::vector<size_t> totals = ItemTotals(plan);
            size_t sum = 0;
            for (size_t t : totals) sum += t;
            EXPECT_EQ(sum, 100000u) << c.workers;
            const size_t largest = *std::max_element(totals.begin(), totals.end());
            EXPECT_EQ(largest, c.largest) << c.workers;
            if (c.workers == 16)
            {
                const double mean = double(sum) / double(totals.size());
                EXPECT_LE(double(largest) / mean, 1.09) << c.workers;
            }
        }
    }

    TEST(ParallelPlan, GroupsTinyChunks)
    {
        const std::vector<uint32_t> counts{100, 100, 100};
        ParallelRangePlan plan;
        BuildParallelRangePlan(counts, 8, plan);
        EXPECT_EQ(plan.grain, 256u);
        EXPECT_EQ(plan.ranges.size(), 3u);
        EXPECT_EQ(ItemTotals(plan), (std::vector<size_t>{200, 100}));
    }

    TEST(ParallelPlan, SkipsZeroCounts)
    {
        const std::vector<uint32_t> counts{0, 500, 0, 300};
        ParallelRangePlan plan;
        BuildParallelRangePlan(counts, 2, plan);
        size_t sum = 0;
        for (const ParallelRange& r : plan.ranges)
        {
            EXPECT_NE(r.chunkSlot, 0u);
            EXPECT_NE(r.chunkSlot, 2u);
            sum += r.end - r.begin;
        }
        EXPECT_EQ(sum, 800u);
        EXPECT_EQ(plan.totalEntities, 800u);
    }

    TEST(ParallelPlan, EmptyInputHasNoItems)
    {
        ParallelRangePlan plan;
        BuildParallelRangePlan(std::vector<uint32_t>{}, 4, plan);
        EXPECT_EQ(plan.ItemCount(), 0u);
        EXPECT_TRUE(plan.ranges.empty());

        BuildParallelRangePlan(std::vector<uint32_t>{0, 0}, 4, plan);
        EXPECT_EQ(plan.ItemCount(), 0u);
        EXPECT_TRUE(plan.ranges.empty());
        EXPECT_EQ(plan.totalEntities, 0u);
    }

    TEST(ParallelPlan, RebuildingReplacesThePreviousPlan)
    {
        ParallelRangePlan plan;
        BuildParallelRangePlan(std::vector<uint32_t>{5000, 5000}, 4, plan);
        ASSERT_GT(plan.ItemCount(), 1u);
        BuildParallelRangePlan(std::vector<uint32_t>{10}, 4, plan);
        EXPECT_EQ(plan.ranges.size(), 1u);
        EXPECT_EQ(plan.ItemCount(), 1u);
        EXPECT_EQ(plan.totalEntities, 10u);
    }

    // Every item holds at most one grain; two neighbouring items always hold more than one
    // grain together (otherwise the second would have joined the first); the ranges cover
    // every visited slot exactly once, in walk order; and every boundary inside a chunk is a
    // multiple of 64.
    TEST(ParallelPlan, ItemNeverExceedsGrain)
    {
        std::mt19937 rng(7);
        std::uniform_int_distribution<int> chunkCount(1, 40);
        std::uniform_int_distribution<uint32_t> slots(0, 40000);
        std::uniform_int_distribution<uint32_t> workers(1, 32);
        for (int layout = 0; layout < 200; ++layout)
        {
            std::vector<uint32_t> counts(static_cast<size_t>(chunkCount(rng)));
            for (uint32_t& c : counts)
                c = slots(rng);
            const uint32_t w = workers(rng);

            ParallelRangePlan plan;
            BuildParallelRangePlan(counts, w, plan);

            size_t total = 0;
            for (uint32_t c : counts) total += c;
            ASSERT_EQ(plan.totalEntities, total) << layout;
            ASSERT_EQ(plan.grain, ParallelGrain(total, w)) << layout;

            std::vector<uint32_t> covered(counts.size(), 0);
            uint32_t lastSlot = 0;
            for (size_t i = 0; i < plan.ranges.size(); ++i)
            {
                const ParallelRange& r = plan.ranges[i];
                ASSERT_LT(r.chunkSlot, counts.size()) << layout;
                ASSERT_GE(r.chunkSlot, lastSlot) << layout;
                lastSlot = r.chunkSlot;
                ASSERT_LT(r.begin, r.end) << layout;
                ASSERT_LE(r.end, counts[r.chunkSlot]) << layout;
                ASSERT_EQ(r.begin, covered[r.chunkSlot]) << layout;   // contiguous, ascending
                ASSERT_EQ(r.begin % 64, 0u) << layout;
                if (r.end != counts[r.chunkSlot])
                {
                    ASSERT_EQ(r.end % 64, 0u) << layout;
                }
                covered[r.chunkSlot] = r.end;
            }
            for (size_t s = 0; s < counts.size(); ++s)
                ASSERT_EQ(covered[s], counts[s]) << layout << " slot " << s;

            const std::vector<size_t> totals = ItemTotals(plan);
            for (size_t k = 0; k < totals.size(); ++k)
            {
                ASSERT_GT(totals[k], 0u) << layout;
                ASSERT_LE(totals[k], plan.grain) << layout;
                if (k + 1 < totals.size())
                {
                    ASSERT_GT(totals[k] + totals[k + 1], plan.grain) << layout;
                }
            }
            if (total > 0)
            {
                ASSERT_EQ(plan.itemStarts.front(), 0u) << layout;
                ASSERT_EQ(plan.itemStarts.back(), plan.ranges.size()) << layout;
            }
        }
    }
}
