// Format v7 body framing: every per-chunk column payload and every ComponentStorage
// entry payload is "u64 n + n bytes" (under LZ4, n is the whole WriteCompressedBlock
// frame). The reader verifies n exactly; lane step 5 will use it to skip unknown types.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <vector>
#include <gtest/gtest.h>
#include "../TestComponents.hpp"
#include "../Support/StorageOverride.hpp"
#include "Astra/Registry/Registry.hpp"

namespace
{
    using namespace Astra::Test;

    struct V7Float { float v = 0.0f; };

    struct V7World
    {
        std::shared_ptr<Astra::ComponentRegistry> creg = std::make_shared<Astra::ComponentRegistry>();
        Astra::ComponentID hierId = 0;
        std::unique_ptr<Astra::Registry> reg;
        std::vector<Astra::Entity> tableEntities, tagEntities, sparseEntities;

        static Astra::Registry::Config MakeConfig()
        {
            Astra::Registry::Config cfg;
            cfg.AddUniversal<Health>();
            return cfg;
        }

        V7World()
        {
            creg->RegisterComponents<V7Float, Position, EnTag, Health>();
            hierId = Astra::TestSupport::InstallWithStorage<Hierarchy>(*creg, Astra::Storage::Sparse);
            reg = std::make_unique<Astra::Registry>(creg, MakeConfig());
        }

        void Populate()
        {
            for (int i = 0; i < 3; ++i)
            {
                const Astra::Entity e = reg->CreateEntity<V7Float>();
                reg->GetComponent<V7Float>(e)->v = 1.5f + static_cast<float>(i);
                reg->GetComponent<Health>(e)->current = 10 + i;
                tableEntities.push_back(e);
            }
            for (int i = 0; i < 4; ++i)
            {
                const Astra::Entity e = reg->CreateEntity<Position, EnTag>();
                reg->GetComponent<Position>(e)->x = static_cast<float>(i);
                if (i % 2 == 1) EXPECT_TRUE(reg->SetEnabledByID(e, Astra::TypeID<EnTag>::Value(), false));
                tagEntities.push_back(e);
            }
            for (int i = 0; i < 3; ++i)
            {
                const Astra::Entity e = reg->CreateEntity<Position>();
                Hierarchy h{};
                h.parent = 200u + static_cast<uint32_t>(i);
                EXPECT_TRUE(reg->AddComponentByID(e, hierId, &h, sizeof(h)));
                if (i == 1) EXPECT_TRUE(reg->SetEnabledByID(e, hierId, false));
                sparseEntities.push_back(e);
            }
        }
    };

    std::vector<std::byte> SaveWith(Astra::Registry& reg, Astra::CompressionMode mode)
    {
        Astra::Registry::SaveConfig sc;
        sc.compressionMode = mode;
        auto saved = reg.Save(sc);
        EXPECT_TRUE(saved.IsOk());
        return saved.IsOk() ? *saved.GetValue() : std::vector<std::byte>{};
    }

    size_t FindBytes(const std::vector<std::byte>& hay, const void* needle, size_t n)
    {
        const auto* p = static_cast<const std::byte*>(needle);
        const auto it = std::search(hay.begin(), hay.end(), p, p + n);
        return it == hay.end() ? SIZE_MAX : static_cast<size_t>(it - hay.begin());
    }

    uint64_t ReadU64(const std::vector<std::byte>& b, size_t at)
    {
        uint64_t v = 0;
        std::memcpy(&v, b.data() + at, sizeof(v));
        return v;
    }

    void WriteU64(std::vector<std::byte>& b, size_t at, uint64_t v)
    {
        std::memcpy(b.data() + at, &v, sizeof(v));
    }

    // One V7Float archetype with 3 entities (1.5, 2.5, 3.5): the offset of the u64 that
    // prefixes its column. The first float's bytes sit after the per-element versioned
    // header (u64 hash + u32 version) and, under LZ4, the frame's two uint32 sizes.
    size_t ColumnPrefixOffset(const std::vector<std::byte>& bytes, Astra::CompressionMode mode)
    {
        const float first = 1.5f;
        const size_t at = FindBytes(bytes, &first, sizeof(first));
        if (at == SIZE_MAX) return SIZE_MAX;
        const size_t elementHeader = sizeof(uint64_t) + sizeof(uint32_t);
        const size_t frameHeader = mode == Astra::CompressionMode::LZ4 ? 2 * sizeof(uint32_t) : 0;
        return at - elementHeader - frameHeader - sizeof(uint64_t);
    }

    size_t StoragePrefixOffset(const std::vector<std::byte>& bytes)
    {
        const uint64_t hash = Astra::TypeID<Hierarchy>::Hash();
        const size_t at = FindBytes(bytes, &hash, sizeof(hash));
        if (at == SIZE_MAX) return SIZE_MAX;
        // hash, u32 version, u8 kind, u8 flags, u32 count, then the u64 payloadBytes.
        return at + sizeof(uint64_t) + sizeof(uint32_t) + 1 + 1 + sizeof(uint32_t);
    }

    Astra::SerializationError LoadError(const std::vector<std::byte>& bytes)
    {
        V7World w;
        auto loaded = Astra::Registry::Load(bytes, w.creg, V7World::MakeConfig());
        EXPECT_TRUE(loaded.IsErr());
        return loaded.IsErr() ? *loaded.GetError() : Astra::SerializationError::None;
    }
}

TEST(V7Framing, RoundTripNoneAndLz4)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    for (const auto mode : {Astra::CompressionMode::None, Astra::CompressionMode::LZ4})
    {
        V7World save;
        save.Populate();
        const std::vector<std::byte> bytes = SaveWith(*save.reg, mode);

        V7World load;
        auto loaded = Astra::Registry::Load(bytes, load.creg, V7World::MakeConfig());
        ASSERT_TRUE(loaded.IsOk()) << "mode " << static_cast<int>(mode) << " error " << static_cast<int>(*loaded.GetError());
        Astra::Registry& out = **loaded.GetValue();
        EXPECT_EQ(out.ValidateStorageInvariants(), "");

        for (int i = 0; i < 3; ++i)
        {
            const Astra::Entity e = save.tableEntities[i];
            ASSERT_TRUE(out.IsValid(e));
            EXPECT_EQ(out.GetComponent<V7Float>(e)->v, 1.5f + static_cast<float>(i));
            EXPECT_EQ(out.GetComponent<Health>(e)->current, 10 + i);
        }
        for (int i = 0; i < 4; ++i)
        {
            const Astra::Entity e = save.tagEntities[i];
            ASSERT_TRUE(out.IsValid(e));
            EXPECT_EQ(out.GetComponent<Position>(e)->x, static_cast<float>(i));
            EXPECT_EQ(out.IsEnabledByID(e, Astra::TypeID<EnTag>::Value()), i % 2 == 0) << "tag entity " << i;
        }
        const uint64_t hierHash = Astra::TypeID<Hierarchy>::Hash();
        for (int i = 0; i < 3; ++i)
        {
            const Astra::Entity e = save.sparseEntities[i];
            ASSERT_TRUE(out.IsValid(e));
            const auto* h = static_cast<const Hierarchy*>(out.GetComponentByHash(e, hierHash));
            ASSERT_NE(h, nullptr);
            EXPECT_EQ(h->parent, 200u + static_cast<uint32_t>(i));
            EXPECT_EQ(out.IsEnabledByID(e, load.hierId), i != 1);
        }
    }
}

// The prefix is the byte count SerializeColumn writes for the column: 3 elements of
// {u64 hash, u32 version, float} each (per-element versioning), plus no disabled
// section for a non-enableable component. NOT the bare 3 * sizeof(float) = 12.
TEST(V7Framing, ColumnIsLengthPrefixed)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    auto creg = std::make_shared<Astra::ComponentRegistry>();
    creg->RegisterComponents<V7Float>();
    Astra::Registry reg(creg);
    for (int i = 0; i < 3; ++i)
    {
        const Astra::Entity e = reg.CreateEntity<V7Float>();
        reg.GetComponent<V7Float>(e)->v = 1.5f + static_cast<float>(i);
    }

    // The expected size comes from the real per-element writer, not a literal.
    std::vector<std::byte> expectedBuf;
    {
        Astra::BinaryWriter sub(expectedBuf);
        sub.SetChecksumEnabled(false);
        for (int i = 0; i < 3; ++i)
        {
            V7Float v{1.5f + static_cast<float>(i)};
            sub.WriteVersionedComponent(v);
        }
        sub.Flush();
    }
    const uint64_t expected = expectedBuf.size();
    EXPECT_EQ(expected, 3u * (sizeof(uint64_t) + sizeof(uint32_t) + sizeof(float)));

    const std::vector<std::byte> bytes = SaveWith(reg, Astra::CompressionMode::None);
    uint16_t version = 0;
    std::memcpy(&version, bytes.data() + 5, sizeof(version));
    EXPECT_EQ(version, 7u);

    const size_t prefix = ColumnPrefixOffset(bytes, Astra::CompressionMode::None);
    ASSERT_NE(prefix, SIZE_MAX);
    EXPECT_EQ(ReadU64(bytes, prefix), expected);
    // The payload the prefix announces begins right after it and holds the expected bytes.
    ASSERT_LE(prefix + sizeof(uint64_t) + expected, bytes.size());
    EXPECT_EQ(std::memcmp(bytes.data() + prefix + sizeof(uint64_t), expectedBuf.data(), expectedBuf.size()), 0);
}

TEST(V7Framing, LengthMismatchIsCorrupt)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    for (const auto mode : {Astra::CompressionMode::None, Astra::CompressionMode::LZ4})
    {
        auto creg = std::make_shared<Astra::ComponentRegistry>();
        creg->RegisterComponents<V7Float>();
        Astra::Registry reg(creg);
        for (int i = 0; i < 3; ++i)
        {
            const Astra::Entity e = reg.CreateEntity<V7Float>();
            reg.GetComponent<V7Float>(e)->v = 1.5f + static_cast<float>(i);
        }
        const std::vector<std::byte> good = SaveWith(reg, mode);
        const size_t prefix = ColumnPrefixOffset(good, mode);
        ASSERT_NE(prefix, SIZE_MAX);
        const uint64_t n = ReadU64(good, prefix);
        ASSERT_GT(n, 0u);

        // Sanity: the untouched archive loads.
        {
            auto ok = Astra::Registry::Load(good, creg);
            ASSERT_TRUE(ok.IsOk()) << "mode " << static_cast<int>(mode);
        }
        for (const uint64_t bad : {n + 1, n - 1})
        {
            std::vector<std::byte> patched = good;
            WriteU64(patched, prefix, bad);
            auto loaded = Astra::Registry::Load(patched, creg);
            ASSERT_TRUE(loaded.IsErr()) << "mode " << static_cast<int>(mode) << " prefix " << bad;
            EXPECT_EQ(*loaded.GetError(), Astra::SerializationError::CorruptedData)
                << "mode " << static_cast<int>(mode) << " prefix " << bad;
        }
    }
}

TEST(V7Framing, StorageEntryLengthMismatchIsCorrupt)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    for (const auto mode : {Astra::CompressionMode::None, Astra::CompressionMode::LZ4})
    {
        V7World save;
        save.Populate();
        const std::vector<std::byte> good = SaveWith(*save.reg, mode);
        const size_t prefix = StoragePrefixOffset(good);
        ASSERT_NE(prefix, SIZE_MAX);
        const uint64_t n = ReadU64(good, prefix);
        ASSERT_GT(n, 0u);
        ASSERT_LT(n, good.size());

        for (const uint64_t bad : {n + 1, n - 1})
        {
            std::vector<std::byte> patched = good;
            WriteU64(patched, prefix, bad);
            EXPECT_EQ(LoadError(patched), Astra::SerializationError::CorruptedData)
                << "mode " << static_cast<int>(mode) << " prefix " << bad;
        }
    }
}
