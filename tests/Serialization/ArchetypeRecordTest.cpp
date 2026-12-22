// The archive's archetype record. From kArchetypeCountRecordVersion on it holds no
// mask words: their number depended on the saving build's component ceiling, and
// the mask is rebuilt on load from the resolved descriptors anyway. Records older
// than that (read in AstraTestLegacy) keep kLegacyArchiveMaskWords words.

#include <gtest/gtest.h>
#include <Astra/Astra.hpp>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "../TestComponents.hpp"
#include "../Support/ArchiveRecord.hpp"
#include "../Support/DiagnosticsTestGuards.hpp"
#include "../Support/RawDescriptors.hpp"

using Astra::Test::EnTag;
using Astra::Test::PosS;
using Astra::Test::Position;
using Astra::Test::Velocity;

namespace
{
    uint64_t ReadU64(const std::vector<std::byte>& buf, std::size_t offset)
    {
        uint64_t v = 0;
        std::memcpy(&v, buf.data() + offset, sizeof(v));
        return v;
    }

    // One root-archetype record of the smallest legal size: no chunks, no
    // descriptors. Field order follows ArchetypeManager::Serialize and
    // Archetype::Serialize for the writer's (current) version.
    void WriteEmptyRootRecord(Astra::BinaryWriter& writer)
    {
        writer(static_cast<uint32_t>(0));               // archetype index
        Astra::TestSupport::WriteArchetypeMaskField(writer, Astra::ComponentMask{});
        writer(static_cast<uint64_t>(0));               // archetype entityCount
        writer(static_cast<uint64_t>(1));               // max chunk entity count
        writer(static_cast<uint32_t>(0));               // chunkCount
        writer(static_cast<uint32_t>(0));               // descriptorCount
        writer(static_cast<uint64_t>(0));               // trailing per-archetype entity count
    }

    std::vector<std::byte> ManagerStream(uint32_t archetypeCount)
    {
        std::vector<std::byte> buf;
        {
            Astra::BinaryWriter writer(buf);
            writer(archetypeCount);
            writer(static_cast<uint32_t>(0));           // entity map count
            WriteEmptyRootRecord(writer);
            EXPECT_FALSE(writer.HasError());
        }
        return buf;
    }
}

TEST(ArchetypeRecord, VersionConstants)
{
    // The archetype record changed inside v7 (no format bump): every v7 archive this
    // build writes or reads holds no mask words.
    EXPECT_EQ(Astra::kArchetypeCountRecordVersion, Astra::BINARY_FORMAT_VERSION);
    EXPECT_EQ(Astra::BINARY_FORMAT_VERSION, 7u);
}

TEST(ArchetypeRecord, NoMaskField)
{
    Astra::Registry reg;
    (void)reg.CreateEntity<Position, Velocity>();
    Astra::Archetype* arch = reg.GetArchetypeManager()->FindArchetype<Position, Velocity>();
    ASSERT_NE(arch, nullptr);

    std::vector<std::byte> buf;
    {
        Astra::BinaryWriter writer(buf);   // headerless: the current version
        arch->Serialize(writer);
        ASSERT_FALSE(writer.HasError());
    }

    // The record starts with the entity count, then the max chunk entity count. A
    // mask word for two components could never read as 1 here.
    ASSERT_GE(buf.size(), 2 * sizeof(uint64_t));
    EXPECT_EQ(ReadU64(buf, 0), 1u);
    EXPECT_EQ(ReadU64(buf, sizeof(uint64_t)), 1u);

    // And the record reads back.
    std::vector<Astra::ComponentDescriptor> descriptors;
    reg.GetComponentRegistry()->GetAllDescriptors(descriptors);
    Astra::ArchetypeChunkPool pool;
    Astra::BinaryReader reader{std::span<const std::byte>(buf)};
    auto loaded = Astra::Archetype::Deserialize(reader, descriptors, &pool);
    ASSERT_TRUE(loaded.IsOk()) << "error " << static_cast<int>(*loaded.GetError());
    EXPECT_EQ((*loaded.GetValue())->GetEntityCount(), 1u);
    EXPECT_TRUE((*loaded.GetValue())->GetMask() == arch->GetMask());
}

TEST(ArchetypeRecord, ArchetypeCountBoundedByRemainingBytes)
{
    // A record of the smallest legal size passes the per-archetype bound...
    {
        auto cr = std::make_shared<Astra::ComponentRegistry>();
        const auto buf = ManagerStream(1);
        Astra::EntityTable table;
        Astra::ArchetypeManager manager(cr, Astra::ArchetypeChunkPool::Config{}, &table);
        Astra::BinaryReader reader{std::span<const std::byte>(buf)};
        EXPECT_TRUE(manager.Deserialize(reader)) << "the minimum record size must not exceed a real minimal record";
    }
    // ...one more archetype than the bytes can hold is refused by it...
    {
        auto cr = std::make_shared<Astra::ComponentRegistry>();
        const auto buf = ManagerStream(2);
        Astra::EntityTable table;
        Astra::ArchetypeManager manager(cr, Astra::ArchetypeChunkPool::Config{}, &table);
        Astra::BinaryReader reader{std::span<const std::byte>(buf)};
        EXPECT_FALSE(manager.Deserialize(reader));
    }
    // ...and so is a huge count, before anything is reserved for it.
    {
        auto cr = std::make_shared<Astra::ComponentRegistry>();
        const auto buf = ManagerStream(1'000'000);
        Astra::EntityTable table;
        Astra::ArchetypeManager manager(cr, Astra::ArchetypeChunkPool::Config{}, &table);
        Astra::BinaryReader reader{std::span<const std::byte>(buf)};
        EXPECT_FALSE(manager.Deserialize(reader));
        EXPECT_EQ(manager.GetArchetypeCount(), 1u);   // only the constructor's root
    }
}

TEST(ArchetypeRecord, DuplicateDescriptorIsRefused)
{
    // A record that names one component twice would build an archetype with two
    // columns for one id. Older records were cross-checked against their mask words;
    // this record has none, so the reader refuses the duplicate itself.
    auto cr = std::make_shared<Astra::ComponentRegistry>();
    cr->RegisterComponents<Position>();
    const Astra::ComponentDescriptor* posDesc = cr->GetComponentDescriptor(Astra::TypeID<Position>::Value());
    ASSERT_NE(posDesc, nullptr);
    std::vector<Astra::ComponentDescriptor> descriptors;
    cr->GetAllDescriptors(descriptors);

    auto build = [&](uint32_t copies)
    {
        std::vector<std::byte> buf;
        Astra::BinaryWriter writer(buf);
        writer(static_cast<uint64_t>(0));               // archetype entityCount
        writer(static_cast<uint64_t>(1));               // max chunk entity count
        writer(static_cast<uint32_t>(0));               // chunkCount
        writer(copies);                                 // descriptorCount
        for (uint32_t i = 0; i < copies; ++i)
        {
            writer(posDesc->hash);
            writer(static_cast<uint64_t>(posDesc->size));
            writer(static_cast<uint64_t>(posDesc->alignment));
            writer(posDesc->version);
            writer(static_cast<uint8_t>(0));            // has-disabled-section flag
        }
        EXPECT_FALSE(writer.HasError());
        return buf;
    };

    Astra::ArchetypeChunkPool pool;
    {
        const auto buf = build(1);
        Astra::BinaryReader reader{std::span<const std::byte>(buf)};
        auto ok = Astra::Archetype::Deserialize(reader, descriptors, &pool);
        ASSERT_TRUE(ok.IsOk()) << "the single-descriptor control must load";
    }
    {
        const auto buf = build(2);
        Astra::BinaryReader reader{std::span<const std::byte>(buf)};
        auto dup = Astra::Archetype::Deserialize(reader, descriptors, &pool);
        ASSERT_TRUE(dup.IsErr());
        EXPECT_EQ(*dup.GetError(), Astra::SerializationError::CorruptedData);
    }
}

TEST(ArchetypeRecord, RoundTripAllStorages)
{
    auto makeCreg = []
    {
        auto creg = std::make_shared<Astra::ComponentRegistry>();
        creg->RegisterComponents<Position, PosS, EnTag, Velocity>();
        return creg;
    };
    auto makeConfig = []
    {
        Astra::Registry::Config cfg;
        cfg.AddUniversal<Velocity>();
        return cfg;
    };

    constexpr int kCount = 6;
    constexpr int kDisabled = 3;
    Astra::Registry reg(makeCreg(), makeConfig());
    std::array<Astra::Entity, kCount> e{};
    for (int i = 0; i < kCount; ++i)
    {
        e[i] = reg.CreateEntity<Position>();
        *reg.GetComponent<Position>(e[i]) = Position{static_cast<float>(i), 0.5f, 2.0f};
        reg.AddComponent<EnTag>(e[i], EnTag{});
        if (i % 2 == 0)
            reg.AddComponent<PosS>(e[i], PosS{static_cast<float>(i), 1.0f, 2.0f});
        reg.GetComponent<Velocity>(e[i])->dx = static_cast<float>(10 * i);
    }
    reg.SetEnabled<EnTag>(e[kDisabled], false);

    for (const auto mode : {Astra::CompressionMode::None, Astra::CompressionMode::LZ4})
    {
        Astra::Registry::SaveConfig sc;
        sc.compressionMode = mode;
        auto saved = reg.Save(sc);
        ASSERT_TRUE(saved.IsOk()) << "mode " << static_cast<int>(mode);
        const std::vector<std::byte>& bytes = *saved.GetValue();

        auto loaded = Astra::Registry::Load(std::span<const std::byte>(bytes), makeCreg(), makeConfig());
        ASSERT_TRUE(loaded.IsOk()) << "mode " << static_cast<int>(mode) << " error " << static_cast<int>(*loaded.GetError());
        Astra::Registry& out = **loaded.GetValue();

        ASSERT_EQ(out.Size(), static_cast<size_t>(kCount));
        for (int i = 0; i < kCount; ++i)
        {
            ASSERT_TRUE(out.IsValid(e[i])) << i;
            ASSERT_NE(out.GetComponent<Position>(e[i]), nullptr) << i;
            EXPECT_EQ(out.GetComponent<Position>(e[i])->x, static_cast<float>(i)) << i;
            EXPECT_EQ(out.HasComponent<PosS>(e[i]), i % 2 == 0) << i;
            if (i % 2 == 0)
            {
                ASSERT_NE(out.GetComponent<PosS>(e[i]), nullptr) << i;
                EXPECT_EQ(out.GetComponent<PosS>(e[i])->x, static_cast<float>(i)) << i;
            }
            ASSERT_NE(out.GetComponent<Velocity>(e[i]), nullptr) << i;
            EXPECT_EQ(out.GetComponent<Velocity>(e[i])->dx, static_cast<float>(10 * i)) << i;
            EXPECT_TRUE(out.HasComponent<EnTag>(e[i])) << i;
            EXPECT_EQ(out.IsEnabled<EnTag>(e[i]), i != kDisabled) << i;
        }
        EXPECT_EQ(out.ValidateStorageInvariants(), "");
    }
}

TEST(ArchetypeRecord, LegacyStampRefusesIdPastLegacyWords)
{
    // The first id a legacy record's mask words cannot hold.
    const auto id = static_cast<Astra::ComponentID>(64 * Astra::kLegacyArchiveMaskWords);
    Astra::ComponentMask mask;
    mask.Set(id);
    EXPECT_FALSE(Astra::Detail::MaskFitsLegacyWords(mask));

    Astra::ArchetypeChunkPool pool;
    Astra::Archetype arch(mask);
    arch.SetComponentPool(&pool);
    arch.Initialize({Astra::TestSupport::RawDescriptor(id)});
    ASSERT_TRUE(arch.IsInitialized());

    // A writer stamped below kArchetypeCountRecordVersion refuses the record rather
    // than drop the id from its mask words.
    {
        std::vector<std::byte> buf;
        Astra::BinaryWriter writer(buf);
        Astra::BinaryHeader header;
        header.version = static_cast<uint16_t>(Astra::kArchetypeCountRecordVersion - 1);
        writer.WriteHeader(header);
        arch.Serialize(writer);
        EXPECT_TRUE(writer.HasError());
        EXPECT_EQ(writer.GetError(), Astra::SerializationError::SizeMismatch);
    }
    // The current record has no mask words and writes it.
    {
        std::vector<std::byte> buf;
        Astra::BinaryWriter writer(buf);
        arch.Serialize(writer);
        EXPECT_FALSE(writer.HasError());
    }
}

// The repeated-descriptor refusal covers every column kind, not only a Table one: a
// column this registry diverts out of tables (Sparse or Universal here, Table in the
// archive) and an enableable tag, whose only on-disk column is its disabled bits.
TEST(ArchetypeRecord, DuplicateDescriptorIsRefusedForEveryColumnKind)
{
    auto cr = std::make_shared<Astra::ComponentRegistry>();
    cr->RegisterComponents<Position, PosS, EnTag, Velocity>();
    std::vector<Astra::ComponentDescriptor> descriptors;
    cr->GetAllDescriptors(descriptors);

    // A record naming `desc` `copies` times, with no chunks.
    auto build = [](const Astra::ComponentDescriptor& desc, uint8_t hasDisabledSection, uint32_t copies)
    {
        std::vector<std::byte> buf;
        Astra::BinaryWriter writer(buf);
        writer(static_cast<uint64_t>(0));               // archetype entityCount
        writer(static_cast<uint64_t>(1));               // max chunk entity count
        writer(static_cast<uint32_t>(0));               // chunkCount
        writer(copies);                                 // descriptorCount
        for (uint32_t i = 0; i < copies; ++i)
        {
            writer(desc.hash);
            writer(static_cast<uint64_t>(desc.size));
            writer(static_cast<uint64_t>(desc.alignment));
            writer(desc.version);
            writer(hasDisabledSection);
        }
        EXPECT_FALSE(writer.HasError());
        return buf;
    };

    // Registry::Load's hooks report a diverted column the same way: IsDiverted(id).
    struct Diverted { Astra::ComponentID id; };
    auto isDiverted = [](void* ctx, Astra::ComponentID id) { return static_cast<Diverted*>(ctx)->id == id; };

    struct Case { const char* name; Astra::ComponentID id; uint8_t hasDisabledSection; bool diverted; };
    const Case cases[] = {
        {"Sparse PosS, diverted", Astra::TypeID<PosS>::Value(), 0, true},
        {"Universal Velocity, diverted", Astra::TypeID<Velocity>::Value(), 0, true},
        {"enableable tag EnTag", Astra::TypeID<EnTag>::Value(), 1, false},
    };
    Astra::ArchetypeChunkPool pool;
    for (const Case& c : cases)
    {
        const Astra::ComponentDescriptor* desc = cr->GetComponentDescriptor(c.id);
        ASSERT_NE(desc, nullptr) << c.name;
        Diverted diverted{c.diverted ? c.id : Astra::ComponentID(Astra::MAX_COMPONENTS)};
        Astra::StorageLoadHooks hooks;
        hooks.ctx = &diverted;
        hooks.isDiverted = isDiverted;
        {
            const auto buf = build(*desc, c.hasDisabledSection, 1);
            Astra::BinaryReader reader{std::span<const std::byte>(buf)};
            auto ok = Astra::Archetype::Deserialize(reader, descriptors, &pool, nullptr, &hooks);
            ASSERT_TRUE(ok.IsOk()) << c.name << ": the single-descriptor control must load (error "
                                   << static_cast<int>(*ok.GetError()) << ")";
        }
        {
            const auto buf = build(*desc, c.hasDisabledSection, 2);
            Astra::BinaryReader reader{std::span<const std::byte>(buf)};
            auto dup = Astra::Archetype::Deserialize(reader, descriptors, &pool, nullptr, &hooks);
            ASSERT_TRUE(dup.IsErr()) << c.name;
            EXPECT_EQ(*dup.GetError(), Astra::SerializationError::CorruptedData) << c.name;
        }
    }
}

// A v7 archive from before the record dropped its mask words: every record starts
// with this build's ComponentMask::WORD_COUNT words. It is refused, not misread.
TEST(ArchetypeRecord, OldLayoutV7ArchiveIsRefused)
{
    auto makeCreg = []
    {
        auto creg = std::make_shared<Astra::ComponentRegistry>();
        creg->RegisterComponents<Position, Velocity>();
        return creg;
    };
    Astra::Registry reg(makeCreg());
    for (int i = 0; i < 3; ++i)
        (void)reg.CreateEntityWith(Position{static_cast<float>(i), 0, 0}, Velocity{1, 2, 3});
    (void)reg.CreateEntityWith(Position{9, 9, 9});
    (void)reg.CreateEntity();

    const auto records = Astra::TestSupport::ArchetypeRecords(reg);
    const auto rows = Astra::TestSupport::EntityMapRows(reg);
    auto writeBlock = [&](Astra::BinaryWriter& w, bool withMaskWords)
    {
        w(static_cast<uint32_t>(records.size()));
        w(static_cast<uint32_t>(rows.size()));
        for (size_t i = 0; i < records.size(); ++i)
        {
            w(static_cast<uint32_t>(i));
            if (withMaskWords)
                for (size_t word = 0; word < Astra::ComponentMask::WORD_COUNT; ++word)
                    w(records[i]->GetMask().Data()[word]);
            records[i]->Serialize(w);
            w(static_cast<uint64_t>(records[i]->GetEntityCount()));
        }
        for (const auto& row : rows)
        {
            w(row.entity);
            w(row.archetype);
            w(row.chunk);
            w(row.index);
        }
    };

    {   // control: the same block without the words is the current layout and loads
        const auto current = Astra::TestSupport::RewriteArchive(reg, [&](Astra::BinaryWriter& w) { writeBlock(w, false); });
        auto r = Astra::Registry::Load(std::span<const std::byte>(current), makeCreg());
        ASSERT_TRUE(r.IsOk()) << "error " << static_cast<int>(*r.GetError());
    }
    const auto old = Astra::TestSupport::RewriteArchive(reg, [&](Astra::BinaryWriter& w) { writeBlock(w, true); });
    auto r = Astra::Registry::Load(std::span<const std::byte>(old), makeCreg());
    ASSERT_TRUE(r.IsErr()) << "an archive with mask words in its v7 records loaded";
    EXPECT_NE(*r.GetError(), Astra::SerializationError::ChecksumMismatch) << "the checksum is valid; the record must be refused";
}

// A current record that does not parse is refused with an error log that names the
// archive's format version (and nothing read from the file), whether the
// archetype-count bound or the record parse refuses it.
namespace
{
    void CountRecordLogs(const Astra::LogRecord& r, void* user) noexcept
    {
        if (r.level == Astra::LogLevel::Error && r.message.find("archetype record") != std::string_view::npos &&
            r.message.find("format-v" + std::to_string(Astra::BINARY_FORMAT_VERSION)) != std::string_view::npos)
            ++*static_cast<int*>(user);
    }

    struct RecordLoad { bool loaded; int logs; };

    RecordLoad DeserializeManagerStream(const std::vector<std::byte>& buf)
    {
        RecordLoad out{false, 0};
        Astra::Testing::ScopedLogSink sink(&CountRecordLogs, &out.logs);
        auto cr = std::make_shared<Astra::ComponentRegistry>();
        Astra::EntityTable table;
        Astra::ArchetypeManager manager(cr, Astra::ArchetypeChunkPool::Config{}, &table);
        Astra::BinaryReader reader{std::span<const std::byte>(buf)};
        out.loaded = manager.Deserialize(reader);
        return out;
    }
}

TEST(ArchetypeRecord, UnparsableRecordIsLogged)
{
#if MOSAIC_ACTIVE_LEVEL <= MOSAIC_LEVEL_ERROR
    constexpr int kLogged = 1;
#else
    constexpr int kLogged = 0;
#endif
    {
        const auto out = DeserializeManagerStream(ManagerStream(1));
        EXPECT_TRUE(out.loaded);
        EXPECT_EQ(out.logs, 0);
    }
    {   // one more archetype than the bytes hold: the count bound refuses
        const auto out = DeserializeManagerStream(ManagerStream(2));
        EXPECT_FALSE(out.loaded);
        EXPECT_EQ(out.logs, kLogged);
    }
    {   // the record claims more descriptors than the bytes hold: the record parse refuses
        auto buf = ManagerStream(1);
        constexpr size_t kDescriptorCount = 2 * sizeof(uint32_t) + sizeof(uint32_t) + 2 * sizeof(uint64_t) + sizeof(uint32_t);
        const uint32_t huge = 1'000'000;
        std::memcpy(buf.data() + kDescriptorCount, &huge, sizeof(huge));
        const auto out = DeserializeManagerStream(buf);
        EXPECT_FALSE(out.loaded);
        EXPECT_EQ(out.logs, kLogged);
    }
}
