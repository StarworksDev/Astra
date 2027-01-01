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
#include <vector>
#include "../TestComponents.hpp"
#include "../Support/ArchiveRecord.hpp"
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
