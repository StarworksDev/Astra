#include <gtest/gtest.h>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>
#include "Astra/Archetype/Archetype.hpp"
#include "Astra/Archetype/ArchetypeChunkPool.hpp"
#include "Astra/Component/ComponentRegistry.hpp"
#include "Astra/Entity/EntityManager.hpp"
#include "Astra/Registry/Registry.hpp"
#include "Astra/Serialization/BinaryReader.hpp"
#include "Astra/Serialization/BinaryWriter.hpp"
#include "Astra/Serialization/LoadLimits.hpp"
#include "../TestComponents.hpp"
#include "../Support/ArchiveRecord.hpp"
#include "../Support/DiagnosticsTestGuards.hpp"

// Registry::Load treats archive bytes as untrusted: what it may build from one archive is
// capped by Registry::Config::loadLimits, and an archive that needs more is refused with
// SerializationError::LimitExceeded before the memory is allocated.
namespace
{
    using Astra::SerializationError;
    using LoadResult = Astra::Result<std::unique_ptr<Astra::Registry>, SerializationError>;

    std::shared_ptr<Astra::ComponentRegistry> TestComponents()
    {
        auto cr = std::make_shared<Astra::ComponentRegistry>();
        cr->RegisterComponents<Astra::Test::Position, Astra::Test::Velocity, Astra::Test::Name>();
        return cr;
    }

    Astra::Registry::Config WithLimits(uint64_t maxBytes, uint64_t maxArchetypes)
    {
        Astra::Registry::Config config;
        config.loadLimits.maxBytes = maxBytes;
        config.loadLimits.maxArchetypes = maxArchetypes;
        return config;
    }

    LoadResult LoadWith(const std::vector<std::byte>& archive, const Astra::Registry::Config& config)
    {
        return Astra::Registry::Load(std::span<const std::byte>(archive), TestComponents(), config);
    }

    void ExpectLimitExceeded(const LoadResult& r)
    {
        ASSERT_TRUE(r.IsErr()) << "Load accepted an archive past its limit";
        EXPECT_EQ(*r.GetError(), SerializationError::LimitExceeded);
    }

    // A world of four archetypes (root, Position, Position+Velocity, Position+Velocity+Name)
    // with values in each, including heap-backed strings.
    std::unique_ptr<Astra::Registry> SmallWorld(int entities = 200)
    {
        auto reg = std::make_unique<Astra::Registry>(TestComponents());
        for (int i = 0; i < entities; ++i)
        {
            if (i % 3 == 0)
                (void)reg->CreateEntity();
            else if (i % 3 == 1)
                (void)reg->CreateEntityWith(Astra::Test::Position{float(i), 1, 2});
            else
            {
                Astra::Entity e = reg->CreateEntityWith(Astra::Test::Position{float(i), 1, 2}, Astra::Test::Velocity{1, 2, 3});
                reg->AddComponent<Astra::Test::Name>(e, Astra::Test::Name{"a name long enough to leave SSO #" + std::to_string(i)});
            }
        }
        return reg;
    }

    std::vector<std::byte> SaveOf(const Astra::Registry& reg, Astra::CompressionMode mode)
    {
        Astra::Registry::SaveConfig sc;
        sc.compressionMode = mode;
        sc.compressionThreshold = 0;
        auto saved = reg.Save(sc);
        EXPECT_TRUE(saved.IsOk());
        return saved.IsOk() ? *saved.GetValue() : std::vector<std::byte>{};
    }

    // The smallest maxBytes `archive` loads under: loads are deterministic, so bisect.
    uint64_t SmallestByteLimitThatLoads(const std::vector<std::byte>& archive)
    {
        uint64_t lo = 0, hi = uint64_t{1} << 30;   // lo refuses, hi loads
        EXPECT_TRUE(LoadWith(archive, WithLimits(hi, 1u << 20)).IsOk());
        while (hi - lo > 1)
        {
            const uint64_t mid = lo + (hi - lo) / 2;
            if (LoadWith(archive, WithLimits(mid, 1u << 20)).IsOk())
                hi = mid;
            else
                lo = mid;
        }
        return hi;
    }

    // An empty registry's archive whose archetype block holds `records` zero-component
    // records of no chunks: 36 bytes each on disk, every one a duplicate of the root
    // that the load merges into it.
    std::vector<std::byte> EmptyRecordFlood(uint32_t records)
    {
        Astra::Registry reg{TestComponents()};
        return Astra::TestSupport::RewriteArchive(reg, [&](Astra::BinaryWriter& w)
        {
            w(records);
            w(uint32_t{0});                 // entity map rows
            for (uint32_t i = 0; i < records; ++i)
            {
                w(i);                       // record index
                w(uint64_t{0});             // entityCount
                w(uint64_t{1});             // entitiesPerChunk
                w(uint32_t{0});             // chunkCount
                w(uint32_t{0});             // descriptorCount
                w(uint64_t{0});             // trailing entity count
            }
        });
    }

    // An archive of `alive` live entities whose ids are one default entity-table segment
    // apart, so each restores its own segment of records, all in the root archetype. The
    // shape of a world that created many entities and destroyed most of them.
    std::vector<std::byte> SpreadIdWorld(uint32_t alive)
    {
        using IDType = Astra::EntityManager::IDType;
        using VersionType = Astra::Entity::VersionType;
        constexpr IDType kPerSegment = Astra::EntityTable::Config::DEFAULT_ENTITIES_PER_SEGMENT;

        Astra::Registry reg{TestComponents()};
        Astra::ArchetypeChunkPool pool;
        Astra::Archetype root{Astra::ComponentMask{}};
        root.SetComponentPool(&pool);
        root.Initialize({});
        std::vector<Astra::TestSupport::EntityMapRow> rows;
        for (uint32_t i = 0; i < alive; ++i)
        {
            const Astra::Entity e(static_cast<IDType>(i * kPerSegment), VersionType{1});
            const Astra::EntityLocation loc = root.AddEntity(e);
            EXPECT_TRUE(loc.IsValid());
            rows.push_back({e, 0, loc.chunkIndex, loc.entityIndex});
        }
        Astra::Archetype* records[] = {&root};

        std::vector<std::byte> buf;
        Astra::BinaryWriter w(buf);
        Astra::BinaryHeader header;
        header.entityCount = alive;
        header.archetypeCount = 1;
        w.WriteHeader(header);
        const Astra::EntityTable::Config table;
        w(table.entitiesPerSegment)(table.entitiesPerSegmentShift)(table.entitiesPerSegmentMask);
        w(table.releaseThreshold);
        w(uint8_t{0});                                          // autoRelease
        w(static_cast<uint64_t>(table.maxEmptySegments));
        w(static_cast<IDType>(alive == 0 ? 0 : (alive - 1) * kPerSegment + 1));   // next fresh id
        w(uint32_t{0});                                         // recycled entries
        w(alive);
        for (const auto& row : rows)
            w(row.entity.GetID())(row.entity.GetVersion());
        Astra::TestSupport::WriteManagerBlock(w, records, rows);
        reg.GetComponentStorage()->Serialize(w);
        reg.GetRelationshipGraph().Serialize(w);
        w(uint32_t{0});                                         // resources
        w.FinalizeHeader();
        return buf;
    }
}

namespace
{
    void CaptureErrors(const Astra::LogRecord& r, void* user) noexcept
    {
        if (r.level == Astra::LogLevel::Error)
            static_cast<std::vector<std::string>*>(user)->emplace_back(r.message);
    }

    // The value a refusal log tells the caller to set `field` to; 0 if it names another field.
    uint64_t RaiseTo(const std::string& message, const std::string& field)
    {
        const std::string key = "set " + field + " to at least ";
        const size_t at = message.find(key);
        return at == std::string::npos ? 0 : std::stoull(message.substr(at + key.size()));
    }

    // The error lines one load logs, and its result.
    std::vector<std::string> ErrorsOf(const std::vector<std::byte>& archive, const Astra::Registry::Config& config)
    {
        std::vector<std::string> errors;
        Astra::Testing::ScopedLogSink sink(&CaptureErrors, &errors);
        ExpectLimitExceeded(LoadWith(archive, config));
        return errors;
    }
}

// A refused load logs one line naming the field to raise and the least value that gets the
// load past the charge it stopped at. Where that charge is the archive's whole need (the
// archetype count it declares, or the last byte charge at the exact byte need), raising the
// field to that value loads it.
TEST(LoadLimits, RefusalLogNamesTheFieldToRaiseAndTheLeastValue)
{
#if MOSAIC_ACTIVE_LEVEL > MOSAIC_LEVEL_ERROR
    GTEST_SKIP() << "error logs are compiled out of this build";
#endif
    const uint64_t defaultBytes = Astra::LoadLimits{}.maxBytes;

    const uint32_t records = static_cast<uint32_t>(Astra::LoadLimits{}.maxArchetypes) + 1;
    const auto flood = EmptyRecordFlood(records);
    auto errors = ErrorsOf(flood, Astra::Registry::Config{});
    ASSERT_EQ(errors.size(), 1u);
    EXPECT_EQ(RaiseTo(errors[0], "Config::loadLimits.maxArchetypes"), records) << errors[0];
    EXPECT_EQ(errors[0].find("maxBytes"), std::string::npos) << errors[0];
    EXPECT_TRUE(LoadWith(flood, WithLimits(defaultBytes, records)).IsOk());

    const auto archive = SaveOf(*SmallWorld(), Astra::CompressionMode::None);
    const uint64_t need = SmallestByteLimitThatLoads(archive);
    errors = ErrorsOf(archive, WithLimits(need - 1, 16));
    ASSERT_EQ(errors.size(), 1u);
    EXPECT_EQ(RaiseTo(errors[0], "Config::loadLimits.maxBytes"), need) << errors[0];
    EXPECT_EQ(errors[0].find("maxArchetypes"), std::string::npos) << errors[0];

    // Stopped early, the value is a lower bound: past the cap, at most the full need.
    errors = ErrorsOf(archive, WithLimits(need / 2, 16));
    ASSERT_EQ(errors.size(), 1u);
    const uint64_t atLeast = RaiseTo(errors[0], "Config::loadLimits.maxBytes");
    EXPECT_GT(atLeast, need / 2) << errors[0];
    EXPECT_LE(atLeast, need) << errors[0];
}

TEST(LoadLimits, DefaultsAreDocumentedValues)
{
    const Astra::LoadLimits limits;
    EXPECT_EQ(limits.maxArchetypes, 16384u);
    EXPECT_EQ(limits.maxBytes, uint64_t{1} << 30);
    const Astra::Registry::Config config;
    EXPECT_EQ(config.loadLimits.maxArchetypes, limits.maxArchetypes);
    EXPECT_EQ(config.loadLimits.maxBytes, limits.maxBytes);
}

// The amplification case, scaled down: archetype records of 36 bytes each, every one of
// which costs the loader an Archetype object of several kilobytes. One record past the
// default cap is refused before any is built; with the cap raised the same archive is a
// valid one (its records merge into the root) and loads.
TEST(LoadLimits, EmptyArchetypeRecordFloodIsRefusedUnderTheDefaultLimit)
{
    const uint32_t records = static_cast<uint32_t>(Astra::LoadLimits{}.maxArchetypes) + 1;
    const auto archive = EmptyRecordFlood(records);
    EXPECT_LT(archive.size(), size_t{1} << 20);

    ExpectLimitExceeded(Astra::Registry::Load(std::span<const std::byte>(archive), TestComponents()));
    ExpectLimitExceeded(LoadWith(archive, Astra::Registry::Config{}));

    auto raised = LoadWith(archive, WithLimits(Astra::LoadLimits{}.maxBytes, records));
    ASSERT_TRUE(raised.IsOk()) << "error " << static_cast<int>(*raised.GetError());
    EXPECT_EQ((*raised.GetValue())->GetArchetypeManager()->GetArchetypeCount(), 1u);
}

TEST(LoadLimits, ArchetypeCountAtTheLimitIsAcceptedAndOnePastIsRefused)
{
    auto world = SmallWorld();
    const auto archetypes = world->GetArchetypeManager()->GetArchetypeCount();
    ASSERT_EQ(archetypes, 4u);   // root, Position, Position+Velocity, and that plus Name
    for (auto mode : {Astra::CompressionMode::None, Astra::CompressionMode::LZ4})
    {
        const auto archive = SaveOf(*world, mode);
        auto atLimit = LoadWith(archive, WithLimits(Astra::LoadLimits{}.maxBytes, archetypes));
        ASSERT_TRUE(atLimit.IsOk()) << "error " << static_cast<int>(*atLimit.GetError());
        EXPECT_EQ((*atLimit.GetValue())->Size(), world->Size());
        ExpectLimitExceeded(LoadWith(archive, WithLimits(Astra::LoadLimits{}.maxBytes, archetypes - 1)));
    }
}

// The byte cap is exact: the smallest limit an archive loads under loads it, one byte
// less refuses it with LimitExceeded, and a raised limit loads it too.
TEST(LoadLimits, ByteLimitAtTheLimitIsAcceptedAndOneLessIsRefused)
{
    auto world = SmallWorld();
    for (auto mode : {Astra::CompressionMode::None, Astra::CompressionMode::LZ4})
    {
        const auto archive = SaveOf(*world, mode);
        const uint64_t need = SmallestByteLimitThatLoads(archive);
        // The archive holds strings, chunks and records: the load must charge for them.
        EXPECT_GT(need, archive.size());
        auto atLimit = LoadWith(archive, WithLimits(need, 16));
        ASSERT_TRUE(atLimit.IsOk()) << "error " << static_cast<int>(*atLimit.GetError());
        EXPECT_EQ((*atLimit.GetValue())->ValidateStorageInvariants(), "");
        ExpectLimitExceeded(LoadWith(archive, WithLimits(need - 1, 16)));
        EXPECT_TRUE(LoadWith(archive, WithLimits(need * 4, 16)).IsOk());
    }
}

// Live entity ids one segment apart make each 8-byte alive entry restore a segment of
// records (DEFAULT_ENTITIES_PER_SEGMENT * 32 bytes, 2 MB by default). The byte cap
// covers those segments: a cap below what they need refuses the archive; a cap that
// covers them loads it, every entity in place.
TEST(LoadLimits, SpreadEntityIdsChargeTheirRecordSegments)
{
    constexpr uint32_t kAlive = 24;
    const auto archive = SpreadIdWorld(kAlive);
    const uint64_t segmentBytes = uint64_t{Astra::EntityTable::Config::DEFAULT_ENTITIES_PER_SEGMENT} * sizeof(Astra::EntityRecord);

    ExpectLimitExceeded(LoadWith(archive, WithLimits(segmentBytes * kAlive / 2, 16)));

    auto raised = LoadWith(archive, WithLimits(segmentBytes * (kAlive + 8), 16));
    ASSERT_TRUE(raised.IsOk()) << "error " << static_cast<int>(*raised.GetError());
    Astra::Registry& out = **raised.GetValue();
    EXPECT_EQ(out.Size(), kAlive);
    EXPECT_EQ(out.ValidateStorageInvariants(), "");
}

// Every archive the ordinary save path writes loads under the default limits.
TEST(LoadLimits, OrdinaryArchivesLoadUnderTheDefaults)
{
    auto world = SmallWorld(5000);
    Astra::Entity parent = world->CreateEntity();
    Astra::Entity child = world->CreateEntity();
    world->SetParent(child, parent);
    for (auto mode : {Astra::CompressionMode::None, Astra::CompressionMode::LZ4})
    {
        const auto archive = SaveOf(*world, mode);
        auto r = Astra::Registry::Load(std::span<const std::byte>(archive), TestComponents());
        ASSERT_TRUE(r.IsOk()) << "error " << static_cast<int>(*r.GetError());
        EXPECT_EQ((*r.GetValue())->Size(), world->Size());
        EXPECT_EQ((*r.GetValue())->GetParent(child), parent);
    }
}

// A value read into a string or container is charged before it is allocated.
TEST(LoadLimits, ReaderChargesStringsBeforeAllocatingThem)
{
    std::vector<std::byte> buf;
    {
        Astra::BinaryWriter w(buf);
        w(std::string(4096, 'x'));
    }
    Astra::LoadBudget tight(Astra::LoadLimits{.maxArchetypes = 16, .maxBytes = 1u << 20});
    {
        Astra::LoadBudget small(Astra::LoadLimits{.maxArchetypes = 16, .maxBytes = 1000});
        Astra::BinaryReader reader(buf);
        reader.SetLoadBudget(&small);
        std::string s;
        reader(s);
        EXPECT_EQ(reader.GetError(), SerializationError::LimitExceeded);
        EXPECT_TRUE(s.empty());
        EXPECT_TRUE(small.Exceeded());
    }
    Astra::BinaryReader reader(buf);
    reader.SetLoadBudget(&tight);
    std::string s;
    reader(s);
    EXPECT_FALSE(reader.HasError());
    EXPECT_EQ(s.size(), 4096u);
}

TEST(LoadLimits, BudgetRefusesPastACapAndEveryChargeAfter)
{
    Astra::LoadBudget budget(Astra::LoadLimits{.maxArchetypes = 2, .maxBytes = 100});
    EXPECT_TRUE(budget.ChargeBytes(60));
    EXPECT_TRUE(budget.ChargeBytes(40));      // exactly at the cap
    budget.ReleaseBytes(30);
    EXPECT_TRUE(budget.ChargeBytes(30));
    EXPECT_FALSE(budget.ChargeBytes(1));
    EXPECT_EQ(budget.ExceededCap(), Astra::LoadBudget::Cap::Bytes);
    EXPECT_EQ(budget.NeededAtLeast(), 101u);
    budget.ReleaseBytes(100);
    EXPECT_EQ(budget.NeededAtLeast(), 101u);   // fixed when refused, not lowered by unwinding
    EXPECT_FALSE(budget.ChargeBytes(1));       // a refused budget stays refused

    Astra::LoadBudget archetypes(Astra::LoadLimits{.maxArchetypes = 2, .maxBytes = UINT64_MAX});
    EXPECT_TRUE(archetypes.ChargeArchetypes(2, 10));
    EXPECT_FALSE(archetypes.ChargeArchetypes(1, 0));
    EXPECT_EQ(archetypes.ExceededCap(), Astra::LoadBudget::Cap::Archetypes);
    EXPECT_EQ(archetypes.NeededAtLeast(), 3u);

    Astra::LoadBudget overflow(Astra::LoadLimits{.maxArchetypes = UINT64_MAX, .maxBytes = UINT64_MAX - 1});
    EXPECT_FALSE(overflow.ChargeArchetypes(UINT64_MAX / 2, 4));   // product saturates, then refuses
    EXPECT_EQ(Astra::LoadChargeOf(UINT64_MAX / 2, 4), UINT64_MAX);
}
