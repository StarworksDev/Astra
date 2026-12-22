#include <gtest/gtest.h>
#include <atomic>
#include <memory>
#include <utility>
#include <vector>
#include <Astra/Astra.hpp>
#include "../Support/TestWorkerPool.hpp"
#include "../TestComponents.hpp"

// A parallel body may call the Registry's write calls (non-const GetComponent, Modified,
// SetIfNeq) and its change queries (IsChanged, IsAdded) on the entity it visits while
// other workers do the same on other entities of the same chunk, Universal page or Sparse
// set. The shared tick slots those calls reach (a chunk column version, a Universal page
// version, a Sparse coarse version) are written and read with relaxed atomics. These
// tests drive that from several threads; the thread-sanitizer lane is what sees a plain
// access there.
namespace
{
    using namespace Astra::Test;
    using Astra::Testing::TestWorkerPool;

    std::vector<Astra::Entity> MakeOneByOne(Astra::Registry& reg, size_t n)
    {
        std::vector<Astra::Entity> es;
        es.reserve(n);
        for (size_t i = 0; i < n; ++i)
            es.push_back(reg.CreateEntity<Position>());
        return es;
    }

    TEST(ParallelRegistryWrite, GetComponentStampsTheColumn)
    {
        Astra::Registry reg;
        const Astra::Entity e = reg.CreateEntity<Position>();
        const Astra::Tick t = reg.AdvanceTick();
        reg.GetComponent<Position>(e)->x = 1.0f;
        EXPECT_TRUE(reg.IsChanged<Position>(e, t - 1));
        EXPECT_TRUE(reg.IsAdded<Position>(e, t - 1));   // untracked: the column version answers both
    }

    TEST(ParallelRegistryWrite, ModifiedFromWorkersOnOneChunkIsRaceFree)
    {
        Astra::Registry reg;
        constexpr size_t kCount = 4096;
        const std::vector<Astra::Entity> es = MakeOneByOne(reg, kCount);
        const Astra::Tick t = reg.AdvanceTick();

        // 64-entity batches are much smaller than the large chunks of the ramp, so several
        // workers stamp the same chunk column at once.
        auto pool = std::make_shared<TestWorkerPool>(4);
        std::atomic<size_t> seenChanged{0};
        pool->ParallelFor(kCount, 64, [&](size_t begin, size_t end, uint32_t)
        {
            for (size_t i = begin; i < end; ++i)
            {
                const Astra::Entity e = es[i];
                reg.GetComponent<Position>(e)->x = 1.0f;
                (void)reg.Modified<Position>(e);
                (void)reg.SetIfNeq(e, Position{1.0f, 2.0f, 0.0f});
                if (reg.IsChanged<Position>(e, t - 1) && reg.IsAdded<Position>(e, t - 1))
                    seenChanged.fetch_add(1, std::memory_order_relaxed);
            }
        });

        EXPECT_EQ(seenChanged.load(), kCount);
        for (const Astra::Entity e : es)
        {
            const Position* p = std::as_const(reg).GetComponent<Position>(e);
            ASSERT_NE(p, nullptr);
            EXPECT_FLOAT_EQ(p->x, 1.0f);
            EXPECT_FLOAT_EQ(p->y, 2.0f);
            EXPECT_TRUE(reg.IsChanged<Position>(e, t - 1));
        }
    }

    TEST(ParallelRegistryWrite, UniversalAndSparseFromWorkersAreRaceFree)
    {
        Astra::Registry::Config cfg;
        cfg.AddUniversal<Health>();
        Astra::Registry reg(cfg);
        constexpr size_t kCount = 4096;
        const std::vector<Astra::Entity> es = MakeOneByOne(reg, kCount);
        for (const Astra::Entity e : es)
            ASSERT_TRUE(reg.AddComponent(e, PosS{0.0f, 0.0f, 0.0f}));
        const Astra::Tick t = reg.AdvanceTick();

        // Neighbouring entities share a Universal page, and every PosS element shares the
        // component's one coarse version.
        auto pool = std::make_shared<TestWorkerPool>(4);
        std::atomic<size_t> seenChanged{0};
        pool->ParallelFor(kCount, 64, [&](size_t begin, size_t end, uint32_t)
        {
            for (size_t i = begin; i < end; ++i)
            {
                const Astra::Entity e = es[i];
                reg.GetComponent<Health>(e)->current = 1;
                (void)reg.Modified<Health>(e);
                (void)reg.SetIfNeq(e, Health{1, 5});
                reg.GetComponent<PosS>(e)->x = 1.0f;
                (void)reg.Modified<PosS>(e);
                (void)reg.SetIfNeq(e, PosS{1.0f, 3.0f, 0.0f});
                if (reg.IsChanged<Health>(e, t - 1) && reg.IsAdded<Health>(e, t - 1) &&
                    reg.IsChanged<PosS>(e, t - 1) && reg.IsAdded<PosS>(e, t - 1))
                    seenChanged.fetch_add(1, std::memory_order_relaxed);
            }
        });

        EXPECT_EQ(seenChanged.load(), kCount);
        for (const Astra::Entity e : es)
        {
            const Health* h = std::as_const(reg).GetComponent<Health>(e);
            const PosS* s = std::as_const(reg).GetComponent<PosS>(e);
            ASSERT_NE(h, nullptr);
            ASSERT_NE(s, nullptr);
            EXPECT_EQ(h->current, 1);
            EXPECT_EQ(h->max, 5);
            EXPECT_FLOAT_EQ(s->x, 1.0f);
            EXPECT_FLOAT_EQ(s->y, 3.0f);
            EXPECT_TRUE(reg.IsChanged<Health>(e, t - 1));
            EXPECT_TRUE(reg.IsChanged<PosS>(e, t - 1));
        }
    }
}
