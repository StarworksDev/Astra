// Per-id indexes of the per-registry stores: the resource index, and the sparse and
// universal stores. Pins their behaviour across moves, non-creating lookups and a
// save/load/save cycle.

#include <gtest/gtest.h>
#include <memory>
#include <span>
#include <vector>
#include <Astra/Astra.hpp>
#include "../TestComponents.hpp"
#include "StorageParity.hpp"

using namespace Astra::Test;
using Astra::Test::Parity::ParityHierS;

TEST(ResourceStorage, MoveAssignKeepsIndex)
{
    auto creg = std::make_shared<Astra::ComponentRegistry>();
    Astra::ResourceStorage source(creg);
    ASSERT_NE(source.Set(Position{1.0f, 2.0f, 3.0f}), nullptr);

    Astra::ResourceStorage target(creg);
    ASSERT_NE(target.Set(Velocity{4.0f, 5.0f, 6.0f}), nullptr);
    target = std::move(source);

    ASSERT_NE(target.Get<Position>(), nullptr);
    EXPECT_EQ(target.Get<Position>()->x, 1.0f);
    EXPECT_EQ(target.Get<Velocity>(), nullptr);   // the target's own resources went with the assignment
    EXPECT_EQ(source.Get<Position>(), nullptr);
    EXPECT_FALSE(source.Has<Position>());

    Astra::ResourceStorage moved(std::move(target));
    ASSERT_NE(moved.Get<Position>(), nullptr);
    EXPECT_EQ(moved.Get<Position>()->z, 3.0f);
    EXPECT_EQ(target.Get<Position>(), nullptr);
}

TEST(ComponentStorage, FindDoesNotCreate)
{
    Astra::Registry reg;
    (void)reg.CreateEntity<Position>();
    Astra::ComponentStorage* storage = reg.GetComponentStorage();
    ASSERT_NE(storage, nullptr);
    const Astra::ComponentID id = Astra::TypeID<Position>::Value();

    for (int pass = 0; pass < 2; ++pass)
    {
        EXPECT_EQ(storage->FindSparse(id), nullptr) << pass;
        EXPECT_EQ(storage->FindUniversal(id), nullptr) << pass;
        EXPECT_EQ(storage->SparseSlotOf(id), -1) << pass;
        EXPECT_EQ(storage->CoarseVersion(id), Astra::Tick{0}) << pass;
        EXPECT_EQ(storage->KindOf(id), Astra::StorageKind::Table) << pass;
    }
    EXPECT_FALSE(storage->HasAnyStore());
}

TEST(ComponentStorage, SaveLoadSaveIsStable)
{
    auto makeCreg = []
    {
        auto creg = std::make_shared<Astra::ComponentRegistry>();
        creg->RegisterComponents<Position, PosS, ParityHierS, Velocity>();
        return creg;
    };
    auto makeConfig = []
    {
        Astra::Registry::Config cfg;
        cfg.AddUniversal<Velocity>();
        return cfg;
    };

    Astra::Registry reg(makeCreg(), makeConfig());
    for (int i = 0; i < 8; ++i)
    {
        const Astra::Entity e = reg.CreateEntity<Position>();
        reg.GetComponent<Velocity>(e)->dx = static_cast<float>(i);
        if (i % 2 == 0)
            reg.AddComponent<PosS>(e, PosS{static_cast<float>(i), 1.0f, 2.0f});
        if (i % 3 == 0)
            reg.AddComponent<ParityHierS>(e, ParityHierS{});
    }

    auto first = reg.Save();
    ASSERT_TRUE(first.IsOk());
    const std::vector<std::byte>& firstBytes = *first.GetValue();

    auto loaded = Astra::Registry::Load(std::span<const std::byte>(firstBytes), makeCreg(), makeConfig());
    ASSERT_TRUE(loaded.IsOk()) << static_cast<int>(*loaded.GetError());
    auto second = (*loaded.GetValue())->Save();
    ASSERT_TRUE(second.IsOk());
    EXPECT_EQ(*second.GetValue(), firstBytes);
}
