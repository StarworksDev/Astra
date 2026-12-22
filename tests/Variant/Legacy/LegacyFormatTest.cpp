// Tests that hand-build a pre-v7 archive (header.version stamped below the
// current BINARY_FORMAT_VERSION) and load it. The default binary's width gate
// (lane step 1) refuses such archives, so they run here in AstraTestLegacy at
// the old 32/8 width. Moved unchanged, names kept, from
// tests/Registry/ArchetypeManagerTest.cpp, tests/Registry/EnableableTagTest.cpp,
// tests/Serialization/BinarySerializationTests.cpp and
// tests/Serialization/StorageMigrationTest.cpp.

#include <gtest/gtest.h>
#include <Astra/Astra.hpp>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <vector>
#include "../../TestComponents.hpp"
#include "../../Support/ArchetypeManagerFixture.hpp"
#include "../../Support/ArchiveRecord.hpp"
#include "../../Support/DiagnosticsTestGuards.hpp"
#include "../../Support/NamedWorld.hpp"
#include "../../Support/StorageOverride.hpp"

static_assert(Astra::Entity::ID_MASK == 0xFFFFFF && Astra::Entity::VERSION_MASK == 255);

using Astra::Test::EnTag;
using Astra::Test::Player;
using Astra::Test::Position;
using Astra::Test::Velocity;

// BinarySerializationTests' fixture, without the temp-file path these cases never use.
class BinarySerializationTests : public ::testing::Test
{
};

namespace
{
    using namespace Astra::TestSupport::Migration;
    // Writes `reg` exactly as a format-v5 Astra did: header stamped 5, entity
    // manager, archetypes, relationship graph, empty resource block, and NO
    // ComponentStorage block. Valid for registries whose components are all
    // Table (v5 had no other storage) and that hold no resources.
    std::vector<std::byte> SaveAsV5(const Astra::Registry& reg, Astra::CompressionMode mode)
    {
        std::vector<std::byte> buf;
        {
            Astra::BinaryWriter::Config wc;
            wc.compressionMode = mode;
            Astra::BinaryWriter w(buf, wc);
            Astra::BinaryHeader header;
            header.version = 5;
            header.entityCount = static_cast<uint32_t>(reg.Size());
            header.archetypeCount = static_cast<uint32_t>(reg.GetArchetypeManager()->GetArchetypeCount());
            w.WriteHeader(header);
            reg.GetEntityManager().Serialize(w);
            reg.GetArchetypeManager()->Serialize(w);
            reg.GetRelationshipGraph().Serialize(w);
            w(uint32_t{0});   // ResourceStorage::Serialize of an empty store
            w.FinalizeHeader();
            EXPECT_FALSE(w.HasError());
        }
        return buf;
    }
}

// Review Task 5 (latent UAF): loading a v2-format archive OVER a manager that
// has already cached a root transition edge must null that edge. Deserialize
// mass-frees every non-root archetype (the pop_back loop) but carries the root
// at index 0 over as a reused object. The v3 branch replaces index 0 outright,
// so a v3 round-trip is safe -- and does NOT exercise this bug. The v2-and-
// earlier branch (firstArchetypeIndex == 1) never touches index 0, so pre-fix
// the carried-over root kept its cached add-edge pointing at the just-freed
// {Position} archetype -- a dangling pointer the next root AddComponent would
// follow into freed memory (UAF).
//
// This is a deterministic state-check + behavioral path-exerciser. The root-
// edge-is-null EXPECT below FAILS pre-fix (stale non-null pointer survives the
// v2 load) and PASSES post-fix (ClearAllEdges nulled it) -- a genuine RED->GREEN
// guard that never DEREFERENCES the freed archetype (it only compares the stored
// pointer value against nullptr, which is well-defined against the still-live
// root). Full UAF detection -- actually following the dangling edge -- needs an
// ASan CI run, a tracked deferred follow-up.
TEST_F(ArchetypeManagerTest, V2LoadNullsSurvivingRootStaleEdges)
{
    using namespace Astra::Test;

    // Capture the root archetype via a component-less entity that stays in it.
    // The root object lives at m_archetypes[0] and survives Deserialize, so this
    // raw pointer remains valid across the load.
    Astra::Entity keeper(1, 1);
    manager->AddEntity(keeper);
    Astra::Archetype* root = manager->GetEntityRecord(keeper)->archetype;
    ASSERT_NE(root, nullptr);

    // Cache a root add-edge for Position: adding Position to a root-resident
    // entity transitions root -> {Position} and stores that edge on the root.
    Astra::Entity mover(2, 1);
    manager->AddEntity(mover);
    ASSERT_NE(manager->AddComponent<Position>(mover), nullptr);
    const Astra::ComponentID posId = Astra::TypeID<Position>::Value();
    ASSERT_NE(root->GetAddEdge(posId), nullptr);   // sanity: the edge is cached

    // Build a minimal v2-format archive. Only the header's version field is load-
    // bearing here -- it drives ArchetypeManager::Deserialize down the v2 branch
    // (firstArchetypeIndex == 1), which carries the root over instead of replacing
    // it. The payload is an empty archetype/entity set (archetypeCount == 0), which
    // keeps the crafted buffer trivial while still exercising the v2 path: the bug
    // is about the PRE-LOAD cached edge to the {Position} archetype (freed by
    // Deserialize's mass-free), independent of what the archive itself contains.
    std::vector<std::byte> buf;
    {
        Astra::BinaryHeader header;                  // ctor stamps magic/endianness/current version...
        header.version = 2;                           // ...override to the pre-v3 format
        const auto* raw = reinterpret_cast<const std::byte*>(&header);
        buf.insert(buf.end(), raw, raw + sizeof(header));

        Astra::BinaryWriter writer(buf);             // memory mode appends after the header bytes
        writer(static_cast<uint32_t>(0));             // archetypeCount = 0
        writer(static_cast<uint32_t>(0));             // entityCount    = 0
        ASSERT_FALSE(writer.HasError());
    }

    Astra::BinaryReader reader{std::span<const std::byte>(buf)};
    ASSERT_TRUE(reader.ReadHeader().IsOk());           // sets the reader's version to 2
    ASSERT_EQ(reader.GetVersion(), 2u);                // confirm we drive the v2 branch
    ASSERT_TRUE(manager->Deserialize(reader));

    // Deterministic guard: the {Position} archetype the root's add-edge pointed at
    // was freed by Deserialize's mass-free. Pre-fix the v2 branch left the edge
    // dangling (non-null); post-fix ClearAllEdges nulled it. Comparison only -- the
    // freed archetype is never dereferenced.
    EXPECT_EQ(root->GetAddEdge(posId), nullptr);

    // Behavioral path-exerciser: a post-load root transition must recompute cleanly
    // rather than follow the stale edge. Pre-fix this is the actual UAF site
    // (GetArchetypeWithAdded would return the freed archetype); post-fix the null
    // edge forces a correct recompute into a fresh {Position} archetype.
    Astra::Entity fresh(3, 1);
    manager->AddEntity(fresh);
    Position* p = manager->AddComponent<Position>(fresh, 1.0f, 2.0f, 3.0f);
    ASSERT_NE(p, nullptr);
    EXPECT_FLOAT_EQ(p->x, 1.0f);
    EXPECT_FLOAT_EQ(p->y, 2.0f);
    EXPECT_FLOAT_EQ(p->z, 3.0f);
    EXPECT_EQ(manager->GetComponent<Position>(fresh), p);
}

// A capture written at the pre-v4 version (bits section absent entirely) must
// load with every enableable component enabled. There is no live pre-v4
// writer to call (Archetype::Serialize always emits the current wire format),
// so this hand-builds the legacy buffer directly -- mirroring the exact field
// order visible in Archetype::Serialize/Deserialize today, minus the
// disabledCount+words section this task adds -- and stamps the header at the
// old version, the same seam ArchetypeManagerTest.cpp's
// V2LoadNullsSurvivingRootStaleEdges test uses to drive a specific version's
// deserialize branch.
TEST_F(BinarySerializationTests, LegacyFormatLoadsAllEnabled)
{
    using namespace Astra::Test;

    auto cr = std::make_shared<Astra::ComponentRegistry>();
    cr->RegisterComponents<Hierarchy>();
    const Astra::ComponentID hierId = Astra::TypeID<Hierarchy>::Value();
    const Astra::ComponentDescriptor* hierDesc = cr->GetComponentDescriptor(hierId);
    ASSERT_NE(hierDesc, nullptr);

    std::vector<Astra::ComponentDescriptor> registryDescriptors;
    cr->GetAllDescriptors(registryDescriptors);

    const uint32_t chunkEntityCount = 5;
    const uint64_t entitiesPerChunk = 8;

    std::vector<std::byte> buf;
    {
        Astra::BinaryHeader header;             // ctor stamps magic/endianness/current version...
        header.version = 3;   // ...override to the pre-bits format (v3: last version before the
                               // IM-9 disabled-bit section, added at v4; the Archetype::Deserialize
                               // gate is a fixed `>= 4`, not relative to BINARY_FORMAT_VERSION, so
                               // this must be a hardcoded version-3 stamp -- not BINARY_FORMAT_VERSION
                               // - 1, which would drift onto v4 (which DOES carry the section) on
                               // the next format bump)
        const auto* raw = reinterpret_cast<const std::byte*>(&header);
        buf.insert(buf.end(), raw, raw + sizeof(header));

        Astra::BinaryWriter writer(buf);        // memory mode appends after the header bytes

        Astra::ComponentMask mask;
        mask.Set(hierId);
        Astra::TestSupport::WriteArchetypeMaskField(writer, mask, header.version);   // the writer itself reports the current version

        writer(static_cast<uint64_t>(chunkEntityCount));   // archetype entityCount
        writer(entitiesPerChunk);
        writer(static_cast<uint32_t>(1));                   // chunkCount = 1

        writer(static_cast<uint32_t>(1));                   // descriptorCount = 1
        writer(hierDesc->hash);
        writer(static_cast<uint64_t>(hierDesc->size));
        writer(static_cast<uint64_t>(hierDesc->alignment));
        writer(hierDesc->version);

        // Chunk 0: chunkEntityCount entities, then Hierarchy's per-entity
        // component data. The ComponentRegistry factory wires serializeVersioned
        // for every registered type regardless of triviality (ComponentRegistry.hpp
        // Register<T>), so Archetype::Serialize's real wire format for Hierarchy is
        // WriteVersionedComponent per entity (hash+version+POD data), not the
        // compressed-block path -- WriteVersionedComponent is public, so call it
        // directly to guarantee an exact format match. No disabledCount/words
        // section follows: this is the pre-bump format.
        writer(chunkEntityCount);
        for (uint32_t i = 0; i < chunkEntityCount; ++i)
        {
            writer(Astra::Entity(i + 1, 1));
        }
        for (uint32_t i = 0; i < chunkEntityCount; ++i)
        {
            Hierarchy h{};
            writer.WriteVersionedComponent(h);
        }

        ASSERT_FALSE(writer.HasError());
    }

    Astra::BinaryReader reader{std::span<const std::byte>(buf)};
    ASSERT_TRUE(reader.ReadHeader().IsOk());
    ASSERT_EQ(reader.GetVersion(), static_cast<uint16_t>(3));  // confirm the legacy (pre-bits) branch is driven

    Astra::ArchetypeChunkPool pool;
    auto result = Astra::Archetype::Deserialize(reader, registryDescriptors, &pool);
    ASSERT_TRUE(result.IsOk()) << "legacy load must succeed cleanly";
    auto archetype = std::move(*result.GetValue());

    ASSERT_EQ(archetype->GetChunkCount(), 1u);
    Astra::ArchetypeChunk& chunk = *archetype->GetChunks()[0];
    const Astra::ArchetypeColumnMeta& meta = archetype->GetColumnMeta();
    ASSERT_EQ(meta.enableableColumnCount, 1u);
    const int col = meta.enableableColumns[0];

    EXPECT_EQ(chunk.GetDisabledCount(col), 0u);
    for (uint32_t i = 0; i < chunkEntityCount; ++i)
    {
        EXPECT_FALSE(chunk.IsDisabled(col, i)) << "legacy load must be all-enabled at slot " << i;
    }
}

// s8.3: "v5 and older archives load through the same path". All of a v5
// archive's components are Table columns.
TEST(StorageMigration, FormatV5ArchivesLoadIntoUniversalSparseAndTableRegistries)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    NamedWorld world;
    for (const auto mode : {Astra::CompressionMode::None, Astra::CompressionMode::LZ4})
    {
        const auto v5 = SaveAsV5(*world.reg, mode);
        uint16_t version = 0;
        std::memcpy(&version, v5.data() + offsetof(Astra::BinaryHeader, version), sizeof(version));
        ASSERT_EQ(version, 5u);

        {   // Name declared Universal
            auto creg = std::make_shared<Astra::ComponentRegistry>();
            creg->RegisterComponents<Position, Name>();
            int inits = 0;
            Astra::Registry::Config cfg;
            cfg.AddUniversal<Name>(&MintName, &inits);
            auto loaded = Astra::Registry::Load(v5, creg, cfg);
            ASSERT_TRUE(loaded.IsOk()) << "error " << static_cast<int>(*loaded.GetError());
            Astra::Registry& out = **loaded.GetValue();
            EXPECT_EQ(inits, kEntities / 2);
            for (int i = 0; i < kEntities; i += 2)
            {
                ASSERT_NE(out.GetComponent<Name>(world.entities[i]), nullptr);
                EXPECT_EQ(out.GetComponent<Name>(world.entities[i])->value, LongName(i));
            }
            EXPECT_EQ(out.ValidateStorageInvariants(), "");
        }
        {   // Name Sparse
            auto creg = std::make_shared<Astra::ComponentRegistry>();
            creg->RegisterComponents<Position>();
            Astra::TestSupport::InstallWithStorage<Name>(*creg, Astra::Storage::Sparse);
            auto loaded = Astra::Registry::Load(v5, creg);
            ASSERT_TRUE(loaded.IsOk()) << "error " << static_cast<int>(*loaded.GetError());
            Astra::Registry& out = **loaded.GetValue();
            for (int i = 0; i < kEntities; ++i)
                EXPECT_EQ(out.HasComponentByHash(world.entities[i], Astra::TypeID<Name>::Hash()), i % 2 == 0);
            EXPECT_EQ(out.ValidateStorageInvariants(), "");
        }
        {   // Name still Table
            auto creg = std::make_shared<Astra::ComponentRegistry>();
            creg->RegisterComponents<Position, Name>();
            auto loaded = Astra::Registry::Load(v5, creg);
            ASSERT_TRUE(loaded.IsOk()) << "error " << static_cast<int>(*loaded.GetError());
            Astra::Registry& out = **loaded.GetValue();
            for (int i = 0; i < kEntities; ++i)
            {
                ASSERT_EQ(out.HasComponent<Name>(world.entities[i]), i % 2 == 0);
                if (i % 2 == 0)
                {
                    ASSERT_NE(out.GetComponent<Name>(world.entities[i]), nullptr);
                    EXPECT_EQ(out.GetComponent<Name>(world.entities[i])->value, LongName(i));
                }
            }
            EXPECT_EQ(out.ValidateStorageInvariants(), "");
        }
    }
}

namespace
{
    // Hand-built single-archetype {EnTag, Position} archive at format v5, following
    // the field order of Archetype::Serialize (see the legacy-format tests in
    // BinarySerializationTests). Version 5 is HARDCODED: it is the last format before the
    // storage-policies bump to 6, and v5 archives stay loadable. Five entities in one
    // chunk, EnTag first in descriptor order.
    //   withSection == false: a writer whose EnTag was a PLAIN tag. Flag 0, no column block.
    //   withSection == true:  a writer that stored EnTag as a bit-only column. Flag 1, zero
    //                         data bytes, then disabledCount 2 + one word with slots 1 and 3 set.
    constexpr uint32_t kTagArchiveCount = 5;

    void BuildTagArchive(std::vector<std::byte>& buf, const Astra::ComponentDescriptor& tag,
                         const Astra::ComponentDescriptor& pos, bool withSection)
    {
        Astra::BinaryHeader header;                               // magic/endianness, compression None
        header.version = 5;
        const auto* raw = reinterpret_cast<const std::byte*>(&header);
        buf.insert(buf.end(), raw, raw + sizeof(header));
        {
            Astra::BinaryWriter writer(buf);                      // memory mode appends after the header
            Astra::ComponentMask mask;
            mask.Set(tag.id);
            mask.Set(pos.id);
            Astra::TestSupport::WriteArchetypeMaskField(writer, mask, header.version);   // the writer itself reports the current version
            writer(static_cast<uint64_t>(kTagArchiveCount));      // archetype entityCount
            writer(static_cast<uint64_t>(8));                     // entitiesPerChunk bound
            writer(static_cast<uint32_t>(1));                     // chunkCount
            writer(static_cast<uint32_t>(2));                     // descriptorCount
            for (const Astra::ComponentDescriptor* d : {&tag, &pos})
            {
                writer(d->hash);
                writer(static_cast<uint64_t>(d->size));
                writer(static_cast<uint64_t>(d->alignment));
                writer(d->version);
                writer(static_cast<uint8_t>((d == &tag && withSection) ? 1 : 0));   // IM-9 has-section flag
            }
            writer(kTagArchiveCount);                             // chunk 0 entity count
            for (uint32_t i = 0; i < kTagArchiveCount; ++i)
                writer(Astra::Entity(i + 1, 1));
            if (withSection)                                      // EnTag block: no data, then the section
            {
                writer(static_cast<uint32_t>(2));
                writer(static_cast<uint64_t>((1ull << 1) | (1ull << 3)));
            }
            for (uint32_t i = 0; i < kTagArchiveCount; ++i)       // Position block
            {
                Position p{static_cast<float>(i), 1.0f, 2.0f};
                writer.WriteVersionedComponent(p);
            }
        }
    }
}

TEST(EnableableTagSerialization, ArchiveFromAPlainTagWriterLoadsAllEnabled)
{
    auto cr = std::make_shared<Astra::ComponentRegistry>();
    cr->RegisterComponents<EnTag, Position>();
    const Astra::ComponentDescriptor* tag = cr->GetComponentDescriptor(Astra::TypeID<EnTag>::Value());
    const Astra::ComponentDescriptor* pos = cr->GetComponentDescriptor(Astra::TypeID<Position>::Value());
    ASSERT_NE(tag, nullptr);
    ASSERT_NE(pos, nullptr);
    std::vector<Astra::ComponentDescriptor> descriptors;
    cr->GetAllDescriptors(descriptors);

    std::vector<std::byte> buf;
    BuildTagArchive(buf, *tag, *pos, /*withSection=*/false);
    Astra::BinaryReader reader{std::span<const std::byte>(buf)};
    ASSERT_TRUE(reader.ReadHeader().IsOk());
    Astra::ArchetypeChunkPool pool;
    auto result = Astra::Archetype::Deserialize(reader, descriptors, &pool);
    ASSERT_TRUE(result.IsOk()) << "flag 0 => no EnTag block in the stream; the reader must not expect one";
    auto archetype = std::move(*result.GetValue());

    const int col = archetype->GetColumnMeta().idToColumn[tag->id];
    ASSERT_GE(col, 0);                                            // THIS build stores EnTag as a bit-only column
    Astra::ArchetypeChunk& chunk = *archetype->GetChunks()[0];
    EXPECT_EQ(chunk.GetDisabledCount(col), 0u);
    for (uint32_t i = 0; i < kTagArchiveCount; ++i)
    {
        EXPECT_FALSE(chunk.IsDisabled(col, i)) << i;
        EXPECT_EQ(chunk.GetComponent<Position>(i)->x, static_cast<float>(i)) << "stream desync at " << i;
    }
}

TEST(EnableableTagSerialization, BitOnlySectionAppliesWhenThisBuildHasTheColumn)
{
    auto cr = std::make_shared<Astra::ComponentRegistry>();
    cr->RegisterComponents<EnTag, Position>();
    const Astra::ComponentDescriptor* tag = cr->GetComponentDescriptor(Astra::TypeID<EnTag>::Value());
    const Astra::ComponentDescriptor* pos = cr->GetComponentDescriptor(Astra::TypeID<Position>::Value());
    ASSERT_NE(tag, nullptr);
    ASSERT_NE(pos, nullptr);
    std::vector<Astra::ComponentDescriptor> descriptors;
    cr->GetAllDescriptors(descriptors);

    std::vector<std::byte> buf;
    BuildTagArchive(buf, *tag, *pos, /*withSection=*/true);
    Astra::BinaryReader reader{std::span<const std::byte>(buf)};
    ASSERT_TRUE(reader.ReadHeader().IsOk());
    Astra::ArchetypeChunkPool pool;
    auto result = Astra::Archetype::Deserialize(reader, descriptors, &pool);
    ASSERT_TRUE(result.IsOk());
    auto archetype = std::move(*result.GetValue());

    const int col = archetype->GetColumnMeta().idToColumn[tag->id];
    ASSERT_GE(col, 0);
    Astra::ArchetypeChunk& chunk = *archetype->GetChunks()[0];
    EXPECT_EQ(chunk.GetDisabledCount(col), 2u);
    for (uint32_t i = 0; i < kTagArchiveCount; ++i)
    {
        EXPECT_EQ(chunk.IsDisabled(col, i), i == 1 || i == 3) << i;
        EXPECT_EQ(chunk.GetComponent<Position>(i)->x, static_cast<float>(i)) << "stream desync at " << i;
    }
}

TEST(EnableableTagSerialization, BitOnlySectionIsConsumedWhenThisBuildHasNoColumn)
{
    // The archive writer stored EnTag as a bit-only column (flag 1). Simulate a loading
    // build where EnTag is a PLAIN tag by clearing isEnableable on the descriptor copy
    // handed to Deserialize. The section must be consumed (stream stays in sync) and dropped.
    auto cr = std::make_shared<Astra::ComponentRegistry>();
    cr->RegisterComponents<EnTag, Position>();
    const Astra::ComponentDescriptor* tag = cr->GetComponentDescriptor(Astra::TypeID<EnTag>::Value());
    const Astra::ComponentDescriptor* pos = cr->GetComponentDescriptor(Astra::TypeID<Position>::Value());
    ASSERT_NE(tag, nullptr);
    ASSERT_NE(pos, nullptr);
    std::vector<Astra::ComponentDescriptor> descriptors;
    cr->GetAllDescriptors(descriptors);
    for (Astra::ComponentDescriptor& d : descriptors)
        if (d.id == tag->id)
            d.isEnableable = false;

    std::vector<std::byte> buf;
    BuildTagArchive(buf, *tag, *pos, /*withSection=*/true);
    Astra::BinaryReader reader{std::span<const std::byte>(buf)};
    ASSERT_TRUE(reader.ReadHeader().IsOk());
    Astra::ArchetypeChunkPool pool;
    auto result = Astra::Archetype::Deserialize(reader, descriptors, &pool);
    ASSERT_TRUE(result.IsOk()) << "flag 1 => the section must be consumed even with no local column";
    auto archetype = std::move(*result.GetValue());

    EXPECT_EQ(archetype->GetColumnMeta().idToColumn[tag->id], -1);   // plain tag here: no column
    Astra::ArchetypeChunk& chunk = *archetype->GetChunks()[0];
    for (uint32_t i = 0; i < kTagArchiveCount; ++i)
        EXPECT_EQ(chunk.GetComponent<Position>(i)->x, static_cast<float>(i)) << "stream desync at " << i;
}

// Archetype records older than kArchetypeCountRecordVersion keep their mask words.
// This binary reads the checked-in v6 blobs, which a 192-id build wrote with three.
static_assert(Astra::kLegacyArchiveMaskWords == 3, "AstraTestLegacy reads archives written with 3 mask words");

namespace
{
    uint64_t ReadU64At(const std::vector<std::byte>& buf, size_t offset)
    {
        uint64_t v = 0;
        std::memcpy(&v, buf.data() + offset, sizeof(v));
        return v;
    }
}

TEST(LegacyFormat, V6RecordKeepsMaskWords)
{
    Astra::Registry reg;
    (void)reg.CreateEntity<Position, Velocity>();
    Astra::Archetype* arch = reg.GetArchetypeManager()->FindArchetype<Position, Velocity>();
    ASSERT_NE(arch, nullptr);

    std::vector<std::byte> buf;
    {
        Astra::BinaryWriter writer(buf);   // memory mode: compression None
        Astra::BinaryHeader header;
        header.version = 6;
        writer.WriteHeader(header);        // the writer's version follows the stamp
        arch->Serialize(writer);
        ASSERT_FALSE(writer.HasError());
    }

    constexpr size_t kHeader = sizeof(Astra::BinaryHeader);
    ASSERT_GE(buf.size(), kHeader + (Astra::kLegacyArchiveMaskWords + 1) * sizeof(uint64_t));
    size_t bits = 0;
    for (size_t w = 0; w < Astra::kLegacyArchiveMaskWords; ++w)
        bits += static_cast<size_t>(std::popcount(ReadU64At(buf, kHeader + w * sizeof(uint64_t))));
    EXPECT_EQ(bits, 2u);
    EXPECT_EQ(ReadU64At(buf, kHeader + Astra::kLegacyArchiveMaskWords * sizeof(uint64_t)), 1u);   // entity count

    // And a v6 reader takes the words back off.
    std::vector<Astra::ComponentDescriptor> descriptors;
    reg.GetComponentRegistry()->GetAllDescriptors(descriptors);
    Astra::BinaryReader reader{std::span<const std::byte>(buf)};
    ASSERT_TRUE(reader.ReadHeader().IsOk());
    ASSERT_EQ(reader.GetVersion(), 6u);
    Astra::ArchetypeChunkPool pool;
    auto loaded = Astra::Archetype::Deserialize(reader, descriptors, &pool);
    ASSERT_TRUE(loaded.IsOk()) << "error " << static_cast<int>(*loaded.GetError());
    EXPECT_EQ((*loaded.GetValue())->GetEntityCount(), 1u);
}

TEST(LegacyFormat, V6MaskPopcountMismatchIsCorrupt)
{
    auto cr = std::make_shared<Astra::ComponentRegistry>();
    cr->RegisterComponents<Position, Velocity>();
    const Astra::ComponentDescriptor* posDesc = cr->GetComponentDescriptor(Astra::TypeID<Position>::Value());
    ASSERT_NE(posDesc, nullptr);
    std::vector<Astra::ComponentDescriptor> descriptors;
    cr->GetAllDescriptors(descriptors);

    // A v6 record naming one descriptor, Position, under the given mask.
    auto build = [&](const Astra::ComponentMask& mask)
    {
        std::vector<std::byte> buf;
        Astra::BinaryHeader header;
        header.version = 6;
        const auto* raw = reinterpret_cast<const std::byte*>(&header);
        buf.insert(buf.end(), raw, raw + sizeof(header));
        {
            Astra::BinaryWriter writer(buf);   // memory mode appends after the header bytes
            Astra::TestSupport::WriteArchetypeMaskField(writer, mask, header.version);
            writer(static_cast<uint64_t>(0));               // archetype entityCount
            writer(static_cast<uint64_t>(1));               // max chunk entity count
            writer(static_cast<uint32_t>(0));               // chunkCount
            writer(static_cast<uint32_t>(1));               // descriptorCount
            writer(posDesc->hash);
            writer(static_cast<uint64_t>(posDesc->size));
            writer(static_cast<uint64_t>(posDesc->alignment));
            writer(posDesc->version);
            writer(static_cast<uint8_t>(0));                // has-disabled-section flag
            EXPECT_FALSE(writer.HasError());
        }
        return buf;
    };

    Astra::ArchetypeChunkPool pool;
    {
        Astra::ComponentMask honest;
        honest.Set(posDesc->id);
        const auto buf = build(honest);
        Astra::BinaryReader reader{std::span<const std::byte>(buf)};
        ASSERT_TRUE(reader.ReadHeader().IsOk());
        auto ok = Astra::Archetype::Deserialize(reader, descriptors, &pool);
        ASSERT_TRUE(ok.IsOk()) << "the matching-popcount control must load";
    }
    {
        Astra::ComponentMask twoBits;
        twoBits.Set(posDesc->id);
        twoBits.Set(Astra::TypeID<Velocity>::Value());
        const auto buf = build(twoBits);
        Astra::BinaryReader reader{std::span<const std::byte>(buf)};
        ASSERT_TRUE(reader.ReadHeader().IsOk());
        auto bad = Astra::Archetype::Deserialize(reader, descriptors, &pool);
        ASSERT_TRUE(bad.IsErr());
        EXPECT_EQ(*bad.GetError(), Astra::SerializationError::CorruptedData);
    }
}

// The legacy word helpers: bit i of word w is id 64 * w + i, and words past the
// mask's own width read 0.
TEST(LegacyFormat, LegacyMaskWordsHelpers)
{
    Astra::ComponentMask mask;
    mask.Set(static_cast<Astra::ComponentID>(64 * Astra::kLegacyArchiveMaskWords - 1));
    EXPECT_TRUE(Astra::Detail::MaskFitsLegacyWords(mask));
    EXPECT_EQ(Astra::Detail::LegacyMaskWord(mask, Astra::kLegacyArchiveMaskWords - 1), 1ull << 63);
    EXPECT_EQ(Astra::Detail::LegacyMaskWord(mask, Astra::kLegacyArchiveMaskWords + 5), 0u);
}

namespace
{
    // A v6 archetype-manager stream, header included: `archetypeCount`, an empty entity
    // map, one root record holding `maskWords` mask words (all 0) and no chunks or
    // descriptors, then `padding` zero bytes.
    std::vector<std::byte> V6ManagerStream(uint32_t archetypeCount, size_t maskWords, size_t padding)
    {
        std::vector<std::byte> buf;
        Astra::BinaryHeader header;
        header.version = 6;
        const auto* raw = reinterpret_cast<const std::byte*>(&header);
        buf.insert(buf.end(), raw, raw + sizeof(header));
        {
            Astra::BinaryWriter writer(buf);   // memory mode appends after the header bytes
            writer(archetypeCount);
            writer(uint32_t{0});               // entity map count
            writer(uint32_t{0});               // archetype index
            for (size_t w = 0; w < maskWords; ++w)
                writer(uint64_t{0});           // mask word
            writer(uint64_t{0});               // archetype entityCount
            writer(uint64_t{1});               // max chunk entity count
            writer(uint32_t{0});               // chunkCount
            writer(uint32_t{0});               // descriptorCount
            writer(uint64_t{0});               // trailing per-archetype entity count
            for (size_t i = 0; i < padding; ++i)
                writer(uint8_t{0});
            EXPECT_FALSE(writer.HasError());
        }
        return buf;
    }

    struct LegacyLoadOutcome
    {
        bool loaded = false;
        bool readerError = false;
        size_t position = 0;     // reader position when Deserialize returned
        int macroLogs = 0;       // error logs naming ASTRA_LEGACY_ARCHIVE_MASK_WORDS
    };

    void CountMacroLogs(const Astra::LogRecord& r, void* user) noexcept
    {
        if (r.level == Astra::LogLevel::Error && r.message.find("ASTRA_LEGACY_ARCHIVE_MASK_WORDS") != std::string_view::npos)
            ++*static_cast<int*>(user);
    }

    LegacyLoadOutcome DeserializeV6Manager(const std::vector<std::byte>& buf)
    {
        LegacyLoadOutcome out;
        Astra::Testing::ScopedLogSink sink(&CountMacroLogs, &out.macroLogs);
        Astra::BinaryReader reader{std::span<const std::byte>(buf)};
        EXPECT_TRUE(reader.ReadHeader().IsOk());
        EXPECT_EQ(reader.GetVersion(), 6u);
        auto cr = std::make_shared<Astra::ComponentRegistry>();
        Astra::EntityTable table;
        Astra::ArchetypeManager manager(cr, Astra::ArchetypeChunkPool::Config{}, &table);
        out.loaded = manager.Deserialize(reader);
        out.readerError = reader.HasError();
        out.position = reader.GetPosition();
        return out;
    }

    // Bytes of the smallest legacy record above, without its mask words.
    constexpr size_t kRecordBytesWithoutMask = sizeof(uint32_t) + 2 * sizeof(uint64_t) + 2 * sizeof(uint32_t) + sizeof(uint64_t);
    constexpr size_t kAfterManagerCounts = sizeof(Astra::BinaryHeader) + 2 * sizeof(uint32_t);
}

// The archetype-count bound counts a legacy record's mask words. Here the bytes left
// hold two records only if a record had no mask words, so a bound that forgot them
// would let the count through to a truncated read; the real bound refuses before
// any record is read.
TEST(LegacyFormat, V6ArchetypeCountBoundCountsMaskWords)
{
    constexpr size_t kWords = Astra::kLegacyArchiveMaskWords;
    {
        const auto out = DeserializeV6Manager(V6ManagerStream(1, kWords, 0));
        EXPECT_TRUE(out.loaded) << "the smallest legacy record must pass the bound";
    }
    {
        const size_t padding = 2 * kRecordBytesWithoutMask - (kRecordBytesWithoutMask + kWords * sizeof(uint64_t));
        const auto out = DeserializeV6Manager(V6ManagerStream(2, kWords, padding));
        EXPECT_FALSE(out.loaded);
        EXPECT_FALSE(out.readerError) << "refused by a read past the end, not by the count bound";
        EXPECT_EQ(out.position, kAfterManagerCounts) << "a record was read before the refusal";
    }
}

// An archive whose legacy records hold a different number of mask words than this
// build reads (ASTRA_LEGACY_ARCHIVE_MASK_WORDS set for another component ceiling) is
// refused, and the error log names the macro, whether the count bound or the record
// parse is what refuses it.
TEST(LegacyFormat, MaskWordCountMismatchIsRefusedAndLogged)
{
    constexpr size_t kWords = Astra::kLegacyArchiveMaskWords;
#if MOSAIC_ACTIVE_LEVEL <= MOSAIC_LEVEL_ERROR
    constexpr bool kErrorsLogged = true;
#else
    constexpr bool kErrorsLogged = false;
#endif
    {
        const auto out = DeserializeV6Manager(V6ManagerStream(1, kWords, 0));
        EXPECT_TRUE(out.loaded);
        EXPECT_EQ(out.macroLogs, 0);
    }
    {   // one word short: too few bytes for even one record, so the count bound refuses
        const auto out = DeserializeV6Manager(V6ManagerStream(1, kWords - 1, 0));
        EXPECT_FALSE(out.loaded);
        EXPECT_EQ(out.position, kAfterManagerCounts);
        if (kErrorsLogged)
            EXPECT_EQ(out.macroLogs, 1);
    }
    {   // one word short, padded to a full record's size: the record parse refuses
        const auto out = DeserializeV6Manager(V6ManagerStream(1, kWords - 1, sizeof(uint64_t)));
        EXPECT_FALSE(out.loaded);
        EXPECT_GT(out.position, kAfterManagerCounts);
        if (kErrorsLogged)
            EXPECT_EQ(out.macroLogs, 1);
    }
}

// A v2 archive has no root record, but its writers wrote a map row for every live
// entity: each one was placed in some archetype, and the row of one placed in the
// root pointed at the unwritten root, which today's reader refuses. So a v2 archive
// that loads locates every live entity, and one with a live entity no row places is
// refused like a v7 archive. Here the one slot is in a zero-component record, which
// merges into the root.
TEST(LegacyFormat, V2LiveEntityWithoutARowIsRefused)
{
    // The archetype-count bound also counts the unwritten root, so the stream carries
    // a few entities to stay above it.
    constexpr int kPlaced = 3;
    auto build = [](bool withUnplacedEntity)
    {
        auto creg = std::make_shared<Astra::ComponentRegistry>();
        Astra::Registry reg(creg);
        std::vector<Astra::Entity> placed;
        for (int i = 0; i < kPlaced; ++i)
            placed.push_back(reg.CreateEntity());
        if (withUnplacedEntity)
            (void)reg.CreateEntity();

        Astra::ArchetypeChunkPool pool;
        Astra::Archetype record(Astra::ComponentMask{});
        record.SetComponentPool(&pool);
        record.Initialize({});
        std::vector<Astra::EntityLocation> locations;
        for (const Astra::Entity e : placed)
            locations.push_back(record.AddEntity(e));

        std::vector<std::byte> buf;
        Astra::BinaryWriter w(buf);   // memory mode: compression None
        Astra::BinaryHeader header;
        header.version = 2;
        w.WriteHeader(header);        // the writer's version follows the stamp
        reg.GetEntityManager().Serialize(w);
        w(uint32_t{2});               // archetypeCount: the unwritten root and record 1
        w(static_cast<uint32_t>(kPlaced));   // entity map rows
        w(uint32_t{1});               // archetype index
        record.Serialize(w);          // a v2 record: mask words, no descriptors
        w(static_cast<uint64_t>(kPlaced));   // trailing per-archetype entity count
        for (int i = 0; i < kPlaced; ++i)
        {
            w(placed[i]);
            w(uint32_t{1});
            w(locations[i].chunkIndex);
            w(locations[i].entityIndex);
        }
        reg.GetRelationshipGraph().Serialize(w);
        w(uint32_t{0});               // ResourceStorage::Serialize of an empty store
        w.FinalizeHeader();
        EXPECT_FALSE(w.HasError());
        return std::make_pair(buf, placed);
    };

    {
        const auto [buf, placed] = build(false);
        auto r = Astra::Registry::Load(std::span<const std::byte>(buf), std::make_shared<Astra::ComponentRegistry>());
        ASSERT_TRUE(r.IsOk()) << "control: every live entity has a row (error " << static_cast<int>(*r.GetError()) << ")";
        Astra::Registry& out = **r.GetValue();
        EXPECT_EQ(out.Size(), static_cast<size_t>(kPlaced));
        size_t seen = 0;
        out.CreateView<>().ForEach([&](Astra::Entity) { ++seen; });
        EXPECT_EQ(seen, static_cast<size_t>(kPlaced));
        for (const Astra::Entity e : placed)
        {
            out.DestroyEntity(e);
            EXPECT_FALSE(out.IsValid(e));
        }
    }
    {
        const auto [buf, placed] = build(true);
        auto r = Astra::Registry::Load(std::span<const std::byte>(buf), std::make_shared<Astra::ComponentRegistry>());
        ASSERT_TRUE(r.IsErr()) << "a live entity with no row loaded";
        EXPECT_EQ(*r.GetError(), Astra::SerializationError::CorruptedData);
    }
}
