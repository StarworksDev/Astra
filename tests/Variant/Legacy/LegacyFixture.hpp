#pragma once

// The registry behind the checked-in v6 golden blobs (tests/Variant/Legacy/data).
// Five entities; one Table float component (Position), one Sparse (PosS), one
// Universal (Velocity), one enableable tag (EnTag, entity 2 disabled) and one
// parent/child pair (entity 3 under entity 0). Deterministic: a fresh build
// yields the same handles every time, so a loaded blob is checked against them.

#include <array>
#include <memory>
#include <gtest/gtest.h>
#include "../../TestComponents.hpp"
#include "Astra/Registry/Registry.hpp"

namespace LegacyFixture
{
    using Astra::Test::EnTag;
    using Astra::Test::PosS;
    using Astra::Test::Position;
    using Astra::Test::Velocity;

    constexpr int kCount = 5;
    constexpr int kDisabled = 2;
    constexpr int kChild = 3;
    constexpr int kParent = 0;

    inline Astra::Registry::Config MakeConfig()
    {
        Astra::Registry::Config cfg;
        cfg.AddUniversal<Velocity>();
        return cfg;
    }

    inline std::shared_ptr<Astra::ComponentRegistry> MakeComponentRegistry()
    {
        auto creg = std::make_shared<Astra::ComponentRegistry>();
        creg->RegisterComponents<Position, PosS, EnTag, Velocity>();
        return creg;
    }

    struct World
    {
        std::unique_ptr<Astra::Registry> reg;
        std::array<Astra::Entity, kCount> e{};

        World()
        {
            reg = std::make_unique<Astra::Registry>(MakeComponentRegistry(), MakeConfig());
            for (int i = 0; i < kCount; ++i)
            {
                e[i] = reg->CreateEntity<Position>();
                reg->GetComponent<Position>(e[i])->x = static_cast<float>(i);
                reg->GetComponent<Position>(e[i])->y = static_cast<float>(i) + 0.5f;
                reg->AddComponent<EnTag>(e[i], EnTag{});
                if (i % 2 == 0)
                    reg->AddComponent<PosS>(e[i], PosS{static_cast<float>(i), 1.0f, 2.0f});
                reg->GetComponent<Velocity>(e[i])->dx = static_cast<float>(10 * i);
            }
            reg->SetEnabled<EnTag>(e[kDisabled], false);
            reg->SetParent(e[kChild], e[kParent]);
        }
    };

    inline void Expect(Astra::Registry& out, const World& w)
    {
        ASSERT_EQ(out.Size(), static_cast<size_t>(kCount));
        for (int i = 0; i < kCount; ++i)
        {
            const Astra::Entity ent = w.e[i];
            ASSERT_TRUE(out.IsValid(ent)) << i;
            ASSERT_NE(out.GetComponent<Position>(ent), nullptr) << i;
            EXPECT_EQ(out.GetComponent<Position>(ent)->x, static_cast<float>(i));
            EXPECT_EQ(out.GetComponent<Position>(ent)->y, static_cast<float>(i) + 0.5f);
            EXPECT_EQ(out.HasComponent<PosS>(ent), i % 2 == 0) << i;
            if (i % 2 == 0)
            {
                ASSERT_NE(out.GetComponent<PosS>(ent), nullptr) << i;
                EXPECT_EQ(out.GetComponent<PosS>(ent)->x, static_cast<float>(i));
            }
            ASSERT_NE(out.GetComponent<Velocity>(ent), nullptr) << i;
            EXPECT_EQ(out.GetComponent<Velocity>(ent)->dx, static_cast<float>(10 * i));
            EXPECT_TRUE(out.HasComponent<EnTag>(ent)) << i;
            EXPECT_EQ(out.IsEnabled<EnTag>(ent), i != kDisabled) << i;
        }
        EXPECT_EQ(out.GetParent(w.e[kChild]), w.e[kParent]);
        EXPECT_EQ(out.ValidateStorageInvariants(), "");
    }
}
