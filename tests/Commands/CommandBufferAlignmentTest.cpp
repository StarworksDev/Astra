#include <gtest/gtest.h>
#include <Astra/Astra.hpp>
#include <Astra/Commands/CommandBuffer.hpp>

namespace
{
    struct APos { float x, y, z; };
    struct alignas(16) Align16 { float v[4]; };
}

TEST(CommandBufferAlignment, Align16SurvivesParityShiftingPredecessor)
{
    Astra::Registry reg;
    auto victim = reg.CreateEntity<APos>();

    Astra::CommandBuffer cmd(&reg);
    // DestroyEntities of 2 entities: totalSize 8+4+8=20 -> aligned 24; 24 % 16 == 8.
    // Before the fix this shifted every following command start to ≡8 (mod 16).
    Astra::Entity junk[2] = { Astra::Entity::Invalid(), Astra::Entity::Invalid() };
    cmd.DestroyEntities(std::span<const Astra::Entity>(junk, 2));

    Align16 a{}; a.v[0]=1; a.v[1]=2; a.v[2]=3; a.v[3]=4;
    cmd.AddComponent(victim, Align16(a));

    ASSERT_TRUE(cmd.Execute().IsOk());

    auto* got = reg.GetComponent<Align16>(victim);
    ASSERT_NE(got, nullptr);
    EXPECT_EQ(got->v[0], 1.0f);
    EXPECT_EQ(got->v[1], 2.0f);
    EXPECT_EQ(got->v[2], 3.0f);
    EXPECT_EQ(got->v[3], 4.0f);
}

// Entity arrays are stored right after their payload struct, so the struct
// size must be a multiple of alignof(Entity); a bare uint32 count leaves the
// array 4 bytes off and typed Entity access is undefined behaviour.
TEST(CommandBufferAlignment, EntityArrayPayloadsAreEntityAligned)
{
    using namespace Astra;
    EXPECT_EQ(sizeof(CreateEntitiesPayload) % alignof(Entity), 0u);
    EXPECT_EQ(sizeof(DestroyEntitiesPayload) % alignof(Entity), 0u);
    EXPECT_EQ(sizeof(AddComponentBatchPayload) % alignof(Entity), 0u);
    EXPECT_EQ(sizeof(RemoveComponentBatchPayload) % alignof(Entity), 0u);
    EXPECT_EQ(sizeof(CommandHeader) % alignof(Entity), 0u);
}

TEST(CommandBufferAlignment, BatchEntityCommandsRoundTrip)
{
    Astra::Registry reg;
    Astra::CommandBuffer cmd(&reg);

    Astra::Entity created[3];
    cmd.CreateEntities(3, created);
    ASSERT_TRUE(cmd.Execute().IsOk());
    for (auto e : created) EXPECT_TRUE(reg.IsValid(e));

    Astra::CommandBuffer destroy(&reg);
    destroy.DestroyEntities(std::span<const Astra::Entity>(created, 3));
    ASSERT_TRUE(destroy.Execute().IsOk());
    for (auto e : created) EXPECT_FALSE(reg.IsValid(e));
}
