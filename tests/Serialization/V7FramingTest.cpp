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

    // A serializer whose output depends on the writer's absolute position: WritePadding
    // pads against the stream offset and SkipPadding mirrors it. Under v7 the payload is
    // serialized into a sub-buffer and read back from a sub-reader, so padding is relative
    // to the payload on both sides and must round-trip at any absolute offset.
    struct V7Padded
    {
        uint8_t tag = 0;
        uint64_t wide = 0;

        // Non-trivially copyable on purpose: the custom Serialize must be the only route.
        V7Padded() = default;
        V7Padded(const V7Padded& o) : tag(o.tag), wide(o.wide) {}
        V7Padded& operator=(const V7Padded& o) noexcept { tag = o.tag; wide = o.wide; return *this; }

        template<typename Archive>
        void Serialize(Archive& ar)
        {
            ar(tag);
            if constexpr (requires { ar.WritePadding(8); })
                ar.WritePadding(8);
            else
                ar.SkipPadding(8);
            ar(wide);
        }
    };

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
                if (i % 2 == 1)
                {
                    EXPECT_TRUE(reg->SetEnabledByID(e, Astra::TypeID<EnTag>::Value(), false));
                }
                tagEntities.push_back(e);
            }
            for (int i = 0; i < 3; ++i)
            {
                const Astra::Entity e = reg->CreateEntity<Position>();
                Hierarchy h{};
                h.parent = 200u + static_cast<uint32_t>(i);
                EXPECT_TRUE(reg->AddComponentByID(e, hierId, &h, sizeof(h)));
                if (i == 1)
                {
                    EXPECT_TRUE(reg->SetEnabledByID(e, hierId, false));
                }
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
    // prefixes its column. The first float is found by a byte search, and the result is
    // then VALIDATED structurally: the announced payload must start with the V7Float
    // versioned header (None) or a raw frame header (LZ4) and end inside the archive.
    // Returns SIZE_MAX (after a recorded failure) when the structure does not hold.
    size_t ColumnPrefixOffset(const std::vector<std::byte>& bytes, Astra::CompressionMode mode)
    {
        const float first = 1.5f;
        const size_t at = FindBytes(bytes, &first, sizeof(first));
        if (at == SIZE_MAX) { ADD_FAILURE() << "float pattern not found"; return SIZE_MAX; }
        const size_t elementHeader = sizeof(uint64_t) + sizeof(uint32_t);
        const size_t frameHeader = mode == Astra::CompressionMode::LZ4 ? 2 * sizeof(uint32_t) : 0;
        const size_t prefix = at - elementHeader - frameHeader - sizeof(uint64_t);
        const uint64_t n = ReadU64(bytes, prefix);
        const uint64_t hash = Astra::TypeID<V7Float>::Hash();
        const size_t payload = prefix + sizeof(uint64_t);
        bool ok = payload + n <= bytes.size() && n >= frameHeader + elementHeader;
        if (ok && mode == Astra::CompressionMode::LZ4)
        {
            uint32_t original = 0, compressed = 1;
            std::memcpy(&original, bytes.data() + payload, sizeof(original));
            std::memcpy(&compressed, bytes.data() + payload + sizeof(original), sizeof(compressed));
            ok = compressed == 0 && n == frameHeader + original;   // raw frame: n spans header + body
        }
        if (ok)
            ok = std::memcmp(bytes.data() + payload + frameHeader, &hash, sizeof(hash)) == 0;
        if (!ok) { ADD_FAILURE() << "located bytes are not a column prefix"; return SIZE_MAX; }
        return prefix;
    }

    // The u64 payloadBytes of the Hierarchy storage entry, found via its hash and then
    // validated against the entry header (kind Sparse, 3 elements, plausible length).
    size_t StoragePrefixOffset(const std::vector<std::byte>& bytes)
    {
        const uint64_t hash = Astra::TypeID<Hierarchy>::Hash();
        const size_t at = FindBytes(bytes, &hash, sizeof(hash));
        if (at == SIZE_MAX) { ADD_FAILURE() << "storage hash not found"; return SIZE_MAX; }
        const size_t kindAt = at + sizeof(uint64_t) + sizeof(uint32_t);
        const size_t prefix = kindAt + 1 + 1 + sizeof(uint32_t);   // kind, flags, count, then payloadBytes
        uint32_t count = 0;
        std::memcpy(&count, bytes.data() + kindAt + 2, sizeof(count));
        const bool ok = prefix + sizeof(uint64_t) <= bytes.size()
            && static_cast<uint8_t>(bytes[kindAt]) == Astra::StorageFormat::KIND_SPARSE
            && count == 3
            && prefix + sizeof(uint64_t) + ReadU64(bytes, prefix) <= bytes.size();
        if (!ok) { ADD_FAILURE() << "located bytes are not the Hierarchy entry header"; return SIZE_MAX; }
        return prefix;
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

// Diverted path: the archive holds V7Float as a Table column, the loading registry
// declares it Sparse. The column is consumed into the store, still length-verified.
TEST(V7Framing, DivertedColumnLengthMismatchIsCorrupt)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    auto saveCreg = std::make_shared<Astra::ComponentRegistry>();
    saveCreg->RegisterComponents<V7Float>();
    Astra::Registry reg(saveCreg);
    for (int i = 0; i < 3; ++i)
    {
        const Astra::Entity e = reg.CreateEntity<V7Float>();
        reg.GetComponent<V7Float>(e)->v = 1.5f + static_cast<float>(i);
    }
    for (const auto mode : {Astra::CompressionMode::None, Astra::CompressionMode::LZ4})
    {
        const std::vector<std::byte> good = SaveWith(reg, mode);
        const size_t prefix = ColumnPrefixOffset(good, mode);
        ASSERT_NE(prefix, SIZE_MAX);
        const uint64_t n = ReadU64(good, prefix);

        auto loadSparse = [&](const std::vector<std::byte>& bytes)
        {
            auto creg = std::make_shared<Astra::ComponentRegistry>();
            Astra::TestSupport::InstallWithStorage<V7Float>(*creg, Astra::Storage::Sparse);
            return Astra::Registry::Load(bytes, creg);
        };
        auto ok = loadSparse(good);
        ASSERT_TRUE(ok.IsOk()) << "mode " << static_cast<int>(mode);
        for (const uint64_t bad : {n + 1, n - 1})
        {
            std::vector<std::byte> patched = good;
            WriteU64(patched, prefix, bad);
            auto loaded = loadSparse(patched);
            ASSERT_TRUE(loaded.IsErr()) << "mode " << static_cast<int>(mode) << " prefix " << bad;
            EXPECT_EQ(*loaded.GetError(), Astra::SerializationError::CorruptedData);
        }
    }
}

// LZ4 columns that really take the compressed branch (compressedSize < originalSize).
TEST(V7Framing, Lz4CompressedFrameRoundTripsAndIsLengthVerified)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    auto creg = std::make_shared<Astra::ComponentRegistry>();
    creg->RegisterComponents<V7Float>();
    Astra::Registry reg(creg);
    std::vector<Astra::Entity> es;
    for (int i = 0; i < 1500; ++i)
    {
        const Astra::Entity e = reg.CreateEntity<V7Float>();
        reg.GetComponent<V7Float>(e)->v = 2.0f;   // identical elements compress well
        es.push_back(e);
    }
    const std::vector<std::byte> good = SaveWith(reg, Astra::CompressionMode::LZ4);

    // Structural scan: u64 n, u32 original, u32 compressed with 0 < compressed < original
    // and n == 8 + compressed, entirely inside the archive.
    std::vector<size_t> frames;
    for (size_t p = 0; p + 16 <= good.size(); ++p)
    {
        const uint64_t n = ReadU64(good, p);
        uint32_t original = 0, compressed = 0;
        std::memcpy(&original, good.data() + p + 8, 4);
        std::memcpy(&compressed, good.data() + p + 12, 4);
        if (compressed != 0 && compressed < original && n == 8u + compressed && p + 8 + n <= good.size()
            && original >= 1024)
            frames.push_back(p);
    }
    ASSERT_FALSE(frames.empty()) << "no compressed frame found";

    {
        auto loaded = Astra::Registry::Load(good, creg);
        ASSERT_TRUE(loaded.IsOk()) << "error " << static_cast<int>(*loaded.GetError());
        for (const Astra::Entity e : es)
            EXPECT_EQ((*loaded.GetValue())->GetComponent<V7Float>(e)->v, 2.0f);
    }
    const size_t prefix = frames.front();
    const uint64_t n = ReadU64(good, prefix);
    for (const uint64_t bad : {n + 1, n - 1})
    {
        std::vector<std::byte> patched = good;
        WriteU64(patched, prefix, bad);
        auto loaded = Astra::Registry::Load(patched, creg);
        ASSERT_TRUE(loaded.IsErr()) << "prefix " << bad;
        EXPECT_EQ(*loaded.GetError(), Astra::SerializationError::CorruptedData);
    }
}

// A serializer that pads against the stream position must round-trip: the v7 payload is
// serialized once into a sub-buffer and read from a sub-reader, so padding is relative to
// the payload on both sides, whatever the absolute offset in the archive.
TEST(V7Framing, PositionDependentSerializerRoundTripsAtAnOddOffset)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    for (const auto mode : {Astra::CompressionMode::None, Astra::CompressionMode::LZ4})
    {
        auto makeCreg = []
        {
            auto creg = std::make_shared<Astra::ComponentRegistry>();
            creg->RegisterComponents<V7Float, V7Padded>();
            return creg;
        };
        auto saveCreg = makeCreg();
        Astra::Registry reg(saveCreg);
        std::vector<Astra::Entity> es;
        for (int i = 0; i < 5; ++i)
        {
            const Astra::Entity e = reg.CreateEntity<V7Float, V7Padded>();
            reg.GetComponent<V7Padded>(e)->tag = static_cast<uint8_t>(i + 1);
            reg.GetComponent<V7Padded>(e)->wide = 0x1122334455667700ull + static_cast<uint64_t>(i);
            es.push_back(e);
        }
        const std::vector<std::byte> bytes = SaveWith(reg, mode);

        // The padded column's payload must start off an 8-byte boundary of the archive, or the
        // test would not distinguish payload-relative from stream-relative padding. Under LZ4
        // the payload is behind a frame header, so only the None layout is inspected.
        if (mode == Astra::CompressionMode::None)
        {
            std::vector<std::byte> probe;
            const uint64_t padHash = Astra::TypeID<V7Padded>::Hash();
            const uint32_t one = 1;
            probe.resize(13);
            std::memcpy(probe.data(), &padHash, 8);
            std::memcpy(probe.data() + 8, &one, 4);
            probe[12] = std::byte{1};   // first element's tag
            const size_t at = FindBytes(bytes, probe.data(), probe.size());
            ASSERT_NE(at, SIZE_MAX);
            EXPECT_NE(at % 8, 0u) << "payload is 8-aligned in the archive; the test would not pin the offset";
        }

        auto loaded = Astra::Registry::Load(bytes, makeCreg());
        ASSERT_TRUE(loaded.IsOk()) << "mode " << static_cast<int>(mode) << " error " << static_cast<int>(*loaded.GetError());
        for (int i = 0; i < 5; ++i)
        {
            const auto* v = (*loaded.GetValue())->GetComponent<V7Padded>(es[i]);
            ASSERT_NE(v, nullptr);
            EXPECT_EQ(v->tag, static_cast<uint8_t>(i + 1));
            EXPECT_EQ(v->wide, 0x1122334455667700ull + static_cast<uint64_t>(i));
        }
    }
}
