#include <gtest/gtest.h>
#include <Astra/Astra.hpp>
#include <Astra/Registry/ParallelPlan.hpp>
#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "../Support/DiagnosticsTestGuards.hpp"
#include "../Support/TestWorkerPool.hpp"
#include "../Support/WorkDistribution.hpp"
#include "../TestComponents.hpp"

// Parallel walks cut their work into 64-aligned entity ranges, grouped into items of at
// most one grain. The chunk-level verdict and stamp run on the calling thread before any
// worker starts; workers only apply per-entity marks.
namespace
{
    using namespace Astra::Test;
    using Astra::Testing::MeasureWorkDistribution;
    using Astra::Testing::RecordingScheduler;
    using Astra::Testing::TestWorkerPool;

    template<typename... Ts>
    std::vector<Astra::Entity> MakeOneByOne(Astra::Registry& reg, size_t n)
    {
        std::vector<Astra::Entity> es;
        es.reserve(n);
        for (size_t i = 0; i < n; ++i)
            es.push_back(reg.CreateEntity<Ts...>());
        return es;
    }

    std::unordered_map<Astra::Entity::StorageType, size_t> IndexOf(const std::vector<Astra::Entity>& es)
    {
        std::unordered_map<Astra::Entity::StorageType, size_t> map;
        for (size_t i = 0; i < es.size(); ++i)
            map.emplace(es[i].GetValue(), i);
        return map;
    }

    std::unique_ptr<Astra::Registry> MakeRegistry(std::shared_ptr<Astra::IWorkScheduler> scheduler)
    {
        Astra::Registry::Config cfg;
        cfg.workScheduler = std::move(scheduler);
        return std::make_unique<Astra::Registry>(cfg);
    }

    struct GuardLog
    {
        int count = 0;
        std::vector<std::string> messages;
    };

    Astra::AssertAction LogAndContinue(const Astra::AssertContext& ctx, void* user) noexcept
    {
        auto* log = static_cast<GuardLog*>(user);
        ++log->count;
        if (ctx.message) log->messages.emplace_back(ctx.message);
        return Astra::AssertAction::Continue;
    }

    [[maybe_unused]] bool AnyMentions(const GuardLog& log, const std::string& needle)
    {
        return std::any_of(log.messages.begin(), log.messages.end(),
                           [&](const std::string& m) { return m.find(needle) != std::string::npos; });
    }

    TEST(ParallelRange, UnfilteredLargestUnitIsAtMostOneGrain)
    {
        for (const size_t n : {size_t{10000}, size_t{100000}})
        {
            for (const uint32_t w : {4u, 8u, 16u})
            {
                auto rec = std::make_shared<RecordingScheduler>(w);
                auto reg = MakeRegistry(rec);
                MakeOneByOne<Position>(*reg, n);
                auto view = reg->CreateView<Position>();

                const auto d = MeasureWorkDistribution(view, *rec);
                ASSERT_FALSE(d.overflow);
                EXPECT_EQ(d.total, n) << n << "/" << w;
                EXPECT_LE(d.maxUnit, Astra::Detail::ParallelGrain(n, w)) << n << "/" << w;
                EXPECT_LE(d.maxOverMean, 2.25) << n << "/" << w;
                EXPECT_GE(d.units, 2u * w) << n << "/" << w;
            }
        }
    }

    TEST(ParallelRange, UnfilteredWithOptionalAndTrackedYieldVisitsEachEntityOnce)
    {
        auto rec = std::make_shared<RecordingScheduler>(8);
        auto reg = MakeRegistry(rec);
        const std::vector<Astra::Entity> es = MakeOneByOne<TrackedPos>(*reg, 30000);
        for (size_t i = 0; i < es.size(); i += 3)
            ASSERT_TRUE(reg->AddComponent(es[i], Velocity{1.0f, 0.0f, 0.0f}));
        const auto index = IndexOf(es);

        const Astra::Tick t0 = reg->AdvanceTick();
        std::vector<uint8_t> visits(es.size(), 0);
        std::vector<uint8_t> sawVelocity(es.size(), 0);
        reg->CreateView<TrackedPos, Astra::Optional<Velocity>>().ParallelForEach(
            [&](Astra::Entity e, TrackedPos& p, Velocity* v)
            {
                p.x = 1.0f;
                const size_t i = index.at(e.GetValue());
                ++visits[i];
                sawVelocity[i] = v != nullptr;
            });

        EXPECT_GE(rec->DispatchCount(), 1u);
        for (size_t i = 0; i < es.size(); ++i)
        {
            ASSERT_EQ(visits[i], 1u) << i;
            EXPECT_EQ(sawVelocity[i] != 0, i % 3 == 0) << i;
            EXPECT_TRUE(reg->IsChanged<TrackedPos>(es[i], t0 - 1)) << i;
            EXPECT_FLOAT_EQ(std::as_const(*reg).GetComponent<TrackedPos>(es[i])->x, 1.0f);
        }
    }

    TEST(ParallelRange, UnfilteredMutableWalkStampsAndConstWalkDoesNot)
    {
        auto rec = std::make_shared<RecordingScheduler>(8);
        auto reg = MakeRegistry(rec);
        const std::vector<Astra::Entity> es = MakeOneByOne<Position>(*reg, 20000);

        Astra::Tick t = reg->AdvanceTick();
        reg->CreateView<const Position>().ParallelForEach([](const Position&) {});
        EXPECT_GE(rec->DispatchCount(), 1u);
        for (const Astra::Entity e : es)
            ASSERT_FALSE(reg->IsChanged<Position>(e, t - 1));

        t = reg->AdvanceTick();
        reg->CreateView<Position>().ParallelForEach([](Position& p) { p.y = 3.0f; });
        EXPECT_GE(rec->DispatchCount(), 2u);
        for (const Astra::Entity e : es)
        {
            ASSERT_TRUE(reg->IsChanged<Position>(e, t - 1));
            ASSERT_FLOAT_EQ(std::as_const(*reg).GetComponent<Position>(e)->y, 3.0f);
        }
    }

    TEST(ParallelRange, WithContextItemIndicesAreDenseAndOrderedByWalk)
    {
        auto rec = std::make_shared<RecordingScheduler>(8);
        auto reg = MakeRegistry(rec);
        MakeOneByOne<Position>(*reg, 50000);
        auto view = reg->CreateView<Position>();

        std::vector<Astra::Entity> serial;
        view.ForEach([&](Astra::Entity e, Position&) { serial.push_back(e); });

        std::mutex mutex;
        std::vector<uint32_t> factoryCalls;
        std::vector<std::pair<uint32_t, Astra::Entity>> records;
        const size_t n = view.ParallelForEachWithContext(
            [&](uint32_t w)
            {
                std::lock_guard lock(mutex);
                factoryCalls.push_back(w);
                return w;
            },
            [&](Astra::Entity e, Position&, uint32_t w)
            {
                std::lock_guard lock(mutex);
                records.emplace_back(w, e);
            });

        EXPECT_GE(n, 2u * 8u);
        ASSERT_EQ(n, factoryCalls.size());
        std::vector<uint32_t> sorted = factoryCalls;
        std::sort(sorted.begin(), sorted.end());
        for (size_t i = 0; i < sorted.size(); ++i)
            ASSERT_EQ(sorted[i], i);

        std::stable_sort(records.begin(), records.end(),
                         [](const auto& a, const auto& b) { return a.first < b.first; });
        ASSERT_EQ(records.size(), serial.size());
        for (size_t i = 0; i < serial.size(); ++i)
            ASSERT_EQ(records[i].second, serial[i]) << i;
    }

    TEST(ParallelRange, ParallelForEachTripsTheGuardOnAStructuralChange)
    {
        auto rec = std::make_shared<RecordingScheduler>(4);
        auto reg = MakeRegistry(rec);
        MakeOneByOne<Position>(*reg, 5000);
        const Astra::Entity bystander = reg->CreateEntity<Velocity>();

        GuardLog log;
        {
            Astra::Testing::ScopedAssertHandler guard(&LogAndContinue, &log);
            bool done = false;
            reg->CreateView<Position>().ParallelForEach([&](Position&)
            {
                if (done) return;
                done = true;
                (void)reg->AddComponent(bystander, PosS{});
            });
        }
#ifdef ASTRA_BUILD_DEBUG
        EXPECT_GE(log.count, 1);
        EXPECT_TRUE(AnyMentions(log, "ParallelForEach"));
#endif

        GuardLog logWithContext;
        {
            Astra::Testing::ScopedAssertHandler guard(&LogAndContinue, &logWithContext);
            bool done = false;
            (void)reg->CreateView<Position>().ParallelForEachWithContext(
                [](uint32_t w) { return w; },
                [&](Astra::Entity, Position&, uint32_t)
                {
                    if (done) return;
                    done = true;
                    (void)reg->RemoveComponent<PosS>(bystander);
                });
        }
#ifdef ASTRA_BUILD_DEBUG
        EXPECT_GE(logWithContext.count, 1);
        EXPECT_TRUE(AnyMentions(logWithContext, "ParallelForEach"));
#endif
    }

    TEST(ParallelRange, RealPoolUnfilteredTrackedWritesAreRaceFree)
    {
        auto reg = MakeRegistry(std::make_shared<TestWorkerPool>(4));
        const std::vector<Astra::Entity> es = MakeOneByOne<TrackedPos>(*reg, 100000);
        const Astra::Tick t = reg->AdvanceTick();
        reg->CreateView<TrackedPos>().ParallelForEach([](TrackedPos& p) { p.x = 1.0f; });
        for (const Astra::Entity e : es)
        {
            ASSERT_FLOAT_EQ(std::as_const(*reg).GetComponent<TrackedPos>(e)->x, 1.0f);
            ASSERT_TRUE(reg->IsChanged<TrackedPos>(e, t - 1));
        }
    }

    TEST(ParallelRange, SmallViewRunsSeriallyWithoutDispatch)
    {
        auto rec = std::make_shared<RecordingScheduler>(8);
        auto reg = MakeRegistry(rec);
        MakeOneByOne<Position>(*reg, 1000);
        size_t visits = 0;
        reg->CreateView<Position>().ParallelForEach([&](Position&) { ++visits; });
        EXPECT_EQ(rec->DispatchCount(), 0u);
        EXPECT_EQ(visits, 1000u);
    }

    TEST(ParallelRange, OneWorkerSchedulerDoesNotDispatch)
    {
        auto rec = std::make_shared<RecordingScheduler>(1);
        auto reg = MakeRegistry(rec);
        const std::vector<Astra::Entity> es = MakeOneByOne<Position>(*reg, 50000);
        const auto index = IndexOf(es);
        auto view = reg->CreateView<Position>();

        std::vector<uint8_t> visits(es.size(), 0);
        view.ParallelForEach([&](Astra::Entity e, Position&) { ++visits[index.at(e.GetValue())]; });
        EXPECT_EQ(rec->DispatchCount(), 0u);
        for (size_t i = 0; i < visits.size(); ++i)
            ASSERT_EQ(visits[i], 1u) << i;

        std::fill(visits.begin(), visits.end(), uint8_t{0});
        (void)view.ParallelForEachWithContext(
            [](uint32_t w) { return w; },
            [&](Astra::Entity e, Position&, uint32_t) { ++visits[index.at(e.GetValue())]; });
        EXPECT_EQ(rec->DispatchCount(), 0u);
        for (size_t i = 0; i < visits.size(); ++i)
            ASSERT_EQ(visits[i], 1u) << i;
    }

    TEST(ParallelRange, WithContextReturnValueWithoutScheduler)
    {
        Astra::Registry reg;
        const std::vector<Astra::Entity> es = MakeOneByOne<Position>(reg, 50000);
        const auto index = IndexOf(es);

        std::vector<uint32_t> counts;
        const Astra::EntityRecord* record = reg.GetArchetypeManager()->GetEntityRecord(es.front());
        ASSERT_NE(record, nullptr);
        for (const auto& chunk : record->archetype->GetChunks())
            counts.push_back(static_cast<uint32_t>(chunk->GetCount()));
        Astra::Detail::ParallelRangePlan expected;
        Astra::Detail::BuildParallelRangePlan(counts, 1, expected);

        std::vector<uint32_t> factoryCalls;
        std::vector<uint8_t> visits(es.size(), 0);
        const size_t n = reg.CreateView<Position>().ParallelForEachWithContext(
            Astra::Tick{0},
            [&](uint32_t w) { factoryCalls.push_back(w); return w; },
            [&](Astra::Entity e, Position&, uint32_t) { ++visits[index.at(e.GetValue())]; });

        EXPECT_EQ(n, expected.ItemCount());
        ASSERT_EQ(factoryCalls.size(), n);
        for (size_t i = 0; i < factoryCalls.size(); ++i)
            ASSERT_EQ(factoryCalls[i], i);
        for (size_t i = 0; i < visits.size(); ++i)
            ASSERT_EQ(visits[i], 1u) << i;
    }

    TEST(ParallelRange, BodyMayGetComponentOnItsEntity)
    {
        auto reg = MakeRegistry(std::make_shared<TestWorkerPool>(4));
        const std::vector<Astra::Entity> es = MakeOneByOne<Position>(*reg, 100000);
        const Astra::Tick t = reg->AdvanceTick();
        reg->CreateView<const Position>().ParallelForEach([&](Astra::Entity e, const Position&)
        {
            reg->GetComponent<Position>(e)->x = 2.0f;
            (void)reg->IsChanged<Position>(e, t - 1);
        });
        for (const Astra::Entity e : es)
        {
            ASSERT_FLOAT_EQ(std::as_const(*reg).GetComponent<Position>(e)->x, 2.0f);
            ASSERT_TRUE(reg->IsChanged<Position>(e, t - 1));
        }
    }
}
