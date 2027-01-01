// Chunk sizes of tag-only archetypes. Such an archetype has no component data, but
// each enableable tag still owns a version stamp (4 bytes) and one 8-byte disabled
// word per 64 slots inside the chunk. The chunk's byte size and slot count must
// leave room for them. A tag-only chunk also has one slot per 64 bytes at most.
//
// The expected sizes below are worked out by hand from those numbers.

#include <gtest/gtest.h>
#include <Astra/Astra.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <vector>

#include "../TestComponents.hpp"
#include "../Support/ArchiveRecord.hpp"
#include "../Support/StorageOverride.hpp"

namespace
{
    constexpr Astra::ComponentID kFirstTag = 10;

    struct FourBytes
    {
        int32_t value = 0;
    };

    // An enableable tag at a chosen id, with a hash no real type has. `tracked` also
    // marks it change-tracked, which only a hand-built descriptor can do: the typed
    // factory refuses a change-tracked empty type.
    Astra::ComponentDescriptor TagDescriptor(Astra::ComponentID id, bool tracked = false)
    {
        Astra::ComponentDescriptor d = Astra::ComponentRegistry::MakeDescriptor<Astra::Test::EnTag>(id, nullptr);
        d.id = id;
        d.hash = 0x7A60'0000'0000'0000ull + id;
        d.name = "raw tag";
        d.isChangeTracked = tracked;
        return d;
    }

    std::vector<Astra::ComponentDescriptor> Tags(size_t count, bool tracked = false)
    {
        std::vector<Astra::ComponentDescriptor> tags;
        for (size_t i = 0; i < count; ++i)
            tags.push_back(TagDescriptor(static_cast<Astra::ComponentID>(kFirstTag + i), tracked));
        return tags;
    }

    std::unique_ptr<Astra::Archetype> MakeArchetype(const std::vector<Astra::ComponentDescriptor>& tags,
                                                    Astra::ArchetypeChunkPool& pool)
    {
        Astra::ComponentMask mask;
        for (const Astra::ComponentDescriptor& d : tags)
            mask.Set(d.id);
        auto archetype = std::make_unique<Astra::Archetype>(mask);
        archetype->SetComponentPool(&pool);
        archetype->Initialize(tags);
        return archetype;
    }

    // One past the last byte any per-column region of the chunk uses.
    size_t RegionsEnd(const Astra::ArchetypeColumnMeta& meta, const Astra::ArchetypeChunk& chunk)
    {
        constexpr size_t none = std::numeric_limits<size_t>::max();
        size_t end = 0;
        for (uint16_t c = 0; c < meta.columnCount; ++c)
        {
            if (const size_t words = chunk.GetDisabledWordsOffset(c); words != none)
                end = std::max(end, words + (chunk.GetCapacity() + 63) / 64 * 8);
            if (const size_t ticks = chunk.GetTicksOffset(c); ticks != none)
                end = std::max(end, ticks + chunk.GetCapacity() * 8);
        }
        return end;
    }

    void ExpectRegionsFit(const Astra::Archetype& archetype)
    {
        for (const auto& chunk : archetype.GetChunks())
        {
            EXPECT_LE(RegionsEnd(archetype.GetColumnMeta(), *chunk), chunk->GetChunkBytes())
                << archetype.GetColumnMeta().columnCount << " columns, " << chunk->GetCapacity() << " slots";
        }
    }

    struct SizeCase
    {
        size_t tags;
        size_t slots;
        size_t bytes;
    };

    // A new archetype's first chunk has exactly the expected size and holds its regions.
    void ExpectFirstChunk(const SizeCase& expected, bool tracked, Astra::ArchetypeChunkPool& pool)
    {
        SCOPED_TRACE(testing::Message() << expected.tags << (tracked ? " tracked tags" : " tags"));
        const auto archetype = MakeArchetype(Tags(expected.tags, tracked), pool);
        ASSERT_TRUE(archetype->IsInitialized());
        ASSERT_EQ(archetype->GetChunks().size(), 1u);
        EXPECT_EQ(archetype->GetChunks()[0]->GetCapacity(), expected.slots);
        EXPECT_EQ(archetype->GetChunks()[0]->GetChunkBytes(), expected.bytes);
        ExpectRegionsFit(*archetype);
    }

    // Saves an archetype of `count` tags holding `entities` entities, every tag of every
    // odd entity disabled, and loads it into a fresh pool.
    void ExpectLoadedChunk(const SizeCase& expected, uint32_t entities, bool tracked)
    {
        SCOPED_TRACE(testing::Message() << expected.tags << (tracked ? " tracked tags, " : " tags, ") << entities << " entities");
        const std::vector<Astra::ComponentDescriptor> tags = Tags(expected.tags, tracked);
        std::vector<std::byte> record;
        {
            Astra::ArchetypeChunkPool pool;
            const auto saved = MakeArchetype(tags, pool);
            for (uint32_t i = 0; i < entities; ++i)
                (void)saved->AddEntity(Astra::Entity(i, 1));
            ExpectRegionsFit(*saved);
            ASSERT_EQ(saved->GetChunks().size(), 1u);
            for (uint16_t c = 0; c < saved->GetColumnMeta().columnCount; ++c)
                for (uint32_t i = 1; i < entities; i += 2)
                    saved->GetChunks()[0]->SetDisabled(c, i, true);
            Astra::BinaryWriter writer(record);
            saved->Serialize(writer);
            ASSERT_FALSE(writer.HasError());
        }

        Astra::ArchetypeChunkPool pool;
        Astra::BinaryReader reader{std::span<const std::byte>(record)};
        auto result = Astra::Archetype::Deserialize(reader, tags, &pool);
        ASSERT_TRUE(result.IsOk()) << "error " << static_cast<int>(*result.GetError());
        const Astra::Archetype& loaded = **result.GetValue();
        ASSERT_EQ(loaded.GetChunks().size(), 1u);
        const Astra::ArchetypeChunk& chunk = *loaded.GetChunks()[0];
        EXPECT_EQ(chunk.GetCapacity(), expected.slots);
        EXPECT_EQ(chunk.GetChunkBytes(), expected.bytes);
        ExpectRegionsFit(loaded);
        for (uint16_t c = 0; c < loaded.GetColumnMeta().columnCount; ++c)
            for (uint32_t i = 0; i < entities; ++i)
                ASSERT_EQ(chunk.IsDisabled(c, i), i % 2 == 1) << "column " << c << ", slot " << i;
    }

    std::shared_ptr<Astra::ComponentRegistry> RegistryWithTags(size_t count)
    {
        auto creg = std::make_shared<Astra::ComponentRegistry>();
        const Astra::ModuleToken me = Astra::Detail::CurrentModuleIdentity().token;
        for (const Astra::ComponentDescriptor& d : Tags(count))
            EXPECT_EQ(creg->InstallOwned(d.id, 1u, d, me), Astra::InstallResult::Installed);
        return creg;
    }

    Astra::Entity CreateEntityWithTags(Astra::Registry& reg, size_t count)
    {
        const Astra::Entity e = reg.CreateEntity();
        const std::byte unused{};
        for (size_t i = 0; i < count; ++i)
            EXPECT_TRUE(reg.AddComponentByID(e, static_cast<Astra::ComponentID>(kFirstTag + i), &unused, 0));
        return e;
    }

    void ExpectAllRegionsFit(Astra::Registry& reg)
    {
        for (const Astra::Archetype* archetype : reg.GetArchetypeManager()->GetArchetypes())
            ExpectRegionsFit(*archetype);
    }
}

TEST(TagOnlyChunk, NewChunkHoldsThePerColumnRegions)
{
    Astra::ArchetypeChunkPool pool;   // 16384-byte tag-only chunks: at most 256 slots
    ExpectFirstChunk({0, 256, 16384}, false, pool);
    ExpectFirstChunk({6, 256, 16384}, false, pool);
    // 256 slots cost 4 + 32 bytes a tag, 192 slots 4 + 24, 64 slots 4 + 8.
    ExpectFirstChunk({455, 256, 16384}, false, pool);
    ExpectFirstChunk({456, 192, 16384}, false, pool);
    ExpectFirstChunk({1365, 64, 16384}, false, pool);
    // No slot fits 16384 bytes any more: the chunk grows to what one entity needs,
    // 1366 * 4 + 1366 * 8.
    ExpectFirstChunk({1366, 64, 16392}, false, pool);
}

TEST(TagOnlyChunk, NewChunkHoldsTickColumnsOfHandBuiltTrackedTags)
{
    Astra::ArchetypeChunkPool pool;
    // A tracked tag also has 8 bytes a slot: 7 * (4 + 32 + 2048) fits, 8 times that does not.
    ExpectFirstChunk({7, 256, 16384}, true, pool);
    ExpectFirstChunk({8, 251, 16384}, true, pool);
}

// The largest chunk the pool makes bounds the number of tags. Past it the archetype
// has no chunk and takes no entity, like one whose data is too large.
TEST(TagOnlyChunk, TooManyTagsForTheLargestChunkAreRefused)
{
    Astra::ArchetypeChunkPool::Config config;
    config.chunkSize = 4096;
    config.maxChunkBytes = 4096;
    Astra::ArchetypeChunkPool pool(config);
    ExpectFirstChunk({341, 64, 4096}, false, pool);   // 1364, aligned to 1368, + 2728

    const auto archetype = MakeArchetype(Tags(342), pool);   // 1368 + 2736
    EXPECT_FALSE(archetype->IsInitialized());
    EXPECT_TRUE(archetype->GetChunks().empty());
    EXPECT_FALSE(archetype->AddEntity(Astra::Entity(0, 1)).IsValid());
}

TEST(TagOnlyChunk, LoadedChunkHoldsThePerColumnRegions)
{
    // A loaded chunk is an exact fit: 64 bytes a slot, or the regions when they need more.
    ExpectLoadedChunk({5, 1, 64}, 1, false);      // 20, aligned to 24, + 40
    ExpectLoadedChunk({6, 1, 72}, 1, false);      // 24 + 48
    ExpectLoadedChunk({7, 1, 88}, 1, false);      // 28, aligned to 32, + 56
    ExpectLoadedChunk({6, 2, 128}, 2, false);
    ExpectLoadedChunk({6, 65, 4160}, 65, false);
    ExpectLoadedChunk({6, 1, 120}, 1, true);      // 24 + 48 + 48 of ticks
    ExpectLoadedChunk({600, 64, 7200}, 2, false); // 2400 + 4800: one word a tag, so 64 slots
}

// A record can claim more entities than any pool has room for. The chunk is refused
// before it is allocated. 65536 slots cost 4 + 8192 bytes a tag, and no pool makes a
// chunk above 1 MB.
TEST(TagOnlyChunk, LoadRefusesAChunkLargerThanAnyPoolMakes)
{
    auto load = [](size_t tagCount)
    {
        const std::vector<Astra::ComponentDescriptor> tags = Tags(tagCount);
        Astra::ComponentMask mask;
        for (const Astra::ComponentDescriptor& d : tags)
            mask.Set(d.id);

        std::vector<std::byte> record;
        {
            Astra::BinaryWriter writer(record);
            Astra::TestSupport::WriteArchetypeMaskField(writer, mask);
            writer(static_cast<uint64_t>(65536));            // archetype entityCount
            writer(static_cast<uint64_t>(65536));            // max chunk entity count
            writer(static_cast<uint32_t>(1));                // chunkCount
            writer(static_cast<uint32_t>(tagCount));         // descriptorCount
            for (const Astra::ComponentDescriptor& d : tags)
            {
                writer(d.hash);
                writer(static_cast<uint64_t>(d.size));
                writer(static_cast<uint64_t>(d.alignment));
                writer(d.version);
                writer(static_cast<uint8_t>(1));             // has-disabled-section flag
            }
            writer(static_cast<uint32_t>(65536));            // chunkEntityCount; no entities follow
            EXPECT_FALSE(writer.HasError());
        }
        Astra::ArchetypeChunkPool pool;
        Astra::BinaryReader reader{std::span<const std::byte>(record)};
        auto result = Astra::Archetype::Deserialize(reader, tags, &pool);
        EXPECT_TRUE(result.IsErr());
        return result.IsErr() ? *result.GetError() : Astra::SerializationError::None;
    };

    EXPECT_NE(load(127), Astra::SerializationError::SizeMismatch);   // 1040896 bytes: fails on the missing entities
    EXPECT_EQ(load(128), Astra::SerializationError::SizeMismatch);   // 1049088 bytes
}

// That limit is for tag-only archetypes. A chunk of small components saved before they
// were change-tracked needs more than 1 MB once every slot gains its ticks, and loads.
TEST(TagOnlyChunk, LoadGrowsADataChunkWhoseComponentsBecameTracked)
{
    constexpr uint32_t kEntities = 50000;   // (4 + 4) bytes each when saved, (4 + 4 + 8 + 8) when loaded
    std::vector<Astra::ComponentDescriptor> components;
    for (Astra::ComponentID id = kFirstTag; id < kFirstTag + 2; ++id)
    {
        Astra::ComponentDescriptor d = Astra::ComponentRegistry::MakeDescriptor<FourBytes>(id, nullptr);
        d.id = id;
        d.hash = 0x7A60'0000'0000'0000ull + id;
        components.push_back(d);
    }

    std::vector<std::byte> record;
    {
        Astra::ArchetypeChunkPool::Config config;
        config.minChunkBytes = config.maxChunkBytes;     // one chunk takes them all
        Astra::ArchetypeChunkPool pool(config);
        const auto saved = MakeArchetype(components, pool);
        for (uint32_t i = 0; i < kEntities; ++i)
            (void)saved->AddEntity(Astra::Entity(i, 1));
        ASSERT_EQ(saved->GetChunks().size(), 1u);
        Astra::BinaryWriter writer(record);
        saved->Serialize(writer);
        ASSERT_FALSE(writer.HasError());
    }

    for (Astra::ComponentDescriptor& d : components)
        d.isChangeTracked = true;
    Astra::ArchetypeChunkPool pool;
    Astra::BinaryReader reader{std::span<const std::byte>(record)};
    auto result = Astra::Archetype::Deserialize(reader, components, &pool);
    ASSERT_TRUE(result.IsOk()) << "error " << static_cast<int>(*result.GetError());
    EXPECT_EQ((*result.GetValue())->GetEntityCount(), kEntities);
    ExpectRegionsFit(**result.GetValue());
}

TEST(TagOnlyChunk, CompactionRepacksChunksThatOutgrewTheDefaultSize)
{
    Astra::ArchetypeChunkPool::Config config;
    config.chunkSize = 4096;
    Astra::ArchetypeChunkPool pool(config);
    const auto archetype = MakeArchetype(Tags(342), pool);   // 4104 bytes and 64 slots a chunk
    ASSERT_TRUE(archetype->IsInitialized());
    for (uint32_t i = 0; i < 130; ++i)
        (void)archetype->AddEntity(Astra::Entity(i, 1));
    ASSERT_EQ(archetype->GetChunks().size(), 3u);
    ExpectRegionsFit(*archetype);
    for (const auto& chunk : archetype->GetChunks())
        for (size_t slot = 0; slot < chunk->GetCount(); ++slot)
            if (chunk->GetEntity(slot).GetID() % 3 == 0)
                chunk->SetDisabled(341, slot, true);

    for (size_t slot = 64; slot-- > 0;)
        (void)archetype->RemoveEntity(Astra::EntityLocation::Create(0, slot));
    for (size_t slot = 64; slot-- > 24;)
        (void)archetype->RemoveEntity(Astra::EntityLocation::Create(1, slot));
    ASSERT_EQ(archetype->GetEntityCount(), 26u);

    (void)archetype->CompactChunks();
    ASSERT_EQ(archetype->GetChunks().size(), 1u);
    const Astra::ArchetypeChunk& chunk = *archetype->GetChunks()[0];
    EXPECT_EQ(chunk.GetCount(), 26u);
    EXPECT_EQ(chunk.GetChunkBytes(), 4104u);
    ExpectRegionsFit(*archetype);
    for (size_t slot = 0; slot < chunk.GetCount(); ++slot)
        EXPECT_EQ(chunk.IsDisabled(341, slot), chunk.GetEntity(slot).GetID() % 3 == 0) << "slot " << slot;
}

TEST(TagOnlyChunk, EntityWithHundredsOfTagsKeepsEveryBit)
{
    constexpr size_t kTags = 456;   // the first count that 256 slots have no room for
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    Astra::Registry reg(RegistryWithTags(kTags));
    const Astra::Entity e = CreateEntityWithTags(reg, kTags);
    ExpectAllRegionsFit(reg);
    for (size_t i = 0; i < kTags; i += 2)
        EXPECT_TRUE(reg.SetEnabledByID(e, static_cast<Astra::ComponentID>(kFirstTag + i), false));
    for (size_t i = 0; i < kTags; ++i)
        EXPECT_EQ(reg.IsEnabledByID(e, static_cast<Astra::ComponentID>(kFirstTag + i)), i % 2 == 1) << "tag " << i;
}

TEST(TagOnlyChunk, SixTagsSurviveSaveAndLoad)
{
    constexpr size_t kTags = 6;
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    const auto creg = RegistryWithTags(kTags);
    Astra::Registry reg(creg);
    const Astra::Entity e = CreateEntityWithTags(reg, kTags);
    for (size_t i = 0; i < kTags; i += 2)
        ASSERT_TRUE(reg.SetEnabledByID(e, static_cast<Astra::ComponentID>(kFirstTag + i), false));

    auto saved = reg.Save();
    ASSERT_TRUE(saved.IsOk());
    auto result = Astra::Registry::Load(*saved.GetValue(), creg);
    ASSERT_TRUE(result.IsOk()) << "error " << static_cast<int>(*result.GetError());
    Astra::Registry& loaded = **result.GetValue();
    ExpectAllRegionsFit(loaded);
    for (size_t i = 0; i < kTags; ++i)
        EXPECT_EQ(loaded.IsEnabledByID(e, static_cast<Astra::ComponentID>(kFirstTag + i)), i % 2 == 1) << "tag " << i;
}
