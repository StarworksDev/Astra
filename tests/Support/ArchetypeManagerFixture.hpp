#pragma once

// The ArchetypeManagerTest fixture, shared by tests/Registry/ArchetypeManagerTest.cpp
// and the Legacy variant binary (tests/Variant/Legacy), which carries the
// hand-stamped pre-v3 archive case.

#include <memory>
#include <vector>
#include <gtest/gtest.h>
#include "../TestComponents.hpp"
#include "Astra/Component/ComponentRegistry.hpp"
#include "Astra/Archetype/ArchetypeManager.hpp"
#include "Astra/Entity/EntityTable.hpp"

class ArchetypeManagerTest : public ::testing::Test
{
protected:
    // The manager now validates/locates through a shared EntityRecord table that
    // EntityManager owns in production. These standalone tests own it in the
    // fixture; declared first so it outlives `manager` (which holds a raw pointer).
    Astra::EntityTable m_table;
    std::shared_ptr<Astra::ComponentRegistry> componentRegistry;
    std::unique_ptr<Astra::ArchetypeManager> manager;
    std::vector<Astra::Entity> testEntities;

    void SetUp() override
    {
        // Create component registry first
        componentRegistry = std::make_shared<Astra::ComponentRegistry>();

        // Register test components (only the ones actually used by this
        // file's tests - Transform/Name/Physics/Player/Enemy were registered
        // but never exercised by any TEST_F here; trimmed in the 2026-07-10
        // test-suite audit).
        using namespace Astra::Test;
        componentRegistry->RegisterComponents<Position, Velocity, Health>();

        // Seed a version for every id these tests use (they build handles as
        // Entity(id, 1)). Without this the manager's version-checked find-guard
        // would reject every lookup, since a fresh table has version 0 in all
        // slots. In production EntityManager::Create does this via SetVersion.
        for (Astra::Entity::StorageType id = 0; id < 10000; ++id)
            m_table.SetVersion(id, 1);

        // Create manager with the component registry and the shared record table
        manager = std::make_unique<Astra::ArchetypeManager>(
            componentRegistry, Astra::ArchetypeChunkPool::Config{}, &m_table);

        // Create some test entities
        for (int i = 0; i < 100; ++i)
        {
            testEntities.emplace_back(i, 1);
        }
    }
    
    void TearDown() override 
    {
        manager.reset();
        testEntities.clear();
    }
};
