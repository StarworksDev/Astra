#pragma once

// The StorageMigration fixtures (a Position-everywhere / Name-on-even-entities
// world), shared by tests/Serialization/StorageMigrationTest.cpp and the Legacy
// variant binary, whose v5 writer case saves this world in the old format.

#include <memory>
#include <string>
#include <vector>
#include "../TestComponents.hpp"
#include "Astra/Registry/Registry.hpp"

namespace Astra::TestSupport::Migration
{
    using namespace Astra::Test;
    constexpr int kEntities = 128;

    inline std::string LongName(int i) { return "entity-name-with-a-long-and-very-repetitive-suffix-" + std::to_string(i); }

    inline void MintName(Astra::Entity e, void* component, void* user)
    {
        static_cast<Name*>(component)->value = "minted-" + std::to_string(e.GetID());
        ++*static_cast<int*>(user);
    }

    // Save side, all Table: Position everywhere, Name on even entities.
    struct NamedWorld
    {
        std::shared_ptr<Astra::ComponentRegistry> creg = std::make_shared<Astra::ComponentRegistry>();
        std::unique_ptr<Astra::Registry> reg;
        std::vector<Astra::Entity> entities;
        NamedWorld()
        {
            creg->RegisterComponents<Position, Name>();
            reg = std::make_unique<Astra::Registry>(creg);
            for (int i = 0; i < kEntities; ++i)
            {
                const Astra::Entity e = reg->CreateEntity<Position>();
                if (i % 2 == 0) reg->AddComponent<Name>(e, LongName(i));
                entities.push_back(e);
            }
        }
    };
}
