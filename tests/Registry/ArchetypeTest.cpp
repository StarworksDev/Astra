#include <algorithm>
#include <bit>
#include <gtest/gtest.h>
#include <numeric>
#include <random>
#include <unordered_set>
#include <utility>
#include <vector>
#include "../TestComponents.hpp"
#include "../Support/RawDescriptors.hpp"
#include "Astra/Component/ComponentRegistry.hpp"
#include "Astra/Archetype/Archetype.hpp"
#include "Astra/Serialization/BinaryWriter.hpp"
#include "Astra/Serialization/BinaryReader.hpp"

class ArchetypeTest : public ::testing::Test
{
protected:
    Astra::ComponentRegistry registry;
    Astra::ArchetypeChunkPool componentPool;
    
    void SetUp() override 
    {
        // Register test components
        using namespace Astra::Test;
        registry.RegisterComponents<Position, Velocity, Health, Transform, Name, Physics, Player, Enemy>();
    }
    
    void TearDown() override {}
    
    std::vector<Astra::ComponentDescriptor> GetDescriptors(const Astra::ComponentMask& mask)
    {
        std::vector<Astra::ComponentDescriptor> descriptors;
        registry.ForEachComponent([&](Astra::ComponentID id, const Astra::ComponentDescriptor& desc)
        {
            if (mask.Test(id))
                descriptors.push_back(desc);
        });
        return descriptors;
    }
};

// Test basic archetype creation and initialization
TEST_F(ArchetypeTest, BasicCreationAndInitialization)
{
    using namespace Astra::Test;
    
    // Create archetype with Position and Velocity components
    auto mask = Astra::MakeComponentMask<Position, Velocity>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    
    // Initially not initialized
    EXPECT_FALSE(archetype.IsInitialized());
    EXPECT_EQ(archetype.GetEntityCount(), 0u);
    
    // Initialize with component descriptors
    auto descriptors = GetDescriptors(mask);
    EXPECT_EQ(descriptors.size(), 2u);
    
    archetype.Initialize(descriptors);
    
    // Should now be initialized
    EXPECT_TRUE(archetype.IsInitialized());
    EXPECT_EQ(archetype.GetEntityCount(), 0u);
    EXPECT_TRUE(archetype.HasComponent<Position>());
    EXPECT_TRUE(archetype.HasComponent<Velocity>());
    EXPECT_FALSE(archetype.HasComponent<Health>());
    
    // Check entities per chunk is reasonable
    ASSERT_FALSE(archetype.GetChunks().empty());
    const size_t epc = archetype.GetChunks()[0]->GetCapacity();
    EXPECT_GT(epc, 0u);
    EXPECT_LE(epc, 16384u); // Max reasonable for 16KB chunks

    // Phase 2 (Task 4): capacity is the EXACT fit for the chunk's byte size --
    // the power-of-2 bit_floor rounding (and the shift/mask addressing it fed)
    // is gone, so the only remaining invariant is that the layout fits.
    EXPECT_LE(epc * (sizeof(Position) + sizeof(Velocity)), archetype.GetChunks()[0]->GetChunkBytes());
    EXPECT_EQ(archetype.GetTotalCapacity(), epc);
}

// Test adding single entity
TEST_F(ArchetypeTest, AddSingleEntity)
{
    using namespace Astra::Test;
    
    auto mask = Astra::MakeComponentMask<Position>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    
    // Add an entity
    Astra::Entity entity(1, 1);
    auto location = archetype.AddEntity(entity);
    
    // Should be valid location
    EXPECT_TRUE(location.IsValid());
    EXPECT_EQ(archetype.GetEntityCount(), 1u);
    
    // Should be able to get the entity back
    EXPECT_EQ(archetype.GetEntity(location), entity);
    
    // Should be in first chunk at index 0
    EXPECT_EQ(location.GetChunkIndex(), 0u);
    EXPECT_EQ(location.GetEntityIndex(), 0u);
}

// Test adding multiple entities
TEST_F(ArchetypeTest, AddMultipleEntities)
{
    using namespace Astra::Test;
    
    auto mask = Astra::MakeComponentMask<Position, Velocity>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    
    std::vector<Astra::Entity> entities;
    std::vector<Astra::EntityLocation> locations;
    
    // Add 100 entities
    for (int i = 0; i < 100; ++i)
    {
        Astra::Entity entity(i, 1);
        entities.push_back(entity);
        locations.push_back(archetype.AddEntity(entity));
    }
    
    EXPECT_EQ(archetype.GetEntityCount(), 100u);
    
    // Verify all locations are valid and unique
    for (size_t i = 0; i < locations.size(); ++i)
    {
        EXPECT_TRUE(locations[i].IsValid());
        EXPECT_EQ(archetype.GetEntity(locations[i]), entities[i]);
        
        // Check uniqueness
        for (size_t j = i + 1; j < locations.size(); ++j)
        {
            EXPECT_NE(locations[i], locations[j]);
        }
    }
}

// Test batch adding entities
TEST_F(ArchetypeTest, BatchAddEntities)
{
    using namespace Astra::Test;
    
    auto mask = Astra::MakeComponentMask<Position, Health>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    
    // Create batch of entities
    std::vector<Astra::Entity> entities;
    for (int i = 0; i < 50; ++i)
    {
        entities.emplace_back(i, 1);
    }
    
    // Batch add
    auto locations = archetype.AddEntities(entities);
    
    EXPECT_EQ(locations.size(), entities.size());
    EXPECT_EQ(archetype.GetEntityCount(), 50u);
    
    // Verify all entities
    for (size_t i = 0; i < entities.size(); ++i)
    {
        EXPECT_TRUE(locations[i].IsValid());
        EXPECT_EQ(archetype.GetEntity(locations[i]), entities[i]);
    }
}

// Test removing single entity
TEST_F(ArchetypeTest, RemoveSingleEntity)
{
    using namespace Astra::Test;
    
    auto mask = Astra::MakeComponentMask<Position>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    
    // Add some entities
    std::vector<Astra::Entity> entities;
    std::vector<Astra::EntityLocation> locations;
    for (int i = 0; i < 5; ++i)
    {
        Astra::Entity entity(i, 1);
        entities.push_back(entity);
        locations.push_back(archetype.AddEntity(entity));
    }
    
    EXPECT_EQ(archetype.GetEntityCount(), 5u);
    
    // Remove middle entity (swap-and-pop)
    auto movedEntity = archetype.RemoveEntity(locations[2]);
    
    EXPECT_EQ(archetype.GetEntityCount(), 4u);
    
    // The last entity should have been moved to fill the gap
    if (movedEntity.has_value())
    {
        EXPECT_EQ(*movedEntity, entities[4]);
        // Entity at location[2] should now be the last entity
        EXPECT_EQ(archetype.GetEntity(locations[2]), entities[4]);
    }
}

// Test getting and setting components
TEST_F(ArchetypeTest, GetAndSetComponents)
{
    using namespace Astra::Test;
    
    auto mask = Astra::MakeComponentMask<Position, Velocity>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    
    // Add entity
    Astra::Entity entity(1, 1);
    auto location = archetype.AddEntity(entity);
    
    // Get component pointer
    Position* pos = archetype.GetComponent<Position>(location);
    ASSERT_NE(pos, nullptr);
    
    // Components should be default initialized
    EXPECT_EQ(pos->x, 0.0f);
    EXPECT_EQ(pos->y, 0.0f);
    EXPECT_EQ(pos->z, 0.0f);
    
    // Modify component
    pos->x = 10.0f;
    pos->y = 20.0f;
    pos->z = 30.0f;
    
    // Get again and verify
    Position* pos2 = archetype.GetComponent<Position>(location);
    EXPECT_EQ(pos2->x, 10.0f);
    EXPECT_EQ(pos2->y, 20.0f);
    EXPECT_EQ(pos2->z, 30.0f);
    
    // Set component using SetComponent
    archetype.SetComponent(location, Position{100.0f, 200.0f, 300.0f});
    Position* pos3 = archetype.GetComponent<Position>(location);
    EXPECT_EQ(pos3->x, 100.0f);
    EXPECT_EQ(pos3->y, 200.0f);
    EXPECT_EQ(pos3->z, 300.0f);
}

// Test ForEach iteration
TEST_F(ArchetypeTest, ForEachIteration)
{
    using namespace Astra::Test;
    
    auto mask = Astra::MakeComponentMask<Position, Velocity>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    
    // Add entities with specific values
    std::vector<Astra::Entity> entities;
    for (int i = 0; i < 10; ++i)
    {
        Astra::Entity entity(i, 1);
        auto location = archetype.AddEntity(entity);
        entities.push_back(entity);
        
        // Set components
        archetype.SetComponent(location, Position{float(i), float(i * 2), float(i * 3)});
        archetype.SetComponent(location, Velocity{float(i * 10), 0.0f, 0.0f});
    }
    
    // Iterate and verify
    int count = 0;
    archetype.ForEach<Position, Velocity>([&](Astra::Entity e, Position& pos, Velocity& vel) {
        // Find which entity this is
        auto it = std::find(entities.begin(), entities.end(), e);
        ASSERT_NE(it, entities.end());
        
        size_t idx = std::distance(entities.begin(), it);
        EXPECT_EQ(pos.x, float(idx));
        EXPECT_EQ(pos.y, float(idx * 2));
        EXPECT_EQ(pos.z, float(idx * 3));
        EXPECT_EQ(vel.dx, float(idx * 10));
        
        count++;
    });
    
    EXPECT_EQ(count, 10);
}

// Test chunk allocation and capacity
TEST_F(ArchetypeTest, ChunkAllocationAndCapacity)
{
    using namespace Astra::Test;
    
    // Use small components to get more entities per chunk
    auto mask = Astra::MakeComponentMask<Position>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    
    // Chunk capacities are per-chunk now (Phase 2 Task 4); chunk 0's capacity
    // is the sizing this test's arithmetic is about.
    size_t entitiesPerChunk = archetype.GetChunks()[0]->GetCapacity();
    EXPECT_GT(entitiesPerChunk, 0u);
    
    // Add enough entities to require multiple chunks
    size_t totalEntities = entitiesPerChunk * 2 + 10;
    for (Astra::Entity::StorageType i = 0; i < totalEntities; ++i)
    {
        archetype.AddEntity(Astra::Entity(i, 1));
    }
    
    EXPECT_EQ(archetype.GetEntityCount(), totalEntities);
    
    // Should have at least 3 chunks
    const auto& chunks = archetype.GetChunks();
    EXPECT_GE(chunks.size(), 3u);
}

// Test empty archetype (no components)
TEST_F(ArchetypeTest, EmptyArchetype)
{
    // Create archetype with no components
    Astra::ComponentMask mask;
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    
    std::vector<Astra::ComponentDescriptor> descriptors; // Empty
    archetype.Initialize(descriptors);
    
    EXPECT_TRUE(archetype.IsInitialized());
    
    // Should still be able to add entities
    Astra::Entity entity(1, 1);
    auto location = archetype.AddEntity(entity);
    
    EXPECT_TRUE(location.IsValid());
    EXPECT_EQ(archetype.GetEntityCount(), 1u);
    EXPECT_EQ(archetype.GetEntity(location), entity);
}

TEST_F(ArchetypeTest, EntityLocationOperations)
{
    // Test creating and accessing entity location
    size_t chunkIdx = 5;
    size_t entityIdx = 123;
    
    auto location = Astra::EntityLocation::Create(chunkIdx, entityIdx);
    
    EXPECT_EQ(location.GetChunkIndex(), chunkIdx);
    EXPECT_EQ(location.GetEntityIndex(), entityIdx);
    EXPECT_TRUE(location.IsValid());
    
    // Test invalid location
    Astra::EntityLocation invalid;
    EXPECT_FALSE(invalid.IsValid());
}

// Test component mask operations
TEST_F(ArchetypeTest, ComponentMaskOperations)
{
    using namespace Astra::Test;
    
    auto mask1 = Astra::MakeComponentMask<Position>();
    auto mask2 = Astra::MakeComponentMask<Position, Velocity>();
    auto mask3 = Astra::MakeComponentMask<Position, Velocity, Health>();
    
    // mask1 should have Position
    EXPECT_TRUE(mask1.Test(Astra::TypeID<Position>::Value()));
    EXPECT_FALSE(mask1.Test(Astra::TypeID<Velocity>::Value()));
    
    // mask2 should have Position and Velocity
    EXPECT_TRUE(mask2.Test(Astra::TypeID<Position>::Value()));
    EXPECT_TRUE(mask2.Test(Astra::TypeID<Velocity>::Value()));
    EXPECT_FALSE(mask2.Test(Astra::TypeID<Health>::Value()));
    
    // mask3 should have all three
    EXPECT_TRUE(mask3.Test(Astra::TypeID<Position>::Value()));
    EXPECT_TRUE(mask3.Test(Astra::TypeID<Velocity>::Value()));
    EXPECT_TRUE(mask3.Test(Astra::TypeID<Health>::Value()));
    
    // mask2 should have all of mask1's components
    EXPECT_TRUE(mask2.HasAll(mask1));
    
    // mask1 should not have all of mask2's components
    EXPECT_FALSE(mask1.HasAll(mask2));
}

// Test batch removal of entities
TEST_F(ArchetypeTest, BatchRemoveEntities)
{
    using namespace Astra::Test;
    
    auto mask = Astra::MakeComponentMask<Position, Velocity>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    
    // Add entities
    std::vector<Astra::Entity> entities;
    std::vector<Astra::EntityLocation> locations;
    
    for (int i = 0; i < 20; ++i)
    {
        Astra::Entity entity(i, 1);
        entities.push_back(entity);
        auto loc = archetype.AddEntity(entity);
        locations.push_back(loc);
        
        // Set unique component values
        archetype.SetComponent(loc, Position{float(i), float(i), float(i)});
    }
    
    EXPECT_EQ(archetype.GetEntityCount(), 20u);
    
    // Remove every other entity
    std::vector<Astra::EntityLocation> toRemove;
    for (size_t i = 0; i < locations.size(); i += 2)
    {
        toRemove.push_back(locations[i]);
    }
    
    auto movedEntities = archetype.RemoveEntities(toRemove);
    
    EXPECT_EQ(archetype.GetEntityCount(), 10u);
    
    // Verify remaining entities
    int remainingCount = 0;
    archetype.ForEach<Position>([&](Astra::Entity e, Position& pos) {
        remainingCount++;
        // Position values should match entity ID for remaining entities
        EXPECT_EQ(pos.x, float(e.GetID()));
    });
    
    EXPECT_EQ(remainingCount, 10);
}

// Test MoveEntityFrom for archetype transitions
TEST_F(ArchetypeTest, MoveEntityBetweenArchetypes)
{
    using namespace Astra::Test;
    
    // Create source archetype with Position only
    auto srcMask = Astra::MakeComponentMask<Position>();
    Astra::Archetype srcArchetype(srcMask);
    srcArchetype.SetComponentPool(&componentPool);
    srcArchetype.Initialize(GetDescriptors(srcMask));
    
    // Create destination archetype with Position and Velocity
    auto dstMask = Astra::MakeComponentMask<Position, Velocity>();
    Astra::Archetype dstArchetype(dstMask);
    dstArchetype.SetComponentPool(&componentPool);
    dstArchetype.Initialize(GetDescriptors(dstMask));
    
    // Add entity to source
    Astra::Entity entity(42, 1);
    auto srcLoc = srcArchetype.AddEntity(entity);
    srcArchetype.SetComponent(srcLoc, Position{1.0f, 2.0f, 3.0f});
    
    // Add entity to destination (allocate space)
    auto dstLoc = dstArchetype.AddEntity(entity);
    
    // Move entity data from source to destination
    dstArchetype.MoveEntityFrom(dstLoc, srcArchetype, srcLoc);
    
    // Verify position was moved
    Position* pos = dstArchetype.GetComponent<Position>(dstLoc);
    ASSERT_NE(pos, nullptr);
    EXPECT_EQ(pos->x, 1.0f);
    EXPECT_EQ(pos->y, 2.0f);
    EXPECT_EQ(pos->z, 3.0f);
    
    // Velocity should be default constructed
    Velocity* vel = dstArchetype.GetComponent<Velocity>(dstLoc);
    ASSERT_NE(vel, nullptr);
    EXPECT_EQ(vel->dx, 0.0f);
    EXPECT_EQ(vel->dy, 0.0f);
    EXPECT_EQ(vel->dz, 0.0f);
}

// Test EnsureCapacity pre-allocation
TEST_F(ArchetypeTest, EnsureCapacity)
{
    using namespace Astra::Test;
    
    auto mask = Astra::MakeComponentMask<Position>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    
    // Pre-allocate for many entities
    size_t targetCount = 1000;
    archetype.EnsureCapacity(targetCount);
    
    // Add entities - should not need to allocate new chunks during loop
    for (size_t i = 0; i < targetCount; ++i)
    {
        archetype.AddEntity(Astra::Entity(static_cast<Astra::Entity::StorageType>(i), 1));
    }
    
    EXPECT_EQ(archetype.GetEntityCount(), targetCount);
}

// Test CalculateRemainingCapacity
TEST_F(ArchetypeTest, CalculateRemainingCapacity)
{
    using namespace Astra::Test;
    
    auto mask = Astra::MakeComponentMask<Position>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    
    size_t entitiesPerChunk = archetype.GetChunks()[0]->GetCapacity();
    
    // Initially should have capacity of first chunk
    size_t initialCapacity = archetype.GetRemainingCapacity();
    EXPECT_EQ(initialCapacity, entitiesPerChunk);
    
    // Add some entities
    size_t toAdd = entitiesPerChunk / 2;
    for (size_t i = 0; i < toAdd; ++i)
    {
        archetype.AddEntity(Astra::Entity(static_cast<Astra::Entity::StorageType>(i), 1));
    }
    
    // Remaining capacity should decrease
    size_t remainingCapacity = archetype.GetRemainingCapacity();
    EXPECT_EQ(remainingCapacity, entitiesPerChunk - toAdd);
}

// Test rebuild-style chunk compaction (Phase 2 Unit D, replaces the old
// ShouldCoalesce/CoalesceChunks pair). CompactChunks repacks every live entity
// into fresh right-sized chunks and reports every one's new location.
TEST_F(ArchetypeTest, ChunkCompaction)
{
    using namespace Astra::Test;

    auto mask = Astra::MakeComponentMask<Position>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));

    size_t entitiesPerChunk = archetype.GetChunks()[0]->GetCapacity();

    // Fill multiple chunks
    size_t totalEntities = entitiesPerChunk * 3;
    std::vector<Astra::EntityLocation> locations;

    for (size_t i = 0; i < totalEntities; ++i)
    {
        locations.push_back(archetype.AddEntity(Astra::Entity(static_cast<Astra::Entity::StorageType>(i), 1)));
    }

    // Remove many entities to create sparse chunks
    std::vector<Astra::EntityLocation> toRemove;
    // Remove 80% of entities from chunks 1 and 2
    for (size_t i = entitiesPerChunk; i < totalEntities; ++i)
    {
        if (i % 5 != 0) // Keep every 5th entity
        {
            toRemove.push_back(locations[i]);
        }
    }

    archetype.RemoveEntities(toRemove);

    const size_t survivorsBefore = archetype.GetEntityCount();
    const size_t chunksBefore = archetype.GetChunks().size();
    ASSERT_GT(chunksBefore, 1u);

    // Rebuild-style compaction: always repacks (no ShouldCoalesce gate). With
    // 80% of two of three chunks emptied it must reclaim at least one chunk and
    // report a location for EVERY surviving entity.
    auto [chunksFreed, movedEntities] = archetype.CompactChunks();
    EXPECT_GT(chunksFreed, 0u);
    EXPECT_EQ(movedEntities.size(), survivorsBefore);
    EXPECT_EQ(archetype.GetChunks().size(), chunksBefore - chunksFreed);

    // Compaction preserves the live count and keeps every survivor accessible.
    size_t remainingCount = 0;
    archetype.ForEach<Position>([&](Astra::Entity, Position&) {
        remainingCount++;
    });

    EXPECT_EQ(remainingCount, survivorsBefore);
    EXPECT_EQ(archetype.GetEntityCount(), survivorsBefore);
}

// Test with different component sizes
TEST_F(ArchetypeTest, DifferentComponentSizes)
{
    using namespace Astra::Test;
    
    // Small components
    auto smallMask = Astra::MakeComponentMask<Player, Enemy>(); // Empty components
    Astra::Archetype smallArchetype(smallMask);
    smallArchetype.SetComponentPool(&componentPool);
    smallArchetype.Initialize(GetDescriptors(smallMask));
    
    // Large components  
    auto largeMask = Astra::MakeComponentMask<Transform, Name>(); // Transform has 16 floats, Name has string
    Astra::Archetype largeArchetype(largeMask);
    largeArchetype.SetComponentPool(&componentPool);
    largeArchetype.Initialize(GetDescriptors(largeMask));
    
    // Small components should fit more entities per chunk
    EXPECT_GT(smallArchetype.GetChunks()[0]->GetCapacity(), largeArchetype.GetChunks()[0]->GetCapacity());
    
    // Add entities to both
    for (int i = 0; i < 100; ++i)
    {
        smallArchetype.AddEntity(Astra::Entity(i, 1));
        largeArchetype.AddEntity(Astra::Entity(i, 1));
    }
    
    EXPECT_EQ(smallArchetype.GetEntityCount(), 100u);
    EXPECT_EQ(largeArchetype.GetEntityCount(), 100u);
    
    // Large archetype should need more chunks
    EXPECT_GE(largeArchetype.GetChunks().size(), smallArchetype.GetChunks().size());
}

// Test stress with many entities
TEST_F(ArchetypeTest, StressTestManyEntities)
{
    using namespace Astra::Test;
    
    auto mask = Astra::MakeComponentMask<Position, Velocity, Health>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    
    const size_t entityCount = 10000;
    
    // Batch add entities
    std::vector<Astra::Entity> entities;
    entities.reserve(entityCount);
    for (size_t i = 0; i < entityCount; ++i)
    {
        entities.emplace_back(static_cast<Astra::Entity::StorageType>(i), 1);
    }
    
    auto locations = archetype.AddEntities(entities);
    
    EXPECT_EQ(locations.size(), entityCount);
    EXPECT_EQ(archetype.GetEntityCount(), entityCount);
    
    // Set component values
    for (size_t i = 0; i < locations.size(); ++i)
    {
        archetype.SetComponent(locations[i], Position{float(i), 0, 0});
        archetype.SetComponent(locations[i], Health{int(i), 100});
    }
    
    // Iterate and verify
    size_t count = 0;
    archetype.ForEach<Position, Health>([&](Astra::Entity e, Position& pos, Health& health) {
        EXPECT_EQ(pos.x, float(e.GetID()));
        EXPECT_EQ(health.current, int(e.GetID()));
        count++;
    });
    
    EXPECT_EQ(count, entityCount);
}

// Test edge case: Adding entity when chunk is exactly full
TEST_F(ArchetypeTest, ChunkBoundaryConditions)
{
    using namespace Astra::Test;
    
    auto mask = Astra::MakeComponentMask<Position>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    
    size_t entitiesPerChunk = archetype.GetChunks()[0]->GetCapacity();
    
    // Fill exactly one chunk
    for (size_t i = 0; i < entitiesPerChunk; ++i)
    {
        archetype.AddEntity(Astra::Entity(static_cast<Astra::Entity::StorageType>(i), 1));
    }
    
    EXPECT_EQ(archetype.GetEntityCount(), entitiesPerChunk);
    EXPECT_EQ(archetype.GetChunks().size(), 1u);
    
    // Add one more - should create new chunk
    archetype.AddEntity(Astra::Entity(static_cast<Astra::Entity::StorageType>(entitiesPerChunk), 1));
    
    EXPECT_EQ(archetype.GetEntityCount(), entitiesPerChunk + 1);
    EXPECT_EQ(archetype.GetChunks().size(), 2u);
}

// Test component access patterns
TEST_F(ArchetypeTest, ComponentAccessPatterns)
{
    using namespace Astra::Test;
    
    auto mask = Astra::MakeComponentMask<Position, Velocity, Health>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    
    // Add entities
    const size_t count = 100;
    std::vector<Astra::EntityLocation> locations;
    
    for (size_t i = 0; i < count; ++i)
    {
        locations.push_back(archetype.AddEntity(Astra::Entity(static_cast<Astra::Entity::StorageType>(i), 1)));
    }
    
    // Test different access patterns
    
    // 1. Sequential write
    for (size_t i = 0; i < locations.size(); ++i)
    {
        archetype.SetComponent(locations[i], Position{float(i), float(i), float(i)});
    }
    
    // 2. Random access read
    std::vector<size_t> indices(count);
    std::iota(indices.begin(), indices.end(), size_t(0));
    std::random_device rd;
    std::mt19937 gen(rd());
    std::shuffle(indices.begin(), indices.end(), gen);
    
    for (size_t idx : indices)
    {
        Position* pos = archetype.GetComponent<Position>(locations[idx]);
        EXPECT_EQ(pos->x, float(idx));
    }
    
    // 3. Partial component iteration (only Position and Velocity, not Health)
    size_t iterCount = 0;
    archetype.ForEach<Position, Velocity>([&](Astra::Entity, Position& pos, Velocity& vel) {
        vel.dx = pos.x * 2.0f;
        iterCount++;
    });
    
    EXPECT_EQ(iterCount, count);
}

// Test with maximum number of components
TEST_F(ArchetypeTest, MaximumComponents)
{
    using namespace Astra::Test;
    
    // Create mask with many components
    auto mask = Astra::MakeComponentMask<Position, Velocity, Health, Transform, Name, Physics>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    
    auto descriptors = GetDescriptors(mask);
    EXPECT_EQ(descriptors.size(), 6u);
    
    archetype.Initialize(descriptors);
    EXPECT_TRUE(archetype.IsInitialized());
    
    // Entities per chunk should be reduced due to many components
    size_t entitiesPerChunk = archetype.GetChunks()[0]->GetCapacity();
    EXPECT_GT(entitiesPerChunk, 0u);
    
    // Add some entities
    for (int i = 0; i < 50; ++i)
    {
        archetype.AddEntity(Astra::Entity(i, 1));
    }
    
    EXPECT_EQ(archetype.GetEntityCount(), 50u);
}

// Test serialization of empty archetype
TEST_F(ArchetypeTest, SerializeEmptyArchetype)
{
    using namespace Astra::Test;
    
    // Create archetype with Position and Velocity
    auto mask = Astra::MakeComponentMask<Position, Velocity>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    
    auto descriptors = GetDescriptors(mask);
    archetype.Initialize(descriptors);
    
    // Serialize the empty archetype
    std::vector<std::byte> buffer;
    {
        Astra::BinaryWriter writer(buffer);
        archetype.Serialize(writer);
    }
    
    // Deserialize into a new archetype
    {
        Astra::BinaryReader reader(buffer);
        
        // Get all component descriptors from registry for deserialization
        std::vector<Astra::ComponentDescriptor> registryDescriptors;
        registry.GetAllDescriptors(registryDescriptors);
        
        auto deserializedResult = Astra::Archetype::Deserialize(reader, registryDescriptors, &componentPool);

        ASSERT_TRUE(deserializedResult.IsOk()) << "Deserialization failed";
        auto deserializedArchetype = std::move(*deserializedResult.GetValue());

        // Verify the deserialized archetype matches
        EXPECT_EQ(deserializedArchetype->GetMask(), mask);
        EXPECT_EQ(deserializedArchetype->GetEntityCount(), 0u);
        // Phase 2 (Task 4): there is no uniform per-chunk capacity to compare.
        // The round-trip contract is that the chunk layout and population match.
        EXPECT_EQ(deserializedArchetype->GetChunkCount(), archetype.GetChunkCount());
        EXPECT_EQ(deserializedArchetype->GetEntityCount(), archetype.GetEntityCount());
        EXPECT_TRUE(deserializedArchetype->IsInitialized());
    }
}

// Test serialization with entities and component data
TEST_F(ArchetypeTest, SerializeWithEntities)
{
    using namespace Astra::Test;
    
    // Create and populate archetype
    auto mask = Astra::MakeComponentMask<Position, Velocity, Health>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    
    auto descriptors = GetDescriptors(mask);
    archetype.Initialize(descriptors);
    
    // Add entities with component data
    const size_t entityCount = 100;
    std::vector<Astra::Entity> entities;
    std::vector<Astra::EntityLocation> locations;
    
    for (size_t i = 0; i < entityCount; ++i)
    {
        Astra::Entity entity(static_cast<Astra::Entity::StorageType>(i), 1);
        entities.push_back(entity);
        
        Astra::EntityLocation loc = archetype.AddEntity(entity);
        ASSERT_TRUE(loc.IsValid());
        locations.push_back(loc);
        
        // Set component data
        archetype.SetComponent(loc, Position{float(i), float(i * 2), float(i * 3)});
        archetype.SetComponent(loc, Velocity{float(i * 0.1f), float(i * 0.2f), float(i * 0.3f)});
        archetype.SetComponent(loc, Health{int(100 - i), 100});
    }
    
    // Serialize
    std::vector<std::byte> buffer;
    {
        Astra::BinaryWriter writer(buffer);
        archetype.Serialize(writer);
    }
    
    // Deserialize
    {
        Astra::BinaryReader reader(buffer);
        
        // Get all component descriptors from registry for deserialization
        std::vector<Astra::ComponentDescriptor> registryDescriptors;
        registry.GetAllDescriptors(registryDescriptors);
        
        auto deserializedResult = Astra::Archetype::Deserialize(reader, registryDescriptors, &componentPool);

        ASSERT_TRUE(deserializedResult.IsOk()) << "Deserialization failed";
        auto deserializedArchetype = std::move(*deserializedResult.GetValue());

        // Verify basic properties
        EXPECT_EQ(deserializedArchetype->GetMask(), mask);
        EXPECT_EQ(deserializedArchetype->GetEntityCount(), entityCount);
        
        // Verify component data is preserved by checking entities in order
        // Archetypes store entities in chunks, we need to iterate through them
        size_t verifiedCount = 0;
        const auto& chunks = deserializedArchetype->GetChunks();
        
        for (const auto& chunk : chunks)
        {
            size_t chunkEntityCount = chunk->GetCount();
            const auto& chunkEntities = chunk->GetEntities();
            
            for (size_t idx = 0; idx < chunkEntityCount; ++idx)
            {
                Astra::Entity entity = chunkEntities[idx];
                
                // Find original index of this entity
                auto origIt = std::find(entities.begin(), entities.end(), entity);
                ASSERT_NE(origIt, entities.end());
                size_t i = std::distance(entities.begin(), origIt);
                
                size_t chunkIdx = &chunk - &chunks[0];
                Astra::EntityLocation loc = Astra::EntityLocation::Create(
                    chunkIdx, idx);
                
                // Check Position
                Position* pos = deserializedArchetype->GetComponent<Position>(loc);
                ASSERT_NE(pos, nullptr);
                EXPECT_EQ(pos->x, float(i));
                EXPECT_EQ(pos->y, float(i * 2));
                EXPECT_EQ(pos->z, float(i * 3));
                
                // Check Velocity
                Velocity* vel = deserializedArchetype->GetComponent<Velocity>(loc);
                ASSERT_NE(vel, nullptr);
                EXPECT_FLOAT_EQ(vel->dx, float(i * 0.1f));
                EXPECT_FLOAT_EQ(vel->dy, float(i * 0.2f));
                EXPECT_FLOAT_EQ(vel->dz, float(i * 0.3f));
                
                // Check Health
                Health* health = deserializedArchetype->GetComponent<Health>(loc);
                ASSERT_NE(health, nullptr);
                EXPECT_EQ(health->current, int(100 - i));
                EXPECT_EQ(health->max, 100);
                
                verifiedCount++;
            }
        }
        
        EXPECT_EQ(verifiedCount, entityCount);
    }
}

// Test serialization with multiple chunks
TEST_F(ArchetypeTest, SerializeMultipleChunks)
{
    using namespace Astra::Test;
    
    // Create archetype with small components to fit many per chunk
    auto mask = Astra::MakeComponentMask<Position, Player>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    
    auto descriptors = GetDescriptors(mask);
    archetype.Initialize(descriptors);
    
    // Add enough entities to span multiple chunks
    size_t entitiesPerChunk = archetype.GetChunks()[0]->GetCapacity();
    size_t entityCount = entitiesPerChunk * 3 + entitiesPerChunk / 2; // 3.5 chunks
    
    std::vector<Astra::Entity> entities;
    for (size_t i = 0; i < entityCount; ++i)
    {
        Astra::Entity entity(static_cast<Astra::Entity::StorageType>(i), 1);
        entities.push_back(entity);
        
        Astra::EntityLocation loc = archetype.AddEntity(entity);
        ASSERT_TRUE(loc.IsValid());
        
        archetype.SetComponent(loc, Position{float(i), 0.0f, 0.0f});
    }
    
    EXPECT_EQ(archetype.GetEntityCount(), entityCount);
    
    // Serialize
    std::vector<std::byte> buffer;
    {
        Astra::BinaryWriter writer(buffer);
        archetype.Serialize(writer);
    }
    
    // Deserialize
    {
        Astra::BinaryReader reader(buffer);
        
        // Get all component descriptors from registry for deserialization
        std::vector<Astra::ComponentDescriptor> registryDescriptors;
        registry.GetAllDescriptors(registryDescriptors);
        
        auto deserializedResult = Astra::Archetype::Deserialize(reader, registryDescriptors, &componentPool);

        ASSERT_TRUE(deserializedResult.IsOk()) << "Deserialization failed";
        auto deserializedArchetype = std::move(*deserializedResult.GetValue());

        EXPECT_EQ(deserializedArchetype->GetEntityCount(), entityCount);

        // Verify all entities and their data by iterating through chunks
        size_t verifiedCount = 0;
        const auto& chunks = deserializedArchetype->GetChunks();
        
        for (const auto& chunk : chunks)
        {
            size_t chunkEntityCount = chunk->GetCount();
            const auto& chunkEntities = chunk->GetEntities();
            
            for (size_t idx = 0; idx < chunkEntityCount; ++idx)
            {
                Astra::Entity entity = chunkEntities[idx];
                
                // Find original index
                auto origIt = std::find(entities.begin(), entities.end(), entity);
                ASSERT_NE(origIt, entities.end());
                size_t i = std::distance(entities.begin(), origIt);
                
                size_t chunkIdx = &chunk - &chunks[0];
                Astra::EntityLocation loc = Astra::EntityLocation::Create(chunkIdx, idx);
                
                Position* pos = deserializedArchetype->GetComponent<Position>(loc);
                ASSERT_NE(pos, nullptr);
                EXPECT_EQ(pos->x, float(i));
                
                verifiedCount++;
            }
        }
        
        EXPECT_EQ(verifiedCount, entityCount);
    }
}

// Test serialization with non-trivial components
TEST_F(ArchetypeTest, SerializeNonTrivialComponents)
{
    using namespace Astra::Test;
    
    // Create archetype with non-trivial Name component (contains std::string)
    auto mask = Astra::MakeComponentMask<Position, Name>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    
    auto descriptors = GetDescriptors(mask);
    archetype.Initialize(descriptors);
    
    // Add entities with string data
    const size_t entityCount = 10;
    std::vector<Astra::Entity> entities;
    
    for (size_t i = 0; i < entityCount; ++i)
    {
        Astra::Entity entity(static_cast<Astra::Entity::StorageType>(i), 1);
        entities.push_back(entity);
        
        Astra::EntityLocation loc = archetype.AddEntity(entity);
        ASSERT_TRUE(loc.IsValid());
        
        archetype.SetComponent(loc, Position{float(i), 0.0f, 0.0f});
        archetype.SetComponent(loc, Name{"Entity_" + std::to_string(i)});
    }
    
    // Serialize
    std::vector<std::byte> buffer;
    {
        Astra::BinaryWriter writer(buffer);
        archetype.Serialize(writer);
    }
    
    // Deserialize
    {
        Astra::BinaryReader reader(buffer);
        
        // Get all component descriptors from registry for deserialization
        std::vector<Astra::ComponentDescriptor> registryDescriptors;
        registry.GetAllDescriptors(registryDescriptors);
        
        auto deserializedResult = Astra::Archetype::Deserialize(reader, registryDescriptors, &componentPool);

        ASSERT_TRUE(deserializedResult.IsOk()) << "Deserialization failed";
        auto deserializedArchetype = std::move(*deserializedResult.GetValue());

        // Verify string data is preserved by checking entities in chunks
        size_t verifiedCount = 0;
        const auto& chunks = deserializedArchetype->GetChunks();
        
        for (const auto& chunk : chunks)
        {
            size_t chunkEntityCount = chunk->GetCount();
            const auto& chunkEntities = chunk->GetEntities();
            
            for (size_t idx = 0; idx < chunkEntityCount; ++idx)
            {
                Astra::Entity entity = chunkEntities[idx];
                
                // Find original index
                auto origIt = std::find(entities.begin(), entities.end(), entity);
                ASSERT_NE(origIt, entities.end());
                size_t i = std::distance(entities.begin(), origIt);
                
                size_t chunkIdx = &chunk - &chunks[0];
                Astra::EntityLocation loc = Astra::EntityLocation::Create(chunkIdx, idx);
                
                Name* name = deserializedArchetype->GetComponent<Name>(loc);
                ASSERT_NE(name, nullptr);
                EXPECT_EQ(name->value, "Entity_" + std::to_string(i));

                verifiedCount++;
            }
        }

        EXPECT_EQ(verifiedCount, entityCount);
    }
}

// W2: per-archetype edge arrays — lazy alloc, get/set, and targeted invalidation.
TEST(Archetype, EdgeStorageLazyGetSetAndClear)
{
    using namespace Astra;
    Archetype a(ComponentMask{});
    Archetype b(ComponentMask{});
    Archetype c(ComponentMask{});

    EXPECT_EQ(a.GetAddEdge(5), nullptr);      // lazy: nothing allocated yet
    EXPECT_EQ(a.GetRemoveEdge(5), nullptr);

    a.SetAddEdge(5, &b);
    a.SetRemoveEdge(7, &c);
    a.SetAddEdge(9, &c);
    EXPECT_EQ(a.GetAddEdge(5), &b);
    EXPECT_EQ(a.GetRemoveEdge(7), &c);
    EXPECT_EQ(a.GetAddEdge(9), &c);
    EXPECT_EQ(a.GetAddEdge(6), nullptr);      // untouched slot

    a.ClearEdgesTo(&c);                       // null only edges pointing at c
    EXPECT_EQ(a.GetAddEdge(5), &b);           // -> b, unaffected
    EXPECT_EQ(a.GetRemoveEdge(7), nullptr);   // was -> c, cleared
    EXPECT_EQ(a.GetAddEdge(9), nullptr);      // was -> c, cleared
}

// W5: per-archetype column metadata is built once, excludes tags, sorts columns by id,
// maps id->column, and flags complex (non-trivially-copyable) component sets.
TEST(ArchetypeColumnMeta, BuiltOnceExcludesTagsAndMapsIds)
{
    using namespace Astra;
    using namespace Astra::Test;

    // Build an archetype over Position + Velocity (both non-empty, trivially copyable).
    Astra::ComponentRegistry registry;
    registry.RegisterComponents<Position, Velocity, Health>();

    auto mask = Astra::MakeComponentMask<Position, Velocity>();

    std::vector<Astra::ComponentDescriptor> descriptors;
    registry.ForEachComponent([&](Astra::ComponentID id, const Astra::ComponentDescriptor& desc)
    {
        if (mask.Test(id))
            descriptors.push_back(desc);
    });
    ASSERT_EQ(descriptors.size(), 2u);

    Astra::ArchetypeChunkPool componentPool;
    Archetype a(mask);
    a.SetComponentPool(&componentPool);
    a.Initialize(descriptors);

    const ArchetypeColumnMeta& m = a.GetColumnMeta();
    ASSERT_EQ(m.columnCount, 2u);
    // Columns ascending by id:
    EXPECT_LT(m.columns[0].id, m.columns[1].id);
    // ColumnOf round-trips for present components:
    EXPECT_EQ(m.ColumnOf(m.columns[0].id), 0);
    EXPECT_EQ(m.ColumnOf(m.columns[1].id), 1);
    // stride == descriptor size; descriptor pointer non-null and points at the right id:
    EXPECT_EQ(m.columns[0].stride, static_cast<uint32_t>(m.columns[0].descriptor->size));
    EXPECT_EQ(m.columns[0].descriptor->id, m.columns[0].id);
    // An id NOT in the archetype maps to -1:
    ComponentID absent = TypeID<Health>::Value();
    EXPECT_EQ(m.ColumnOf(absent), -1);
    // Trivially-copyable set => not complex:
    EXPECT_FALSE(m.isComplex);
}

// W5: tags (zero-size components) contribute no column and don't count toward columnCount;
// a non-trivially-copyable component in the set flags the whole archetype complex.
TEST(ArchetypeColumnMeta, TagExcludedAndComplexFlag)
{
    using namespace Astra;
    using namespace Astra::Test;

    // Player is an empty/tag component; Tracked is move-only (not trivially copyable).
    Astra::ComponentRegistry registry;
    registry.RegisterComponents<Player, Tracked>();

    auto mask = Astra::MakeComponentMask<Player, Tracked>();

    std::vector<Astra::ComponentDescriptor> descriptors;
    registry.ForEachComponent([&](Astra::ComponentID id, const Astra::ComponentDescriptor& desc)
    {
        if (mask.Test(id))
            descriptors.push_back(desc);
    });
    ASSERT_EQ(descriptors.size(), 2u);

    Astra::ArchetypeChunkPool componentPool;
    Archetype a(mask);
    a.SetComponentPool(&componentPool);
    a.Initialize(descriptors);

    const ArchetypeColumnMeta& m = a.GetColumnMeta();
    ComponentID tagId = TypeID<Player>::Value();
    ComponentID trackedId = TypeID<Tracked>::Value();

    // Tag excluded: no column, ColumnOf stays -1.
    EXPECT_EQ(m.ColumnOf(tagId), -1);
    ASSERT_EQ(m.columnCount, 1u);
    EXPECT_EQ(m.columns[0].id, trackedId);
    EXPECT_EQ(m.ColumnOf(trackedId), 0);

    // Tracked is not trivially copyable => archetype is complex.
    EXPECT_TRUE(m.isComplex);
}

// W3: BuildColumnMeta must SORT columns ascending by id even when Initialize receives the
// descriptors in a NON-ascending order. The cross-archetype merge-join move (MoveEntityFrom)
// depends on both archetypes' column lists being ascending; the other ArchetypeColumnMeta tests
// feed ascending descriptors (GetDescriptors walks the ids in order), so they'd still
// pass if the std::sort were dropped. Feed REVERSED-id-order descriptors and assert the meta
// comes out ascending with ColumnOf round-tripping -- this exercises the sort itself.
TEST(ArchetypeColumnMeta, ColumnsSortedAscendingRegardlessOfInitializeOrder)
{
    using namespace Astra;
    using namespace Astra::Test;

    Astra::ComponentRegistry registry;
    registry.RegisterComponents<Position, Velocity, Health>();

    auto mask = Astra::MakeComponentMask<Position, Velocity, Health>();

    // Build descriptors in DESCENDING id order (reversed vs. every real call site, which feeds
    // ascending): collected in id order, then reversed.
    std::vector<Astra::ComponentDescriptor> descriptors;
    registry.ForEachComponent([&](Astra::ComponentID id, const Astra::ComponentDescriptor& desc)
    {
        if (mask.Test(id))
            descriptors.push_back(desc);
    });
    std::reverse(descriptors.begin(), descriptors.end());
    ASSERT_EQ(descriptors.size(), 3u);
    // Sanity: the input really is non-ascending, so a dropped std::sort would be observable.
    EXPECT_GT(descriptors.front().id, descriptors.back().id);

    Astra::ArchetypeChunkPool componentPool;
    Archetype a(mask);
    a.SetComponentPool(&componentPool);
    a.Initialize(descriptors);

    const ArchetypeColumnMeta& m = a.GetColumnMeta();
    ASSERT_EQ(m.columnCount, 3u);
    // Columns strictly ascending by id despite the reversed Initialize order:
    EXPECT_LT(m.columns[0].id, m.columns[1].id);
    EXPECT_LT(m.columns[1].id, m.columns[2].id);
    // ColumnOf round-trips for every present component after the sort:
    EXPECT_EQ(m.ColumnOf(m.columns[0].id), 0);
    EXPECT_EQ(m.ColumnOf(m.columns[1].id), 1);
    EXPECT_EQ(m.ColumnOf(m.columns[2].id), 2);
}

// ---------------------------------------------------------------------------
// Phase 2 (dynamic chunk sizing) - Task 4: variable-capacity chunk addressing.
// ---------------------------------------------------------------------------

// Chunk capacity is the EXACT fit for the chunk's byte size; the old
// std::bit_floor rounding (which threw away up to ~50% of every chunk) is gone.
TEST_F(ArchetypeTest, ChunkCapacityIsExactNotPow2)
{
    using namespace Astra::Test;

    auto mask = Astra::MakeComponentMask<Position>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    ASSERT_TRUE(archetype.IsInitialized());

    const auto& chunks = archetype.GetChunks();
    ASSERT_FALSE(chunks.empty());
    const size_t chunkBytes = chunks[0]->GetChunkBytes();
    const size_t cap = chunks[0]->GetCapacity();

    // A single non-empty column means the cache-line padding estimate is 0, but
    // change detection folds its version region (8-byte align slack + one Tick
    // per storage column -- Archetype::Initialize, mirroring
    // ArchetypeChunk::InitializeColumns) into m_alignmentOverhead, so the exact
    // fit is the division AFTER subtracting it. Re-derived, not weakened: at a
    // 4KB chunk the old 341 entities would carve 341*12 -> align8 -> 4096, + 4
    // version bytes = 4100 > 4096, so 340 (4080 -> align8 -> 4080, + 4 = 4084)
    // is the true exact fit. Deliberately size-agnostic: this still holds after
    // Task 5 starts the first chunk at 4KB.
    const size_t versionRegionBytes = 8 + 1 * sizeof(Astra::Tick);   // one storage column
    EXPECT_EQ(cap, (chunkBytes - versionRegionBytes) / sizeof(Position));

    // Corroboration that the bit_floor rounding really is gone: for ANY
    // power-of-two chunk byte size >= 4096, floor(chunkBytes / 12) is never
    // itself a power of two (12 carries a factor of 3), so an exact capacity
    // must differ from what the retired rounding would have produced.
    EXPECT_NE(cap, std::bit_floor(cap)) << "capacity " << cap << " looks bit_floor-rounded";
    EXPECT_GT(cap, std::bit_floor(cap));

    EXPECT_EQ(archetype.GetTotalCapacity(), cap);
}

// GetTotalCapacity is maintained incrementally as chunks are appended.
TEST_F(ArchetypeTest, TotalCapacityTracksChunkCreation)
{
    using namespace Astra::Test;

    auto mask = Astra::MakeComponentMask<Position>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    ASSERT_TRUE(archetype.IsInitialized());

    const size_t firstCap = archetype.GetTotalCapacity();
    ASSERT_GT(firstCap, 0u);
    EXPECT_EQ(firstCap, archetype.GetChunks()[0]->GetCapacity());

    // Fill past the first chunk; total capacity must grow by whole chunks.
    for (size_t i = 0; i < firstCap + 1; ++i)
    {
        archetype.AddEntity(Astra::Entity(static_cast<Astra::Entity::StorageType>(i), 1));
    }

    EXPECT_GT(archetype.GetTotalCapacity(), firstCap);
    EXPECT_EQ(archetype.GetEntityCount(), firstCap + 1);
    EXPECT_EQ(archetype.GetChunks().size(), 2u);

    // The running total is exactly the sum of the live chunks' capacities.
    size_t summed = 0;
    for (const auto& chunk : archetype.GetChunks())
    {
        summed += chunk->GetCapacity();
    }
    EXPECT_EQ(archetype.GetTotalCapacity(), summed);
}

// Grow-as-populate (Phase 2 Unit C part 2): each new chunk is sized from the
// archetype's current data footprint, clamped to [minChunkBytes, maxChunkBytes].
// The first chunk of any non-zero-size archetype is always empty (m_totalCapacity
// == 0), so it clamps to the minimum; later chunks ramp geometrically as the
// archetype accumulates entities.
TEST_F(ArchetypeTest, GrowAsPopulateRampsChunkBytes)
{
    using namespace Astra::Test;

    auto mask = Astra::MakeComponentMask<Position>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    ASSERT_TRUE(archetype.IsInitialized());

    // First chunk: archetype empty -> clamps to minChunkBytes (4KB).
    const auto& chunks = archetype.GetChunks();
    ASSERT_FALSE(chunks.empty());
    EXPECT_EQ(chunks[0]->GetChunkBytes(), 4096u);

    // Populate enough to force several chunks; sizes must be non-decreasing
    // and eventually exceed the first chunk's size (the geometric ramp).
    for (uint32_t i = 0; i < 20000; ++i)
    {
        archetype.AddEntity(Astra::Entity(i, 1));
    }
    ASSERT_GE(chunks.size(), 3u);
    for (size_t c = 1; c < chunks.size(); ++c)
    {
        EXPECT_GE(chunks[c]->GetChunkBytes(), chunks[c - 1]->GetChunkBytes())
            << "chunk " << c << " shrank";
    }
    EXPECT_GT(chunks.back()->GetChunkBytes(), chunks[0]->GetChunkBytes());
}

// A small archetype that never exceeds the first chunk's capacity must stay
// pinned at the minimum chunk size -- ramping only kicks in once a chunk fills.
TEST_F(ArchetypeTest, SmallArchetypeStaysAtMinimumChunk)
{
    using namespace Astra::Test;

    auto mask = Astra::MakeComponentMask<Position>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    ASSERT_TRUE(archetype.IsInitialized());

    for (uint32_t i = 0; i < 100; ++i)   // 100 x 12B ~ 1.2KB: fits chunk 0
    {
        archetype.AddEntity(Astra::Entity(i, 1));
    }
    EXPECT_EQ(archetype.GetChunks().size(), 1u);
    EXPECT_EQ(archetype.GetChunks()[0]->GetChunkBytes(), 4096u);
}

// m_totalCapacity after a trailing-chunk drop (final-review coverage gap).
// RemoveEntity() already auto-drops the LAST chunk when it becomes empty (see
// the m_chunks.size() - 1 check in RemoveEntity) -- this pins that the running
// m_totalCapacity total the drop keeps (via PopBackChunk) actually decreases
// and stays exactly the sum of the surviving chunks' capacities, rather than
// silently drifting above the real total.
TEST_F(ArchetypeTest, TotalCapacityDecreasesWhenTrailingChunkDrops)
{
    using namespace Astra::Test;

    auto mask = Astra::MakeComponentMask<Position>();
    Astra::Archetype archetype(mask);
    archetype.SetComponentPool(&componentPool);
    archetype.Initialize(GetDescriptors(mask));
    ASSERT_TRUE(archetype.IsInitialized());

    const size_t firstCap = archetype.GetChunks()[0]->GetCapacity();

    // Fill the first chunk exactly, then add a few more so a second (trailing)
    // chunk exists.
    constexpr size_t kExtra = 5;
    const size_t totalToAdd = firstCap + kExtra;
    for (size_t i = 0; i < totalToAdd; ++i)
    {
        archetype.AddEntity(Astra::Entity(static_cast<Astra::Entity::StorageType>(i), 1));
    }
    ASSERT_EQ(archetype.GetChunks().size(), 2u);
    ASSERT_EQ(archetype.GetChunks()[1]->GetCount(), kExtra);

    const size_t secondCap = archetype.GetChunks()[1]->GetCapacity();
    const size_t capacityBeforeRemoval = archetype.GetTotalCapacity();
    EXPECT_EQ(capacityBeforeRemoval, firstCap + secondCap);

    // Drain the trailing chunk: RemoveEntity does an in-chunk swap-and-pop, so
    // repeatedly removing slot 0 empties it entity-by-entity. The final
    // removal empties the chunk while it is still the tail
    // (chunkIndex == m_chunks.size() - 1), which triggers RemoveEntity's
    // auto-drop (PopBackChunk).
    const size_t lastChunkIndex = archetype.GetChunks().size() - 1;
    for (size_t i = 0; i < kExtra; ++i)
    {
        archetype.RemoveEntity(Astra::EntityLocation::Create(lastChunkIndex, 0));
    }

    EXPECT_EQ(archetype.GetChunks().size(), 1u);
    EXPECT_LT(archetype.GetTotalCapacity(), capacityBeforeRemoval);
    EXPECT_EQ(archetype.GetTotalCapacity(), firstCap);

    size_t summed = 0;
    for (const auto& chunk : archetype.GetChunks())
    {
        summed += chunk->GetCapacity();
    }
    EXPECT_EQ(archetype.GetTotalCapacity(), summed);
}

// Hot ids keep one dense array per direction; nothing is spent on cold ids.
TEST(ArchetypeEdges, HotOnlyAllocatesNoColdEdges)
{
    using namespace Astra;
    Archetype a(ComponentMask{});
    Archetype b(ComponentMask{});
    EXPECT_EQ(a.EdgeBytes(), 0u);

    a.SetAddEdge(3, &b);
    a.SetRemoveEdge(static_cast<ComponentID>(kHotComponentThreshold - 1), &b);
    EXPECT_EQ(a.GetAddEdge(3), &b);
    EXPECT_EQ(a.GetRemoveEdge(static_cast<ComponentID>(kHotComponentThreshold - 1)), &b);
    EXPECT_EQ(a.GetAddEdge(kHotComponentThreshold), nullptr);
    EXPECT_EQ(a.EdgeBytes(), 2u * kHotComponentThreshold * sizeof(Archetype*));

    a.SetAddEdge(3, nullptr);
    EXPECT_EQ(a.GetAddEdge(3), nullptr);
    EXPECT_EQ(a.EdgeBytes(), 2u * kHotComponentThreshold * sizeof(Archetype*));
}

// A whole archetype of hot ids pays nothing for cold support: no spill words in its
// mask, no cold columns, no cold edge entries.
TEST(Archetype, HotOnlyAllocatesNoColdStorage)
{
    using namespace Astra;
    ComponentMask mask;
    std::vector<ComponentDescriptor> descriptors;
    for (const ComponentID id : {ComponentID(3), ComponentID(7), ComponentID(100)})
    {
        mask.Set(id);
        descriptors.push_back(TestSupport::RawDescriptor(id));
    }
    ArchetypeChunkPool pool;
    Archetype a(mask);
    a.SetComponentPool(&pool);
    a.Initialize(descriptors);
    ASSERT_TRUE(a.IsInitialized());
    Archetype other(ComponentMask{});
    a.SetAddEdge(4, &other);
    a.SetRemoveEdge(7, &other);

    EXPECT_FALSE(a.GetMask().HasCold());
    EXPECT_EQ(mask.spill.capacity(), 0u);              // built bit by bit: no allocation
    EXPECT_EQ(a.GetMask().spill.capacity(), 0u);
    EXPECT_EQ(a.GetColumnMeta().columnCount, 3u);
    EXPECT_EQ(a.GetColumnMeta().firstColdColumn, a.GetColumnMeta().columnCount);
    EXPECT_EQ(a.EdgeBytes(), 2u * kHotComponentThreshold * sizeof(Archetype*));   // the two hot arrays only
}

// Cold ids cost one sorted entry each, and no hot array is allocated for them.
TEST(ArchetypeEdges, ColdEdgesCompact)
{
    using namespace Astra;
    using ColdEdge = std::pair<ComponentID, Archetype*>;
    Archetype a(ComponentMask{});
    Archetype b(ComponentMask{});
    Archetype c(ComponentMask{});

    a.SetAddEdge(300, &b);
    a.SetAddEdge(5000, &c);
    a.SetAddEdge(kHotComponentThreshold, &b);
    a.SetAddEdge(static_cast<ComponentID>(INVALID_COMPONENT - 1), &c);
    EXPECT_EQ(a.GetAddEdge(5000), &c);
    EXPECT_EQ(a.GetAddEdge(300), &b);
    EXPECT_EQ(a.GetAddEdge(kHotComponentThreshold), &b);
    EXPECT_EQ(a.GetAddEdge(static_cast<ComponentID>(INVALID_COMPONENT - 1)), &c);
    EXPECT_EQ(a.GetAddEdge(301), nullptr);
    EXPECT_EQ(a.GetAddEdge(3), nullptr);
    EXPECT_EQ(a.GetRemoveEdge(300), nullptr);
    EXPECT_GE(a.EdgeBytes(), 4u * sizeof(ColdEdge));
    EXPECT_LT(a.EdgeBytes(), kHotComponentThreshold * sizeof(Archetype*));

    // Overwriting an id keeps one entry; clearing it removes the entry.
    a.SetAddEdge(300, &c);
    EXPECT_EQ(a.GetAddEdge(300), &c);
    a.SetAddEdge(300, nullptr);
    EXPECT_EQ(a.GetAddEdge(300), nullptr);
    EXPECT_EQ(a.GetAddEdge(5000), &c);
    EXPECT_EQ(a.GetAddEdge(kHotComponentThreshold), &b);

    a.ClearAllEdges();
    EXPECT_EQ(a.EdgeBytes(), 0u);
    EXPECT_EQ(a.GetAddEdge(5000), nullptr);
}

TEST(ArchetypeEdges, ClearEdgesToHotAndCold)
{
    using namespace Astra;
    Archetype a(ComponentMask{});
    Archetype target(ComponentMask{});
    Archetype other(ComponentMask{});

    a.SetAddEdge(3, &target);
    a.SetAddEdge(300, &target);
    a.SetRemoveEdge(301, &target);
    a.SetRemoveEdge(7, &target);
    a.SetAddEdge(4, &other);
    a.SetAddEdge(400, &other);

    a.ClearEdgesTo(&target);
    EXPECT_EQ(a.GetAddEdge(3), nullptr);
    EXPECT_EQ(a.GetAddEdge(300), nullptr);
    EXPECT_EQ(a.GetRemoveEdge(301), nullptr);
    EXPECT_EQ(a.GetRemoveEdge(7), nullptr);
    EXPECT_EQ(a.GetAddEdge(4), &other);
    EXPECT_EQ(a.GetAddEdge(400), &other);
}
