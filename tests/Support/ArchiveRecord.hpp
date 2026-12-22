#pragma once

// Hand-built archive records. Tests that write an archetype record byte by byte
// call these instead of spelling out the mask field, so the record they build
// matches what Archetype::Serialize writes for the archive's version.

#include <cstddef>
#include <cstdint>
#include <Astra/Archetype/Archetype.hpp>
#include <Astra/Component/Component.hpp>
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
}
