#include <gtest/gtest.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <Astra/Component/ComponentIdTable.hpp>

// Raw ids only, written relative to the threshold so that changing it changes no test.

namespace
{
    using Astra::ComponentID;
    using Astra::ComponentIdTable;
    using Astra::INVALID_COMPONENT;

    constexpr ComponentID H = Astra::kHotComponentThreshold;

    TEST(ComponentIdTable, HotFindNeverNull)
    {
        auto table = std::make_unique<ComponentIdTable<int>>();
        ASSERT_NE(table->Find(0), nullptr);
        ASSERT_NE(table->Find(H - 1), nullptr);
        EXPECT_EQ(*table->Find(0), 0);
        EXPECT_EQ(*table->Find(H - 1), 0);
        EXPECT_EQ(table->AllocatedColdPages(), 0u);
    }

    TEST(ComponentIdTable, ColdFindIsNullUntilCreated)
    {
        auto table = std::make_unique<ComponentIdTable<int>>();
        EXPECT_EQ(table->Find(H), nullptr);
        table->GetOrCreate(H + 44) = 7;
        ASSERT_NE(table->Find(H + 44), nullptr);
        EXPECT_EQ(*table->Find(H + 44), 7);
        ASSERT_NE(table->Find(H), nullptr);   // same page
        EXPECT_EQ(*table->Find(H), 0);
        EXPECT_EQ(table->Find(H * 2), nullptr);
        EXPECT_EQ(table->AllocatedColdPages(), 1u);

        const ComponentIdTable<int>& constTable = *table;
        ASSERT_NE(constTable.Find(H + 44), nullptr);
        EXPECT_EQ(*constTable.Find(H + 44), 7);
        EXPECT_EQ(constTable.Find(H * 2), nullptr);
    }

    TEST(ComponentIdTable, InvalidIdRefused)
    {
        auto table = std::make_unique<ComponentIdTable<int>>();
        EXPECT_EQ(table->Find(INVALID_COMPONENT), nullptr);
        table->GetOrCreate(65534) = 3;
        EXPECT_EQ(table->AllocatedColdPages(), 1u);
        EXPECT_EQ(*table->Find(65534), 3);
        // The last page now exists, and still never hands out INVALID_COMPONENT's slot.
        EXPECT_EQ(table->Find(INVALID_COMPONENT), nullptr);
    }

    TEST(ComponentIdTable, PointersStableAcrossGrowth)
    {
        auto table = std::make_unique<ComponentIdTable<int>>();
        int* hot = &table->GetOrCreate(10);
        int* cold = &table->GetOrCreate(H + 44);
        *hot = 11;
        *cold = 22;
        // One id in each of 200 other pages.
        for (std::size_t p = 2; p < 202; ++p)
            table->GetOrCreate(static_cast<ComponentID>(p * H + 1)) = int(p);
        EXPECT_EQ(table->AllocatedColdPages(), 201u);
        EXPECT_EQ(&table->GetOrCreate(10), hot);
        EXPECT_EQ(table->Find(H + 44), cold);
        EXPECT_EQ(*hot, 11);
        EXPECT_EQ(*cold, 22);
    }

    TEST(ComponentIdTable, ForEachAllocatedAscending)
    {
        auto table = std::make_unique<ComponentIdTable<int>>();
        table->GetOrCreate(3) = 30;
        table->GetOrCreate(H * 2 + 60) = 700;
        table->GetOrCreate(H + 44) = 300;

        std::vector<ComponentID> ids;
        std::vector<std::pair<ComponentID, int>> values;
        table->ForEachAllocated([&](ComponentID id, int& v)
        {
            ids.push_back(id);
            if (v != 0)
                values.emplace_back(id, v);
        });
        ASSERT_EQ(ids.size(), std::size_t(H) * 3);
        for (std::size_t i = 0; i < ids.size(); ++i)
            ASSERT_EQ(ids[i], ComponentID(i)) << i;
        const std::vector<std::pair<ComponentID, int>> expected{
            {ComponentID(3), 30}, {ComponentID(H + 44), 300}, {ComponentID(H * 2 + 60), 700}};
        EXPECT_EQ(values, expected);

        // The const walk sees the same slots.
        std::size_t constCount = 0;
        static_cast<const ComponentIdTable<int>&>(*table).ForEachAllocated([&](ComponentID, const int&) { ++constCount; });
        EXPECT_EQ(constCount, ids.size());
    }

    TEST(ComponentIdTable, ForEachSkipsInvalidId)
    {
        auto table = std::make_unique<ComponentIdTable<int>>();
        table->GetOrCreate(65534) = 1;
        ComponentID last = 0;
        std::size_t count = 0;
        table->ForEachAllocated([&](ComponentID id, int&) { last = id; ++count; });
        EXPECT_EQ(last, 65534);
        EXPECT_EQ(count, std::size_t(H) + std::size_t(H) - 1);
    }

    TEST(ComponentIdTable, MoveStealsPages)
    {
        auto source = std::make_unique<ComponentIdTable<int>>();
        source->GetOrCreate(5) = 50;
        source->GetOrCreate(H + 44) = 300;
        int* coldBefore = source->Find(H + 44);

        auto target = std::make_unique<ComponentIdTable<int>>(std::move(*source));
        EXPECT_EQ(source->Find(H + 44), nullptr);
        EXPECT_EQ(*source->Find(5), 0);
        EXPECT_EQ(source->AllocatedColdPages(), 0u);
        ASSERT_EQ(target->Find(H + 44), coldBefore);
        EXPECT_EQ(*target->Find(H + 44), 300);
        EXPECT_EQ(*target->Find(5), 50);

        // Move assignment frees the target's own pages and takes the source's.
        auto third = std::make_unique<ComponentIdTable<int>>();
        third->GetOrCreate(H * 3) = 9;
        *third = std::move(*target);
        EXPECT_EQ(third->Find(H * 3), nullptr);
        EXPECT_EQ(third->Find(H + 44), coldBefore);
        EXPECT_EQ(third->AllocatedColdPages(), 1u);
        EXPECT_EQ(target->AllocatedColdPages(), 0u);
    }

    TEST(ComponentIdTable, ClearResetsHotAndFreesCold)
    {
        auto table = std::make_unique<ComponentIdTable<int>>();
        table->GetOrCreate(7) = 70;
        table->GetOrCreate(H + 1) = 1;
        table->Clear();
        EXPECT_EQ(*table->Find(7), 0);
        EXPECT_EQ(table->Find(H + 1), nullptr);
        EXPECT_EQ(table->AllocatedColdPages(), 0u);
    }

    struct NonCopyableSlot
    {
        std::atomic<bool> flag{false};
        std::unique_ptr<int> owned;
    };

    TEST(ComponentIdTable, NonCopyableSlot)
    {
        auto table = std::make_unique<ComponentIdTable<NonCopyableSlot>>();
        NonCopyableSlot& slot = table->GetOrCreate(H + 2);
        slot.flag.store(true);
        slot.owned = std::make_unique<int>(5);
        EXPECT_TRUE(table->Find(H + 2)->flag.load());
        EXPECT_EQ(*table->Find(H + 2)->owned, 5);
        table->GetOrCreate(1).owned = std::make_unique<int>(6);
        table->Clear();   // destroys the owned ints (ASan checks the frees)
        EXPECT_EQ(table->Find(1)->owned, nullptr);
        table->GetOrCreate(H * 2).owned = std::make_unique<int>(7);
        // The destructor frees the page and the int it owns.
    }

    // One writer publishes pages under a mutex while readers look ids up without it.
    // A reader that finds a slot must see either the value-initialized state or the
    // writer's value, never a torn or foreign one.
    TEST(ComponentIdTable, ConcurrentFindDuringGrowth)
    {
        auto table = std::make_unique<ComponentIdTable<std::atomic<uint32_t>>>();
        std::mutex lock;
        std::atomic<bool> done{false};
        std::atomic<uint32_t> mismatches{0};
        constexpr uint32_t kFirst = H;
        constexpr uint32_t kLast = 20000;

        std::vector<std::thread> readers;
        for (int r = 0; r < 4; ++r)
        {
            readers.emplace_back([&]
            {
                while (!done.load(std::memory_order_acquire))
                {
                    for (uint32_t id = kFirst; id <= kLast; id += 7)
                    {
                        const auto* slot = table->Find(static_cast<ComponentID>(id));
                        if (slot == nullptr)
                            continue;
                        const uint32_t v = slot->load(std::memory_order_acquire);
                        if (v != 0 && v != id)
                            mismatches.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }

        for (uint32_t id = kFirst; id <= kLast; ++id)
        {
            std::lock_guard<std::mutex> guard(lock);
            table->GetOrCreate(static_cast<ComponentID>(id)).store(id, std::memory_order_release);
        }
        done.store(true, std::memory_order_release);
        for (auto& t : readers)
            t.join();

        EXPECT_EQ(mismatches.load(), 0u);
        for (uint32_t id = kFirst; id <= kLast; ++id)
            ASSERT_EQ(table->Find(static_cast<ComponentID>(id))->load(), id) << id;
    }
}
