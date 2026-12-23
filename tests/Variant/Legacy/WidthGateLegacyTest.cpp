// A 32/8 build keeps reading its own v7 saves (the v6/v5 proofs are
// LegacyGolden.V6BlobsLoad and the SaveAsV5 cases in LegacyFormatTest.cpp).
#include <cstring>
#include <span>
#include <gtest/gtest.h>
#include "LegacyFixture.hpp"

TEST(WidthGate, LegacyBuildReadsOwnV7)
{
    LegacyFixture::World world;
    auto saved = world.reg->Save();
    ASSERT_TRUE(saved.IsOk());
    const auto& bytes = *saved.GetValue();

    Astra::BinaryHeader h;
    ASSERT_GE(bytes.size(), sizeof(h));
    std::memcpy(&h, bytes.data(), sizeof(h));
    EXPECT_EQ(static_cast<unsigned>(h.version), 7u);
    EXPECT_EQ(h.ArchiveWidths().entity, 32u);
    EXPECT_EQ(h.ArchiveWidths().version, 8u);
    EXPECT_EQ(h.ArchiveWidths().tag, 0u);

    auto loaded = Astra::Registry::Load(std::span<const std::byte>(bytes),
                                        LegacyFixture::MakeComponentRegistry(), LegacyFixture::MakeConfig());
    ASSERT_TRUE(loaded.IsOk()) << static_cast<int>(*loaded.GetError());
    LegacyFixture::Expect(**loaded.GetValue(), world);
}
