#include <gtest/gtest.h>
#include <Astra/Astra.hpp>
#include <Astra/Registry/ParallelPlan.hpp>
#include <algorithm>
#include <atomic>
#include <cstdint>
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

    // A non-const Optional<T> stamps T's column on the chunks that hold T, from the calling
    // thread; a const Optional<T> stamps nothing.
    TEST(ParallelRange, MutableOptionalStampsPresentColumnsOnly)
    {
        auto rec = std::make_shared<RecordingScheduler>(8);
        auto reg = MakeRegistry(rec);
        const std::vector<Astra::Entity> es = MakeOneByOne<Position>(*reg, 20000);
        for (size_t i = 0; i < es.size(); i += 3)
            ASSERT_TRUE(reg->AddComponent(es[i], Velocity{}));

        Astra::Tick t = reg->AdvanceTick();
        reg->CreateView<const Position, Astra::Optional<Velocity>>().ParallelForEach([](const Position&, Velocity*) {});
        EXPECT_GE(rec->DispatchCount(), 1u);
        for (size_t i = 0; i < es.size(); i += 3)
            ASSERT_TRUE(reg->IsChanged<Velocity>(es[i], t - 1)) << i;

        t = reg->AdvanceTick();
        reg->CreateView<const Position, Astra::Optional<const Velocity>>().ParallelForEach([](const Position&, const Velocity*) {});
        EXPECT_GE(rec->DispatchCount(), 2u);
        for (size_t i = 0; i < es.size(); i += 3)
            ASSERT_FALSE(reg->IsChanged<Velocity>(es[i], t - 1)) << i;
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

    // ---- Serial/parallel parity ----

    // Every entity of the registry, archetypes in manager order, chunks and slots ascending.
    std::vector<Astra::Entity> AllEntities(Astra::Registry& reg)
    {
        std::vector<Astra::Entity> out;
        for (auto* archetype : reg.GetArchetypeManager()->GetArchetypes())
            for (const auto& chunk : archetype->GetChunks())
                for (size_t i = 0; i < chunk->GetCount(); ++i)
                    out.push_back(chunk->GetEntities()[i]);
        return out;
    }

    // Every chunk's column versions, archetypes in manager order.
    std::vector<Astra::Tick> AllColumnVersions(Astra::Registry& reg)
    {
        std::vector<Astra::Tick> out;
        for (auto* archetype : reg.GetArchetypeManager()->GetArchetypes())
        {
            const int columns = archetype->GetColumnMeta().columnCount;
            out.push_back(static_cast<Astra::Tick>(archetype->GetChunks().size()));
            for (const auto& chunk : archetype->GetChunks())
                for (int c = 0; c < columns; ++c)
                    out.push_back(chunk->GetColumnVersion(c));
        }
        return out;
    }

    template<typename T>
    void CountTickMismatches(Astra::Registry& a, Astra::Registry& b, Astra::Entity e, Astra::Tick since,
                             size_t& mismatches, std::string& first)
    {
        const bool changed = a.IsChanged<T>(e, since) != b.IsChanged<T>(e, since);
        const bool added = a.IsAdded<T>(e, since) != b.IsAdded<T>(e, since);
        if ((changed || added) && mismatches++ == 0)
            first = std::string(changed ? "IsChanged" : "IsAdded") + " differs for entity " + std::to_string(e.GetValue());
    }

    // Builds two registries from the same Config, the second with an inline
    // RecordingScheduler(workers). `populate(Registry&) -> Tick` fills one and returns the
    // `since` tick of the walk; it ends with AdvanceTick(), so the walk's stamps are newer
    // than anything populate wrote. `serial` and `parallel` run the walk and collect the
    // visited entities. Compares the visited sets, every chunk's column versions, and
    // IsChanged/IsAdded of every probed type Ts for every entity at the walk tick.
    template<typename... Ts, typename Populate, typename Serial, typename Parallel>
    void ExpectSerialParallelParity(Populate populate, Serial serial, Parallel parallel, uint32_t workers,
                                    const Astra::Registry::Config& base = {})
    {
        Astra::Registry::Config serialConfig = base;
        serialConfig.workScheduler = nullptr;
        Astra::Registry a(serialConfig);
        auto rec = std::make_shared<RecordingScheduler>(workers);
        Astra::Registry::Config parallelConfig = base;
        parallelConfig.workScheduler = rec;
        Astra::Registry b(parallelConfig);

        const Astra::Tick since = populate(a);
        ASSERT_EQ(populate(b), since);
        const Astra::Tick walkTick = a.CurrentTick();
        ASSERT_EQ(b.CurrentTick(), walkTick);
        const std::vector<Astra::Entity> entities = AllEntities(a);
        ASSERT_EQ(AllEntities(b), entities);

        std::vector<Astra::Entity> va, vb;
        serial(a, since, va);
        parallel(b, since, vb);
        EXPECT_GE(rec->DispatchCount(), 1u) << "the parallel walk did not dispatch";
        EXPECT_FALSE(va.empty());

        std::sort(va.begin(), va.end());
        std::sort(vb.begin(), vb.end());
        EXPECT_EQ(std::adjacent_find(vb.begin(), vb.end()), vb.end()) << "an entity was visited twice";
        EXPECT_EQ(vb.size(), va.size());
        EXPECT_TRUE(va == vb) << "visited sets differ";

        EXPECT_TRUE(AllColumnVersions(a) == AllColumnVersions(b)) << "chunk column versions differ";

        size_t mismatches = 0;
        std::string first;
        for (const Astra::Entity e : entities)
            (CountTickMismatches<Ts>(a, b, e, walkTick - 1, mismatches, first), ...);
        EXPECT_EQ(mismatches, 0u) << first;
    }

    // The serial and the parallel walk of View<Q...> through Since(since), recording every
    // visited entity and passing the yields on to `body`.
    template<typename... Q, typename Body>
    auto SerialWalk(Body body)
    {
        return [body](Astra::Registry& reg, Astra::Tick since, std::vector<Astra::Entity>& out)
        {
            reg.CreateView<Q...>().Since(since).ForEach([&](Astra::Entity e, auto&&... args)
            {
                out.push_back(e);
                body(args...);
            });
        };
    }

    template<typename... Q, typename Body>
    auto ParallelWalk(Body body)
    {
        return [body](Astra::Registry& reg, Astra::Tick since, std::vector<Astra::Entity>& out)
        {
            std::mutex mutex;
            reg.CreateView<Q...>().Since(since).ParallelForEach([&](Astra::Entity e, auto&&... args)
            {
                body(args...);
                std::lock_guard lock(mutex);
                out.push_back(e);
            });
        };
    }

    // The entities of chunk `chunkIndex` of `e`'s archetype.
    std::vector<Astra::Entity> ChunkEntitiesOf(Astra::Registry& reg, Astra::Entity e, size_t chunkIndex)
    {
        const Astra::EntityRecord* record = reg.GetArchetypeManager()->GetEntityRecord(e);
        std::vector<Astra::Entity> out;
        if (!record || chunkIndex >= record->archetype->GetChunks().size())
            return out;
        const auto& chunk = record->archetype->GetChunks()[chunkIndex];
        for (size_t i = 0; i < chunk->GetCount(); ++i)
            out.push_back(chunk->GetEntities()[i]);
        return out;
    }

    size_t ChunkCountOf(Astra::Registry& reg, Astra::Entity e)
    {
        return reg.GetArchetypeManager()->GetEntityRecord(e)->archetype->GetChunks().size();
    }

    // <Position, Hierarchy> one at a time; Hierarchy disabled on every other entity and on
    // every entity of chunks 0 and 3, so those two chunks are rejected whole.
    Astra::Tick PopulateHalfDisabled(Astra::Registry& reg, size_t n)
    {
        const std::vector<Astra::Entity> es = MakeOneByOne<Position, Hierarchy>(reg, n);
        for (size_t i = 0; i < es.size(); i += 2)
            (void)reg.SetEnabled<Hierarchy>(es[i], false);
        EXPECT_GE(ChunkCountOf(reg, es.front()), 4u);
        for (const size_t chunk : {size_t{0}, size_t{3}})
            for (const Astra::Entity e : ChunkEntitiesOf(reg, es.front(), chunk))
                (void)reg.SetEnabled<Hierarchy>(e, false);
        return reg.AdvanceTick() - 1;
    }

    // <Position, Velocity> one at a time; Velocity written through Modified<Velocity> on the
    // entities of chunks `c0` and `c1` only (SIZE_MAX: the two largest chunks).
    Astra::Tick PopulateChangedUntracked(Astra::Registry& reg, size_t n, size_t c0, size_t c1)
    {
        const std::vector<Astra::Entity> es = MakeOneByOne<Position, Velocity>(reg, n);
        const Astra::Tick t = reg.AdvanceTick();
        if (c0 == SIZE_MAX)
        {
            const auto& chunks = reg.GetArchetypeManager()->GetEntityRecord(es.front())->archetype->GetChunks();
            std::vector<size_t> order(chunks.size());
            for (size_t i = 0; i < order.size(); ++i) order[i] = i;
            std::stable_sort(order.begin(), order.end(),
                             [&](size_t x, size_t y) { return chunks[x]->GetCount() > chunks[y]->GetCount(); });
            c0 = order[0];
            c1 = order[1];
        }
        for (const size_t chunk : {c0, c1})
            for (const Astra::Entity e : ChunkEntitiesOf(reg, es.front(), chunk))
                EXPECT_TRUE(reg.Modified<Velocity>(e));
        reg.AdvanceTick();
        return t - 1;
    }

    // TrackedPos one at a time; every 10th entity marked through Modified<TrackedPos>.
    Astra::Tick PopulateTrackedTenth(Astra::Registry& reg, size_t n)
    {
        const std::vector<Astra::Entity> es = MakeOneByOne<TrackedPos>(reg, n);
        const Astra::Tick t = reg.AdvanceTick();
        for (size_t i = 0; i < es.size(); i += 10)
            EXPECT_TRUE(reg.Modified<TrackedPos>(es[i]));
        reg.AdvanceTick();
        return t - 1;
    }

    constexpr size_t kParityEntities = 20000;

    TEST(ParallelRangeParity, EnabledRequiredHalfDisabled)
    {
        ExpectSerialParallelParity<Position, Hierarchy>(
            [](Astra::Registry& r) { return PopulateHalfDisabled(r, kParityEntities); },
            SerialWalk<Position, Hierarchy>([](Position& p, Hierarchy&) { p.x += 1.0f; }),
            ParallelWalk<Position, Hierarchy>([](Position& p, Hierarchy&) { p.x += 1.0f; }), 8);
    }

    TEST(ParallelRangeParity, IncludeDisabled)
    {
        ExpectSerialParallelParity<Position, Hierarchy>(
            [](Astra::Registry& r) { return PopulateHalfDisabled(r, kParityEntities); },
            SerialWalk<Position, Astra::IncludeDisabled<Hierarchy>>([](Position& p, auto&&...) { p.x += 1.0f; }),
            ParallelWalk<Position, Astra::IncludeDisabled<Hierarchy>>([](Position& p, auto&&...) { p.x += 1.0f; }), 8);
    }

    TEST(ParallelRangeParity, EnabledOptional)
    {
        ExpectSerialParallelParity<Position, Hierarchy>(
            [](Astra::Registry& r) { return PopulateHalfDisabled(r, kParityEntities); },
            SerialWalk<Position, Astra::Optional<Hierarchy>>([](Position& p, Hierarchy* h) { p.x += h ? 1.0f : 2.0f; }),
            ParallelWalk<Position, Astra::Optional<Hierarchy>>([](Position& p, Hierarchy* h) { p.x += h ? 1.0f : 2.0f; }), 8);
    }

    TEST(ParallelRangeParity, ChangedUntracked)
    {
        ExpectSerialParallelParity<Velocity, Position>(
            [](Astra::Registry& r) { return PopulateChangedUntracked(r, kParityEntities, 1, 4); },
            SerialWalk<const Velocity, Position, Astra::Changed<Velocity>>([](const Velocity&, Position& p) { p.x += 1.0f; }),
            ParallelWalk<const Velocity, Position, Astra::Changed<Velocity>>([](const Velocity&, Position& p) { p.x += 1.0f; }), 8);
    }

    TEST(ParallelRangeParity, ChangedTrackedWritingSameType)
    {
        ExpectSerialParallelParity<TrackedPos>(
            [](Astra::Registry& r) { return PopulateTrackedTenth(r, kParityEntities); },
            SerialWalk<TrackedPos, Astra::Changed<TrackedPos>>([](TrackedPos& p) { p.x += 1.0f; }),
            ParallelWalk<TrackedPos, Astra::Changed<TrackedPos>>([](TrackedPos& p) { p.x += 1.0f; }), 8);
    }

    TEST(ParallelRangeParity, AddedTracked)
    {
        ExpectSerialParallelParity<TrackedPos>(
            [](Astra::Registry& r)
            {
                MakeOneByOne<TrackedPos>(r, kParityEntities / 2);
                const Astra::Tick t = r.AdvanceTick();
                MakeOneByOne<TrackedPos>(r, kParityEntities / 2);
                r.AdvanceTick();
                return t - 1;
            },
            SerialWalk<const TrackedPos, Astra::Added<TrackedPos>>([](const TrackedPos&) {}),
            ParallelWalk<const TrackedPos, Astra::Added<TrackedPos>>([](const TrackedPos&) {}), 8);
    }

    TEST(ParallelRangeParity, EnabledTrackedUnion)
    {
        ExpectSerialParallelParity<TrackedVel>(
            [](Astra::Registry& r)
            {
                const std::vector<Astra::Entity> es = MakeOneByOne<TrackedVel>(r, kParityEntities);
                const Astra::Tick t = r.AdvanceTick();
                for (size_t i = 0; i < es.size(); i += 3)
                    (void)r.SetEnabled<TrackedVel>(es[i], false);
                for (size_t i = 0; i < es.size(); i += 5)
                    EXPECT_TRUE(r.Modified<TrackedVel>(es[i]));
                r.AdvanceTick();
                return t - 1;
            },
            SerialWalk<TrackedVel, Astra::Changed<TrackedVel>>([](TrackedVel& v) { v.dx += 1.0f; }),
            ParallelWalk<TrackedVel, Astra::Changed<TrackedVel>>([](TrackedVel& v) { v.dx += 1.0f; }), 8);
    }

    TEST(ParallelRange, FilteredLargestUnitIsAtMostOneGrain)
    {
        auto rec = std::make_shared<RecordingScheduler>(8);
        auto reg = MakeRegistry(rec);
        PopulateHalfDisabled(*reg, 100000);

        size_t visitedSlots = 0;
        const Astra::EntityRecord* record = reg->GetArchetypeManager()->GetEntityRecord(AllEntities(*reg).front());
        const int col = record->archetype->GetColumnMeta().idToColumn[Astra::TypeID<Hierarchy>::Value()];
        for (const auto& chunk : record->archetype->GetChunks())
            if (chunk->GetDisabledCount(col) != chunk->GetCount())
                visitedSlots += chunk->GetCount();

        auto view = reg->CreateView<Position, Hierarchy>();
        const auto d = MeasureWorkDistribution(view, *rec);
        ASSERT_FALSE(d.overflow);
        EXPECT_GE(d.units, 2u);
        EXPECT_LE(d.maxUnit, Astra::Detail::ParallelGrain(visitedSlots, 8));
    }

    TEST(ParallelRange, RejectedChunksAreNotDispatched)
    {
        auto rec = std::make_shared<RecordingScheduler>(8);
        auto reg = MakeRegistry(rec);
        const Astra::Tick since = PopulateChangedUntracked(*reg, 100000, SIZE_MAX, SIZE_MAX);

        size_t expected = 0;
        for (const Astra::Entity e : AllEntities(*reg))
            expected += reg->IsChanged<Velocity>(e, since) ? 1 : 0;
        ASSERT_GT(expected, Astra::Detail::kParallelMinEntities);

        auto view = reg->CreateView<const Velocity, Position, Astra::Changed<Velocity>>();
        const auto d = MeasureWorkDistribution(view, *rec, since);
        ASSERT_FALSE(d.overflow);
        EXPECT_EQ(d.total, expected);
        for (size_t u = 0; u < d.unitEntities.size(); ++u)
            EXPECT_GE(d.unitEntities[u], 1u) << "unit " << u << " visited nothing";
        const size_t grain = Astra::Detail::ParallelGrain(expected, 8);
        EXPECT_LE(d.units, 2 * ((expected + grain - 1) / grain) + 1);
    }

    TEST(ParallelRange, RealPoolChangedTrackedIsRaceFree)
    {
        Astra::Registry twin;
        const Astra::Tick twinSince = PopulateTrackedTenth(twin, 100000);
        std::vector<Astra::Entity> serial;
        SerialWalk<TrackedPos, Astra::Changed<TrackedPos>>([](TrackedPos& p) { p.x = 1.0f; })(twin, twinSince, serial);

        auto reg = MakeRegistry(std::make_shared<TestWorkerPool>(4));
        const Astra::Tick since = PopulateTrackedTenth(*reg, 100000);
        ASSERT_EQ(since, twinSince);
        std::vector<Astra::Entity> parallel;
        ParallelWalk<TrackedPos, Astra::Changed<TrackedPos>>([](TrackedPos& p) { p.x = 1.0f; })(*reg, since, parallel);

        std::sort(serial.begin(), serial.end());
        std::sort(parallel.begin(), parallel.end());
        EXPECT_EQ(serial.size(), 10000u);
        EXPECT_TRUE(serial == parallel);
        const Astra::Tick walk = reg->CurrentTick();
        for (const Astra::Entity e : parallel)
            ASSERT_TRUE(reg->IsChanged<TrackedPos>(e, walk - 1));
    }
}
