// Slot-retirement tests that drive ONE slot through every version up to
// Entity::VERSION_MASK. They need a narrow version field to finish, so they live
// in this 16/8 binary (AstraTestNarrow) and not in AstraTest, whose default
// entity width is free to grow (lane step 1: 64/32). Moved unchanged, names kept,
// from tests/Entity/EntityManagerTest.cpp, tests/Entity/EntityManagerSerializationTest.cpp
// and tests/Registry/RegistryTest.cpp.

#include <gtest/gtest.h>
#include <iterator>
#include <memory>
#include <utility>
#include <vector>
#include "../../TestComponents.hpp"
#include "Astra/Entity/EntityManager.hpp"
#include "Astra/Registry/Registry.hpp"
#include "Astra/Serialization/BinaryReader.hpp"
#include "Astra/Serialization/BinaryWriter.hpp"

static_assert(Astra::Entity::ID_MASK == 0xFF && Astra::Entity::VERSION_MASK == 255);

// Same fixtures as the files these tests came from.
class EntityManagerTest : public ::testing::Test
{
protected:
    void SetUp() override {}
    void TearDown() override {}
};

class EntityManagerSerializationTest : public ::testing::Test
{
protected:
    void SetUp() override {}
    void TearDown() override {}
};

class RegistryTest : public ::testing::Test
{
protected:
    std::unique_ptr<Astra::Registry> registry;

    void SetUp() override
    {
        registry = std::make_unique<Astra::Registry>();

        // Register test components
        using namespace Astra::Test;
        auto componentRegistry = registry->GetComponentRegistry();
        componentRegistry->RegisterComponents<Position, Velocity, Health, Transform, Name, Physics, Player, Enemy>();
    }

    void TearDown() override
    {
        registry.reset();
    }
};

namespace
{
    using namespace Astra;
}

// Slot retirement (Arcane spec 2026-09-30 s3.4): one slot destroyed and created
// VERSION_MASK (255) times retires on the last destroy. The next create mints a
// FRESH id, and no handle to the old slot is ever valid again.
TEST_F(EntityManagerTest, ExhaustedSlotRetiresOnTheLastDestroy)
{
    Astra::EntityManager pool;
    const Astra::Entity first = pool.Create();               // (id, 1)
    Astra::Entity e = first;
    for (std::size_t i = 1; i < Astra::Entity::VERSION_MASK; ++i)
    {
        ASSERT_TRUE(pool.Destroy(e));
        e = pool.Create();
        ASSERT_EQ(e.GetID(), first.GetID());                  // LIFO: the same slot takes the churn
    }
    ASSERT_EQ(e.GetVersion(), Astra::Entity::VERSION_MASK);
    EXPECT_EQ(pool.GetRetiredCount(), 0u);

    ASSERT_TRUE(pool.Destroy(e));                             // the 255th destroy: retire
    EXPECT_EQ(pool.GetRetiredCount(), 1u);
    EXPECT_EQ(pool.RecycledCount(), 0u);                      // never recycled

    for (int i = 0; i < 300; ++i)                             // more churn than one wrap ever needed
    {
        const Astra::Entity fresh = pool.Create();
        ASSERT_NE(fresh.GetID(), first.GetID());
        EXPECT_FALSE(pool.IsValid(first));
        EXPECT_FALSE(pool.IsValid(e));
        ASSERT_TRUE(pool.Destroy(fresh));
    }
}

// The same rule on DestroyBatch's >= 32 branch (and CreateBatch's AllocateBatch).
TEST_F(EntityManagerTest, BatchDestroyRetiresExhaustedSlots)
{
    Astra::EntityManager pool;
    constexpr std::size_t kCount = 40;                        // >= 32: the batch branches
    std::vector<Astra::Entity> live;
    ASSERT_EQ(pool.CreateBatch(kCount, std::back_inserter(live)), kCount);
    const std::vector<Astra::Entity> firstGen = live;

    for (std::size_t round = 1; round < Astra::Entity::VERSION_MASK; ++round)
    {
        ASSERT_EQ(pool.DestroyBatch(live.begin(), live.end()), kCount);
        live.clear();
        ASSERT_EQ(pool.CreateBatch(kCount, std::back_inserter(live)), kCount);
    }
    for (const Astra::Entity& e : live)
        ASSERT_EQ(e.GetVersion(), Astra::Entity::VERSION_MASK);

    ASSERT_EQ(pool.DestroyBatch(live.begin(), live.end()), kCount);
    EXPECT_EQ(pool.GetRetiredCount(), kCount);
    EXPECT_EQ(pool.RecycledCount(), 0u);

    std::vector<Astra::Entity> fresh;
    ASSERT_EQ(pool.CreateBatch(kCount, std::back_inserter(fresh)), kCount);
    for (const Astra::Entity& f : fresh)
    {
        EXPECT_GE(f.GetID(), kCount);                         // fresh ids, past every retired slot
        EXPECT_EQ(f.GetVersion(), 1u);
    }
    for (const Astra::Entity& old : firstGen)
        EXPECT_FALSE(pool.IsValid(old));
}

// A MIXED large batch: one exhausted slot among fresh ones. Only it retires; the
// rest recycle, and the return value still counts every destroyed entity.
TEST_F(EntityManagerTest, MixedBatchDestroyRetiresOnlyTheExhaustedSlot)
{
    Astra::EntityManager pool;
    Astra::Entity worn = pool.Create();
    for (std::size_t i = 1; i < Astra::Entity::VERSION_MASK; ++i)
    {
        ASSERT_TRUE(pool.Destroy(worn));
        worn = pool.Create();
    }
    ASSERT_EQ(worn.GetVersion(), Astra::Entity::VERSION_MASK);

    std::vector<Astra::Entity> batch{ worn };
    ASSERT_EQ(pool.CreateBatch(39, std::back_inserter(batch)), 39u);   // fresh ids 1..39, version 1
    ASSERT_EQ(batch.size(), 40u);                                      // >= 32: the batch branch

    EXPECT_EQ(pool.DestroyBatch(batch.begin(), batch.end()), 40u);
    EXPECT_EQ(pool.GetRetiredCount(), 1u);
    EXPECT_EQ(pool.RecycledCount(), 39u);
    for (const Astra::Entity& e : batch)
        EXPECT_FALSE(pool.IsValid(e));

    std::vector<Astra::Entity> again;
    ASSERT_EQ(pool.CreateBatch(39, std::back_inserter(again)), 39u);
    for (const Astra::Entity& e : again)
    {
        EXPECT_NE(e.GetID(), worn.GetID());
        EXPECT_EQ(e.GetVersion(), 2u);
    }
}

TEST_F(EntityManagerTest, ClearRetiresALiveSlotAtTheVersionLimit)
{
    Astra::EntityManager pool;
    Astra::Entity e = pool.Create();
    for (std::size_t i = 1; i < Astra::Entity::VERSION_MASK; ++i)
    {
        ASSERT_TRUE(pool.Destroy(e));
        e = pool.Create();
    }
    ASSERT_EQ(e.GetVersion(), Astra::Entity::VERSION_MASK);
    pool.Clear();
    EXPECT_EQ(pool.GetRetiredCount(), 1u);
    EXPECT_EQ(pool.RecycledCount(), 0u);
    EXPECT_NE(pool.Create().GetID(), e.GetID());
}

// A retired id is below nextID, dead in the table and on no free list. Load
// reproduces exactly that, so it stays retired with no format change (s3.4).
TEST_F(EntityManagerSerializationTest, RetiredIdStaysRetiredAcrossSaveLoad)
{
    EntityManager pool;
    const Entity first = pool.Create();
    Entity e = first;
    for (std::size_t i = 1; i < Entity::VERSION_MASK; ++i)
    {
        ASSERT_TRUE(pool.Destroy(e));
        e = pool.Create();
    }
    ASSERT_TRUE(pool.Destroy(e));                            // retire
    ASSERT_EQ(pool.GetRetiredCount(), 1u);
    const Entity other = pool.Create();                      // a fresh id, alive across the round trip

    std::vector<std::byte> buffer;
    {
        BinaryWriter writer(buffer);
        pool.Serialize(writer);
        ASSERT_FALSE(writer.HasError());
    }
    BinaryReader reader(buffer);
    auto result = EntityManager::Deserialize(reader);
    ASSERT_TRUE(result.IsOk());
    auto& loaded = *result.GetValue();

    EXPECT_FALSE(loaded->IsValid(first));
    EXPECT_FALSE(loaded->IsValid(e));
    EXPECT_TRUE(loaded->IsValid(other));
    EXPECT_EQ(loaded->RecycledCount(), 0u);
    for (int i = 0; i < 4; ++i)
        EXPECT_NE(loaded->Create().GetID(), first.GetID());
}

// The third destroy path: Registry::DestroyEntity -> EntityManager::Destroy(entity, rec).
TEST_F(RegistryTest, DestroyEntityRetiresAnExhaustedSlot)
{
    const Astra::Entity first = registry->CreateEntity();
    Astra::Entity e = first;
    for (std::size_t i = 1; i < Astra::Entity::VERSION_MASK; ++i)
    {
        registry->DestroyEntity(e);
        e = registry->CreateEntity();
        ASSERT_EQ(e.GetID(), first.GetID());
    }
    registry->DestroyEntity(e);
    EXPECT_EQ(registry->GetEntityManager().GetRetiredCount(), 1u);

    const Astra::Entity fresh = registry->CreateEntity();
    EXPECT_NE(fresh.GetID(), first.GetID());
    EXPECT_FALSE(registry->IsValid(first));
    EXPECT_FALSE(registry->IsValid(e));
}

// Lane s3.4 item 2: a retired id stays retired across Save/Load, and exhausting the
// id space afterwards ends in Entity::Invalid(). ID_MASK = 255 here, so it is cheap.
TEST_F(EntityManagerSerializationTest, RetireThenSaveLoadNeverReturnsId)
{
    EntityManager pool;
    const Entity first = pool.Create();
    Entity e = first;
    for (std::size_t i = 1; i < Entity::VERSION_MASK; ++i)
    {
        ASSERT_TRUE(pool.Destroy(e));
        e = pool.Create();
        ASSERT_EQ(e.GetID(), first.GetID());
    }
    ASSERT_TRUE(pool.Destroy(e));                            // retire
    const std::size_t retiredBefore = pool.GetRetiredCount();
    ASSERT_EQ(retiredBefore, 1u);
    const std::size_t nextId = pool.Capacity();

    std::vector<std::byte> buffer;
    {
        BinaryWriter writer(buffer);
        pool.Serialize(writer);
        ASSERT_FALSE(writer.HasError());
    }
    BinaryReader reader(buffer);
    auto result = EntityManager::Deserialize(reader);
    ASSERT_TRUE(result.IsOk());
    auto& loaded = *result.GetValue();

    EXPECT_FALSE(loaded->IsValid(first));
    EXPECT_FALSE(loaded->IsValid(e));
    EXPECT_EQ(loaded->RecycledCount(), 0u);
    EXPECT_EQ(loaded->Capacity(), nextId);
    EXPECT_EQ(loaded->GetRetiredCount(), 0u);

    // Exhaust the remaining ids; the retired id is never handed out.
    std::size_t created = 0;
    for (;; ++created)
    {
        ASSERT_LE(created, 1000u) << "id space never exhausted";
        const Entity n = loaded->Create();
        if (n == Entity::Invalid())
            break;
        ASSERT_NE(n.GetID(), first.GetID());
    }
    EXPECT_GT(created, 0u);
    EXPECT_EQ(loaded->Create(), Entity::Invalid());
}

// No component access reaches a retired slot, whatever version the handle carries.
TEST_F(RegistryTest, ComponentAccessThroughARetiredSlotMisses)
{
    using namespace Astra::Test;
    Astra::Entity e = registry->CreateEntityWith(Position{1, 2, 3});
    const Astra::Entity first = e;
    for (std::size_t i = 1; i < Astra::Entity::VERSION_MASK; ++i)
    {
        registry->DestroyEntity(e);
        e = registry->CreateEntityWith(Position{1, 2, 3});
        ASSERT_EQ(e.GetID(), first.GetID());
    }
    registry->DestroyEntity(e);
    ASSERT_EQ(registry->GetEntityManager().GetRetiredCount(), 1u);

    for (std::size_t version = 0; version <= Astra::Entity::VERSION_MASK; ++version)
    {
        const Astra::Entity h(first.GetID(), static_cast<Astra::Entity::VersionType>(version));
        EXPECT_EQ(std::as_const(*registry).GetComponent<Position>(h), nullptr) << version;
        EXPECT_EQ(registry->GetComponent<Position>(h), nullptr) << version;
        EXPECT_FALSE(registry->HasComponent<Position>(h)) << version;
        EXPECT_FALSE(registry->Modified<Position>(h)) << version;
        EXPECT_FALSE(registry->AddComponent(h, Velocity{})) << version;
        EXPECT_FALSE(registry->EmplaceComponent<Velocity>(h)) << version;
    }
}
