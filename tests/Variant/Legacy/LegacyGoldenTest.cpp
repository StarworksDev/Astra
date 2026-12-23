// The checked-in format-v6 archives (lane spec s3.4). They were written by
// AstraTestLegacy (32/8) at format v6, before the width gate existed. Later
// steps assert that other widths REFUSE them; here they must still load.
//
// Regenerate (only ever on a tree that still writes v6):
//   AstraTestLegacy --gtest_also_run_disabled_tests --gtest_filter=LegacyGolden.DISABLED_WriteV6Blobs

#include <gtest/gtest.h>
#include <cstring>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <vector>
#include "LegacyFixture.hpp"

static_assert(Astra::Entity::ID_MASK == 0xFFFFFF && Astra::Entity::VERSION_MASK == 255);

#ifndef ASTRA_TEST_SOURCE_DIR
    #error "ASTRA_TEST_SOURCE_DIR must be defined by the build"
#endif

namespace
{
    std::filesystem::path BlobPath(const char* name)
    {
        return std::filesystem::path(ASTRA_TEST_SOURCE_DIR) / "Variant" / "Legacy" / "data" / name;
    }

    std::vector<std::byte> ReadBlob(const char* name)
    {
        std::ifstream in(BlobPath(name), std::ios::binary);
        std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        std::vector<std::byte> out(raw.size());
        if (!raw.empty()) std::memcpy(out.data(), raw.data(), raw.size());
        return out;
    }

    uint16_t HeaderVersion(const std::vector<std::byte>& b)
    {
        uint16_t v = 0;
        std::memcpy(&v, b.data() + offsetof(Astra::BinaryHeader, version), sizeof(v));
        return v;
    }
}

TEST(LegacyGolden, DISABLED_WriteV6Blobs)
{
    LegacyFixture::World world;
    struct { const char* name; Astra::CompressionMode mode; } blobs[] = {
        {"v6_none.bin", Astra::CompressionMode::None},
        {"v6_lz4.bin", Astra::CompressionMode::LZ4},
    };
    for (const auto& b : blobs)
    {
        Astra::Registry::SaveConfig sc;
        sc.compressionMode = b.mode;
        auto saved = world.reg->Save(sc);
        ASSERT_TRUE(saved.IsOk());
        const std::vector<std::byte>& bytes = *saved.GetValue();
        ASSERT_EQ(HeaderVersion(bytes), 6u) << "only regenerate on a tree that writes format v6";
        std::filesystem::create_directories(BlobPath(b.name).parent_path());
        std::ofstream out(BlobPath(b.name), std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        ASSERT_TRUE(out.good());
    }
}

TEST(LegacyGolden, V6BlobsLoad)
{
    LegacyFixture::World world;   // the handles the blobs were written with
    for (const char* name : {"v6_none.bin", "v6_lz4.bin"})
    {
        const std::vector<std::byte> blob = ReadBlob(name);
        ASSERT_FALSE(blob.empty()) << name;
        EXPECT_EQ(HeaderVersion(blob), 6u) << name;
        auto loaded = Astra::Registry::Load(std::span<const std::byte>(blob),
                                            LegacyFixture::MakeComponentRegistry(), LegacyFixture::MakeConfig());
        ASSERT_TRUE(loaded.IsOk()) << name << " error " << static_cast<int>(*loaded.GetError());
        LegacyFixture::Expect(**loaded.GetValue(), world);
    }
}
