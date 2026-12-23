#include <gtest/gtest.h>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <utility>
#include <vector>
#include "Astra/Entity/EntityManager.hpp"
#include "Astra/Registry/Registry.hpp"
#include "Astra/Registry/RelationshipGraph.hpp"
#include "Astra/Serialization/BinaryReader.hpp"
#include "Astra/Serialization/BinaryWriter.hpp"
#include "../TestComponents.hpp"

// Archive sections a valid save can never produce are refused: the loaded registry never
// hands out a live id twice, and the loader never repeats work or growth per entry.
namespace
{
    using Astra::SerializationError;
    using IDType = Astra::EntityManager::IDType;
    using VersionType = Astra::Entity::VersionType;
    using IdVersion = std::pair<IDType, VersionType>;

    struct EntityBlock
    {
        bool autoRelease = true;
        uint64_t maxEmptySegments = 2;
        IDType nextFreshId = 0;
        std::vector<IdVersion> recycled;
        std::vector<IdVersion> alive;
    };

    // The entity block in EntityManager::Serialize's field order.
    std::vector<std::byte> WriteEntityBlock(const EntityBlock& block)
    {
        std::vector<std::byte> buf;
        {
            Astra::BinaryWriter w(buf);
            const Astra::EntityTable::Config table;
            w(table.entitiesPerSegment)(table.entitiesPerSegmentShift)(table.entitiesPerSegmentMask);
            w(table.releaseThreshold);
            w(block.autoRelease);
            w(block.maxEmptySegments);
            w(block.nextFreshId);
            w(static_cast<uint32_t>(block.recycled.size()));
            for (const auto& [id, version] : block.recycled)
                w(id)(version);
            w(static_cast<uint32_t>(block.alive.size()));
            for (const auto& [id, version] : block.alive)
                w(id)(version);
        }
        return buf;
    }

    Astra::Result<std::unique_ptr<Astra::EntityManager>, SerializationError> ReadEntityBlock(const EntityBlock& block)
    {
        const auto buf = WriteEntityBlock(block);
        Astra::BinaryReader reader(buf);
        return Astra::EntityManager::Deserialize(reader);
    }

    void ExpectRefused(const EntityBlock& block)
    {
        auto r = ReadEntityBlock(block);
        ASSERT_TRUE(r.IsErr()) << "an entity block no save writes was accepted";
        EXPECT_EQ(*r.GetError(), SerializationError::CorruptedData);
    }
}

// ---- the live list ------------------------------------------------------------------

// Version 0 is the dead version: no save lists a live entity at it. Accepting one let an
// archive alternate (id, 0)/(id, 1) entries, each dropping a segment's live count to zero
// and running the table's release scan over every segment.
TEST(LoadIntegrity, LiveEntryAtTheDeadVersionIsRefused)
{
    ExpectRefused({.nextFreshId = 6, .alive = {{0, 1}, {5, 0}}});
}

TEST(LoadIntegrity, RepeatedLiveIdIsRefused)
{
    ExpectRefused({.nextFreshId = 4, .alive = {{3, 1}, {3, 2}}});
    ExpectRefused({.nextFreshId = 4, .alive = {{3, 1}, {0, 1}, {3, 1}}});
}

// The flip pattern itself, against a table that releases a segment the moment it empties:
// refused at its first repeated id, whatever the rest of the archive holds.
TEST(LoadIntegrity, LiveVersionFlipsAreRefusedAtTheFirstRepeat)
{
    constexpr IDType kPerSegment = Astra::EntityTable::Config::DEFAULT_ENTITIES_PER_SEGMENT;
    EntityBlock block{.autoRelease = true, .maxEmptySegments = UINT64_MAX};
    for (IDType s = 1; s <= 4; ++s)
        block.alive.push_back({s * kPerSegment, 1});
    for (int i = 0; i < 64; ++i)
    {
        block.alive.push_back({0, 0});
        block.alive.push_back({0, 1});
    }
    block.nextFreshId = 4 * kPerSegment + 1;
    ExpectRefused(block);
}
