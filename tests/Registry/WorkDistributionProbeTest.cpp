#include <gtest/gtest.h>
#include <Astra/Astra.hpp>
#include <iostream>
#include <numeric>
#include "../Support/TestWorkerPool.hpp"
#include "../Support/WorkDistribution.hpp"
#include "../TestComponents.hpp"

namespace
{
    using namespace Astra::Test;
    using Astra::Testing::MeasureWorkDistribution;
    using Astra::Testing::RecordedCall;
    using Astra::Testing::RecordingScheduler;
    using Astra::Testing::TestWorkerPool;

    template<typename... Ts>
    void MakeOneByOne(Astra::Registry& reg, size_t n)
    {
        for (size_t i = 0; i < n; ++i)
            reg.CreateEntity<Ts...>();
    }

    size_t Sum(const std::vector<size_t>& v)
    {
        return std::accumulate(v.begin(), v.end(), size_t{0});
    }

    TEST(WorkDistributionProbe, InlineSchedulerCutsByMinBatchInOrder)
    {
        RecordingScheduler s(4);
        s.ParallelFor(10, 3, [](size_t, size_t, uint32_t) {});

        const auto calls = s.TakeCalls();
        ASSERT_EQ(calls.size(), 4u);
        const RecordedCall expected[] = {{0, 3, 0}, {3, 6, 1}, {6, 9, 2}, {9, 10, 3}};
        for (size_t i = 0; i < 4; ++i)
        {
            EXPECT_EQ(calls[i].begin, expected[i].begin);
            EXPECT_EQ(calls[i].end, expected[i].end);
            EXPECT_EQ(calls[i].worker, expected[i].worker);
        }
        EXPECT_EQ(s.WorkerCount(), 4u);
        EXPECT_EQ(s.DispatchCount(), 1u);
    }

    TEST(WorkDistributionProbe, WrapsAnInnerPoolAndCoversTheRangeOnce)
    {
        RecordingScheduler s(0, std::make_shared<TestWorkerPool>(3));
        s.ParallelFor(1000, 7, [](size_t, size_t, uint32_t) {});

        auto calls = s.TakeCalls();
        std::sort(calls.begin(), calls.end(),
                  [](const RecordedCall& a, const RecordedCall& b) { return a.begin < b.begin; });
        size_t next = 0;
        for (const RecordedCall& c : calls)
        {
            EXPECT_EQ(c.begin, next);
            EXPECT_GT(c.end, c.begin);
            next = c.end;
        }
        EXPECT_EQ(next, 1000u);
        EXPECT_EQ(s.WorkerCount(), 4u);
    }

    TEST(WorkDistributionProbe, CountsEveryEntityOnce)
    {
        auto rec = std::make_shared<RecordingScheduler>(8);
        Astra::Registry::Config cfg;
        cfg.workScheduler = rec;
        Astra::Registry reg(cfg);
        MakeOneByOne<Position>(reg, 20000);

        auto view = reg.CreateView<Position>();
        const auto d = MeasureWorkDistribution(view, *rec);
        EXPECT_FALSE(d.overflow);
        EXPECT_EQ(d.total, 20000u);
        EXPECT_EQ(Sum(d.unitEntities), d.total);
        EXPECT_EQ(Sum(d.itemEntities), d.total);
        EXPECT_EQ(d.units, d.unitEntities.size());
    }

    TEST(WorkDistributionProbe, FlagsItemOverflow)
    {
        auto rec = std::make_shared<RecordingScheduler>(8);
        Astra::Registry::Config cfg;
        cfg.workScheduler = rec;
        Astra::Registry reg(cfg);
        MakeOneByOne<Position>(reg, 20000);

        auto view = reg.CreateView<Position>();
        const auto d = MeasureWorkDistribution(view, *rec, 0, 1);
        EXPECT_TRUE(d.overflow);
    }

    TEST(WorkDistributionProbe, ReportsBaseline)
    {
        struct Case { const char* name; size_t n; bool withVelocity; };
        const Case cases[] = {
            {"Position/10K", 10000, false},
            {"Position/100K", 100000, false},
            {"Position+Velocity/10K", 10000, true},
        };
        for (const Case& c : cases)
        {
            auto rec = std::make_shared<RecordingScheduler>(16);
            Astra::Registry::Config cfg;
            cfg.workScheduler = rec;
            Astra::Registry reg(cfg);
            if (c.withVelocity)
            {
                MakeOneByOne<Position, Velocity>(reg, c.n);
                auto view = reg.CreateView<Position, Velocity>();
                const auto d = MeasureWorkDistribution(view, *rec);
                EXPECT_EQ(d.total, c.n);
                RecordProperty(std::string(c.name) + ".maxShare", std::to_string(d.maxShare));
                std::cout << "[baseline] " << c.name << " units=" << d.units << " maxUnit=" << d.maxUnit
                          << " maxShare=" << d.maxShare << " maxOverMean=" << d.maxOverMean << "\n";
            }
            else
            {
                MakeOneByOne<Position>(reg, c.n);
                auto view = reg.CreateView<Position>();
                const auto d = MeasureWorkDistribution(view, *rec);
                EXPECT_EQ(d.total, c.n);
                RecordProperty(std::string(c.name) + ".maxShare", std::to_string(d.maxShare));
                std::cout << "[baseline] " << c.name << " units=" << d.units << " maxUnit=" << d.maxUnit
                          << " maxShare=" << d.maxShare << " maxOverMean=" << d.maxOverMean << "\n";
            }
        }
    }
}
