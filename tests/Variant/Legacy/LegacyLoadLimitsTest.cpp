#include <gtest/gtest.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <vector>
#include "Astra/Archetype/Archetype.hpp"
#include "Astra/Archetype/ArchetypeChunkPool.hpp"
#include "Astra/Serialization/BinaryWriter.hpp"
#include "Astra/Serialization/LoadLimits.hpp"
#include "LegacyFixture.hpp"

#ifndef ASTRA_TEST_SOURCE_DIR
    #error "ASTRA_TEST_SOURCE_DIR must be defined by the build"
#endif

// Load limits apply to every archive format the reader accepts, legacy ones included.
namespace
{
    std::vector<std::byte> ReadLegacyBlob(const char* name)
    {
        std::ifstream in(std::filesystem::path(ASTRA_TEST_SOURCE_DIR) / "Variant" / "Legacy" / "data" / name, std::ios::binary);
        std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::vector<std::byte> out(raw.size());
        if (!raw.empty()) std::memcpy(out.data(), raw.data(), raw.size());
        return out;
    }

    Astra::Registry::Config LegacyConfigWithLimits(uint64_t maxBytes, uint64_t maxArchetypes)
    {
        Astra::Registry::Config config = LegacyFixture::MakeConfig();
        config.loadLimits.maxBytes = maxBytes;
        config.loadLimits.maxArchetypes = maxArchetypes;
        return config;
    }

    // A v2 archive: three plain entities in archetype record 1 (v2 writes no root record).
    std::vector<std::byte> V2Archive()
    {
        auto creg = std::make_shared<Astra::ComponentRegistry>();
        Astra::Registry reg(creg);
        std::vector<Astra::Entity> placed;
        for (int i = 0; i < 3; ++i)
            placed.push_back(reg.CreateEntity());

        Astra::ArchetypeChunkPool pool;
        Astra::Archetype record(Astra::ComponentMask{});
        record.SetComponentPool(&pool);
        record.Initialize({});
        std::vector<Astra::EntityLocation> locations;
        for (const Astra::Entity e : placed)
            locations.push_back(record.AddEntity(e));

        std::vector<std::byte> buf;
        Astra::BinaryWriter w(buf);
        Astra::BinaryHeader header;
        header.version = 2;
        w.WriteHeader(header);
        reg.GetEntityManager().Serialize(w);
        w(uint32_t{2});                     // archetypeCount: the unwritten root and record 1
        w(static_cast<uint32_t>(placed.size()));
        w(uint32_t{1});
        record.Serialize(w);
        w(static_cast<uint64_t>(placed.size()));
        for (size_t i = 0; i < placed.size(); ++i)
        {
            w(placed[i]);
            w(uint32_t{1});
            w(locations[i].chunkIndex);
            w(locations[i].entityIndex);
        }
        reg.GetRelationshipGraph().Serialize(w);
        w(uint32_t{0});
        w.FinalizeHeader();
        EXPECT_FALSE(w.HasError());
        return buf;
    }
}

// A v2 archive's archetype count includes the root it does not write: it creates at most
// that many archetypes, and the cap applies to that count.
TEST(LegacyLoadLimits, V2ArchetypeCountIsCapped)
{
    const auto buf = V2Archive();
    Astra::Registry::Config atLimit;
    atLimit.loadLimits.maxArchetypes = 2;
    auto ok = Astra::Registry::Load(std::span<const std::byte>(buf), std::make_shared<Astra::ComponentRegistry>(), atLimit);
    ASSERT_TRUE(ok.IsOk()) << "error " << static_cast<int>(*ok.GetError());
    EXPECT_EQ((*ok.GetValue())->Size(), 3u);

    Astra::Registry::Config below;
    below.loadLimits.maxArchetypes = 1;
    auto refused = Astra::Registry::Load(std::span<const std::byte>(buf), std::make_shared<Astra::ComponentRegistry>(), below);
    ASSERT_TRUE(refused.IsErr());
    EXPECT_EQ(*refused.GetError(), Astra::SerializationError::LimitExceeded);

    auto defaults = Astra::Registry::Load(std::span<const std::byte>(buf), std::make_shared<Astra::ComponentRegistry>());
    EXPECT_TRUE(defaults.IsOk());
}

// The v6 golden blobs load under the default limits, and their byte need is exact: the
// smallest limit they load under loads them and one byte less refuses them.
TEST(LegacyLoadLimits, V6BlobsLoadAtTheirByteNeedAndNotBelow)
{
    LegacyFixture::World world;
    for (const char* name : {"v6_none.bin", "v6_lz4.bin"})
    {
        const auto blob = ReadLegacyBlob(name);
        ASSERT_FALSE(blob.empty()) << name;
        const auto load = [&](uint64_t maxBytes)
        {
            return Astra::Registry::Load(std::span<const std::byte>(blob), LegacyFixture::MakeComponentRegistry(),
                                         LegacyConfigWithLimits(maxBytes, 1024));
        };
        auto defaults = Astra::Registry::Load(std::span<const std::byte>(blob), LegacyFixture::MakeComponentRegistry(),
                                              LegacyFixture::MakeConfig());
        ASSERT_TRUE(defaults.IsOk()) << name;

        uint64_t lo = 0, hi = Astra::LoadLimits{}.maxBytes;
        while (hi - lo > 1)
        {
            const uint64_t mid = lo + (hi - lo) / 2;
            (load(mid).IsOk() ? hi : lo) = mid;
        }
        auto atNeed = load(hi);
        ASSERT_TRUE(atNeed.IsOk()) << name;
        LegacyFixture::Expect(**atNeed.GetValue(), world);
        auto below = load(hi - 1);
        ASSERT_TRUE(below.IsErr()) << name;
        EXPECT_EQ(*below.GetError(), Astra::SerializationError::LimitExceeded) << name;
    }
}
