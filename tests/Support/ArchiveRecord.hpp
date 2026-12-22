#pragma once

// Hand-built archive records. Tests that write an archetype record byte by byte
// call these instead of spelling out the mask field, so the record they build
// matches what Archetype::Serialize writes for the archive's version.

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>
#include <Astra/Archetype/Archetype.hpp>
#include <Astra/Component/Component.hpp>
#include <Astra/Registry/Registry.hpp>
#include <Astra/Serialization/BinaryArchive.hpp>
#include <Astra/Serialization/BinaryWriter.hpp>

namespace Astra::TestSupport
{
    // Writes the archetype record's mask field exactly as Archetype::Serialize does for
    // an archive of `version`: kLegacyArchiveMaskWords words below
    // kArchetypeCountRecordVersion, nothing from that version on. A test that inserts
    // header bytes by hand passes the stamped version here, because its writer still
    // reports the current version.
    inline void WriteArchetypeMaskField(Astra::BinaryWriter& w, const Astra::ComponentMask& mask, uint16_t version)
    {
        if (version >= Astra::kArchetypeCountRecordVersion)
            return;
        for (std::size_t i = 0; i < Astra::kLegacyArchiveMaskWords; ++i)
            w(Astra::Detail::LegacyMaskWord(mask, i));
    }

    // The same, for the version the writer itself carries (the header it stamped, or
    // the current version for a headerless stream).
    inline void WriteArchetypeMaskField(Astra::BinaryWriter& w, const Astra::ComponentMask& mask)
    {
        WriteArchetypeMaskField(w, mask, w.GetVersion());
    }

    // One row of the archetype-manager block's entity map.
    struct EntityMapRow
    {
        Astra::Entity entity;
        uint32_t archetype;
        uint32_t chunk;
        uint32_t index;
    };

    // The archetypes of `reg`, in the order ArchetypeManager::Serialize writes them.
    inline std::vector<Astra::Archetype*> ArchetypeRecords(Astra::Registry& reg)
    {
        std::vector<Astra::Archetype*> records;
        for (Astra::Archetype* a : reg.GetArchetypeManager()->GetArchetypes())
            records.push_back(a);
        return records;
    }

    // The entity map ArchetypeManager::Serialize writes for `reg`, row for row.
    inline std::vector<EntityMapRow> EntityMapRows(Astra::Registry& reg)
    {
        const std::vector<Astra::Archetype*> records = ArchetypeRecords(reg);
        std::vector<EntityMapRow> rows;
        reg.GetEntityManager().GetRecordTable().ForEachRecord(
            [&](Astra::EntityTable::IDType id, const Astra::EntityRecord& rec)
            {
                if (!rec.archetype)
                    return;
                uint32_t index = 0;
                while (index < records.size() && records[index] != rec.archetype)
                    ++index;
                rows.push_back({Astra::Entity(id, rec.version), index, rec.location.chunkIndex, rec.location.entityIndex});
            });
        return rows;
    }

    // An archetype-manager block in ArchetypeManager::Serialize's field order: the
    // counts, each record (its index, Archetype::Serialize, its entity count), then
    // `rows`. A test passes records and rows of its choosing to build a block the
    // saving code would never write.
    inline void WriteManagerBlock(Astra::BinaryWriter& w, std::span<Astra::Archetype* const> records,
                                  std::span<const EntityMapRow> rows)
    {
        w(static_cast<uint32_t>(records.size()));
        w(static_cast<uint32_t>(rows.size()));
        for (std::size_t i = 0; i < records.size(); ++i)
        {
            w(static_cast<uint32_t>(i));
            records[i]->Serialize(w);
            w(static_cast<uint64_t>(records[i]->GetEntityCount()));
        }
        for (const EntityMapRow& row : rows)
        {
            w(row.entity);
            w(row.archetype);
            w(row.chunk);
            w(row.index);
        }
    }

    // `reg`'s archive as Registry::Save writes it uncompressed, except that
    // `writeManager(writer)` writes the archetype-manager block. The writer computes
    // the checksum over what was written, so Load's checksum passes whatever the
    // block holds and a refusal comes from the reader's own checks. `reg` must hold
    // no resources (the resource block is written empty).
    template<typename WriteManager>
    std::vector<std::byte> RewriteArchive(Astra::Registry& reg, WriteManager&& writeManager)
    {
        std::vector<std::byte> buf;
        Astra::BinaryWriter w(buf);   // memory mode: compression None
        Astra::BinaryHeader header;
        header.entityCount = static_cast<uint32_t>(reg.Size());
        header.archetypeCount = static_cast<uint32_t>(reg.GetArchetypeManager()->GetArchetypeCount());
        w.WriteHeader(header);
        reg.GetEntityManager().Serialize(w);
        writeManager(w);
        reg.GetComponentStorage()->Serialize(w);
        reg.GetRelationshipGraph().Serialize(w);
        w(uint32_t{0});   // ResourceStorage::Serialize of an empty store
        w.FinalizeHeader();
        return buf;
    }
}
