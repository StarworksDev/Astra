#include <gtest/gtest.h>
#include <cstdint>
#include <limits>
#include <memory>
#include <random>
#include <span>
#include <unordered_map>
#include <unordered_set>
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

    // A relationship block in RelationshipGraph::Serialize's field order.
    struct RelationshipBlock
    {
        std::vector<std::pair<Astra::Entity, Astra::Entity>> parents;              // child, parent
        std::vector<std::pair<Astra::Entity, std::vector<Astra::Entity>>> children; // parent, children
        std::vector<std::pair<Astra::Entity, std::vector<Astra::Entity>>> links;    // entity, linked
    };

    Astra::Result<Astra::RelationshipGraph, SerializationError> ReadRelationshipBlock(const RelationshipBlock& block)
    {
        std::vector<std::byte> buf;
        {
            Astra::BinaryWriter w(buf);
            w(static_cast<uint32_t>(block.parents.size()));
            for (const auto& [child, parent] : block.parents)
                w(child.GetValue())(parent.GetValue());
            for (const auto* list : {&block.children, &block.links})
            {
                w(static_cast<uint32_t>(list->size()));
                for (const auto& [key, values] : *list)
                {
                    w(key.GetValue());
                    w(static_cast<uint32_t>(values.size()));
                    for (const Astra::Entity v : values)
                        w(v.GetValue());
                }
            }
        }
        Astra::BinaryReader reader(buf);
        return Astra::RelationshipGraph::Deserialize(reader);
    }

    Astra::Entity E(IDType id, VersionType version = 1) { return Astra::Entity(id, version); }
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

// ---- the recycled list and the next fresh id -----------------------------------------

// Create() hands out recycled ids first, then the next fresh id: an archive in which
// either names a live id would make Create() return a handle another entity holds.
TEST(LoadIntegrity, RecycledIdThatIsLiveIsRefused)
{
    ExpectRefused({.nextFreshId = 3, .recycled = {{2, 3}}, .alive = {{0, 1}, {2, 1}}});
}

TEST(LoadIntegrity, RepeatedRecycledIdIsRefused)
{
    ExpectRefused({.nextFreshId = 3, .recycled = {{1, 2}, {2, 2}, {1, 3}}, .alive = {{0, 1}}});
}

TEST(LoadIntegrity, RecycledIdAtOrPastTheNextFreshIdIsRefused)
{
    ExpectRefused({.nextFreshId = 5, .recycled = {{5, 2}}, .alive = {{0, 1}}});
    ExpectRefused({.nextFreshId = 5, .recycled = {{9, 2}}, .alive = {{0, 1}}});
}

TEST(LoadIntegrity, NextFreshIdAtOrBelowALiveIdIsRefused)
{
    ExpectRefused({.nextFreshId = 7, .alive = {{0, 1}, {7, 1}}});
    ExpectRefused({.nextFreshId = 0, .alive = {{0, 1}}});
}

TEST(LoadIntegrity, NextFreshIdPastTheIdSpaceIsRefused)
{
    if constexpr (static_cast<uint64_t>(Astra::Entity::ID_MASK) < static_cast<uint64_t>(std::numeric_limits<IDType>::max()))
        ExpectRefused({.nextFreshId = static_cast<IDType>(Astra::Entity::ID_MASK + 1), .alive = {{0, 1}}});
}

// What the writer emits after create/destroy/recycle churn, batch destroys and Clear
// still loads, and the loaded manager hands out only ids that are not live.
TEST(LoadIntegrity, ChurnedEntityManagersRoundTripAndCreateOnlyFreeIds)
{
    Astra::EntityManager pool;
    std::vector<Astra::Entity> live;
    for (int i = 0; i < 3000; ++i)
        live.push_back(pool.Create());
    for (int round = 0; round < 6; ++round)
    {
        std::vector<Astra::Entity> doomed, kept;
        for (size_t i = 0; i < live.size(); ++i)
            ((i + round) % 3 == 0 ? doomed : kept).push_back(live[i]);
        if (round % 2 == 0)
            EXPECT_EQ(pool.DestroyBatch(doomed.begin(), doomed.end()), doomed.size());
        else
            for (const Astra::Entity e : doomed)
                EXPECT_TRUE(pool.Destroy(e));
        live = kept;
        for (int i = 0; i < 400; ++i)
            live.push_back(pool.Create());
    }

    auto roundTrip = [](const Astra::EntityManager& from)
    {
        std::vector<std::byte> buf;
        {
            Astra::BinaryWriter w(buf);
            from.Serialize(w);
        }
        Astra::BinaryReader reader(buf);
        return Astra::EntityManager::Deserialize(reader);
    };

    auto loaded = roundTrip(pool);
    ASSERT_TRUE(loaded.IsOk()) << "error " << static_cast<int>(*loaded.GetError());
    Astra::EntityManager& out = **loaded.GetValue();
    EXPECT_EQ(out.Size(), live.size());
    EXPECT_EQ(out.RecycledCount(), pool.RecycledCount());
    for (const Astra::Entity e : live)
        ASSERT_TRUE(out.IsValid(e));
    const size_t recycled = out.RecycledCount();
    for (size_t i = 0; i < recycled + 10; ++i)
    {
        const Astra::Entity made = out.Create();
        for (const Astra::Entity e : live)
            ASSERT_NE(made.GetID(), e.GetID()) << "Create handed out a live id";
        live.push_back(made);
    }

    pool.Clear();
    auto cleared = roundTrip(pool);
    ASSERT_TRUE(cleared.IsOk()) << "error " << static_cast<int>(*cleared.GetError());
    EXPECT_EQ((*cleared.GetValue())->Size(), 0u);
}

// ---- the relationship graph ------------------------------------------------------------

// Each map key appears once in a save. A repeated key used to grow the same entry again
// (children and links) or overwrite it (parents), past what the block's counts charged.
TEST(LoadIntegrity, RepeatedParentKeyIsRefused)
{
    auto r = ReadRelationshipBlock({.parents = {{E(1), E(0)}, {E(1), E(2)}}});
    ASSERT_TRUE(r.IsErr());
    EXPECT_EQ(*r.GetError(), SerializationError::CorruptedData);
}

TEST(LoadIntegrity, RepeatedChildrenKeyIsRefused)
{
    auto r = ReadRelationshipBlock({.children = {{E(0), {E(1), E(2)}}, {E(0), {E(3)}}}});
    ASSERT_TRUE(r.IsErr());
    EXPECT_EQ(*r.GetError(), SerializationError::CorruptedData);
}

TEST(LoadIntegrity, RepeatedLinksKeyIsRefused)
{
    auto r = ReadRelationshipBlock({.links = {{E(4), {E(5)}}, {E(4), {E(6)}}}});
    ASSERT_TRUE(r.IsErr());
    EXPECT_EQ(*r.GetError(), SerializationError::CorruptedData);
}

TEST(LoadIntegrity, DistinctRelationshipKeysLoad)
{
    auto r = ReadRelationshipBlock({.parents = {{E(1), E(0)}, {E(2), E(0)}},
                                    .children = {{E(0), {E(1), E(2)}}},
                                    .links = {{E(4), {E(5)}}, {E(5), {E(4)}}}});
    ASSERT_TRUE(r.IsOk()) << "error " << static_cast<int>(*r.GetError());
    EXPECT_EQ(r.GetValue()->GetParent(E(1)), E(0));
}

// ---- relationship handles are live entities ----------------------------------------------

namespace
{
    enum class StaleEdge { DeadParent, DeadChild, DeadLink, WrongVersion, None };

    // A saved registry whose relationship graph holds one handle no live entity has. The
    // registry's own relationship calls refuse dead handles and its destroy paths remove
    // an entity's edges, so only a direct write to the graph can save such an edge.
    std::vector<std::byte> SaveWithEdge(StaleEdge edge)
    {
        Astra::Registry reg{std::make_shared<Astra::ComponentRegistry>()};
        const Astra::Entity a = reg.CreateEntity();
        const Astra::Entity b = reg.CreateEntity();
        const Astra::Entity c = reg.CreateEntity();
        const Astra::Entity dead = reg.CreateEntity();
        reg.DestroyEntity(dead);
        EXPECT_TRUE(reg.SetParent(b, a));
        reg.AddLink(a, c);
        Astra::RelationshipGraph& graph = reg.GetRelationshipGraph();
        switch (edge)
        {
        case StaleEdge::DeadParent: EXPECT_TRUE(graph.SetParent(c, dead)); break;
        case StaleEdge::DeadChild: EXPECT_TRUE(graph.SetParent(dead, a)); break;
        case StaleEdge::DeadLink: graph.AddLink(b, dead); break;
        case StaleEdge::WrongVersion:
            EXPECT_TRUE(graph.SetParent(c, Astra::Entity(a.GetID(), static_cast<VersionType>(a.GetVersion() + 1))));
            break;
        case StaleEdge::None: break;
        }
        auto saved = reg.Save();
        EXPECT_TRUE(saved.IsOk());
        return saved.IsOk() ? *saved.GetValue() : std::vector<std::byte>{};
    }

    Astra::Result<std::unique_ptr<Astra::Registry>, SerializationError> LoadPlain(const std::vector<std::byte>& archive)
    {
        return Astra::Registry::Load(std::span<const std::byte>(archive), std::make_shared<Astra::ComponentRegistry>());
    }
}

// Every handle the relationship block names, as key or value, must be a live entity at its
// exact version in the entity table the archive restored.
TEST(LoadIntegrity, RelationshipNamingADeadOrStaleHandleIsRefused)
{
    for (const StaleEdge edge : {StaleEdge::DeadParent, StaleEdge::DeadChild, StaleEdge::DeadLink, StaleEdge::WrongVersion})
    {
        auto r = LoadPlain(SaveWithEdge(edge));
        ASSERT_TRUE(r.IsErr()) << "edge case " << static_cast<int>(edge);
        EXPECT_EQ(*r.GetError(), SerializationError::CorruptedData) << "edge case " << static_cast<int>(edge);
    }
    auto ok = LoadPlain(SaveWithEdge(StaleEdge::None));
    ASSERT_TRUE(ok.IsOk()) << "error " << static_cast<int>(*ok.GetError());
    EXPECT_EQ((*ok.GetValue())->GetRelationshipGraph().GetParentChildCount(), 1u);
}

// ---- where relationship tables place a handle ---------------------------------------------

// The relationship tables place a handle by its id alone. An archive picks the version of
// every entity it restores, so a placement that read the version would let it steer any
// number of live handles into one probe chain, and each insert would repeat the work of
// all before it. Counted here as the pairs of handles that share a start slot.
TEST(LoadIntegrity, RelationshipTablesPlaceHandlesByIdAlone)
{
    using Hash = Astra::RelationshipGraph::KeyHash;
    constexpr size_t kKeys = 512;
    constexpr size_t kSlots = 1024;   // a power of two, as FlatMap's capacity is
    const auto slotOf = [](Astra::Entity e) { return Astra::SwissTable::Mix(Hash{}(e)) & (kSlots - 1); };

    std::vector<size_t> perSlot(kSlots);
    size_t sharedStarts = 0;
    for (IDType id = 1; id <= kKeys; ++id)
    {
        Astra::Entity chosen(id, 1);
        for (uint64_t v = 1; v <= 8 * kSlots && v <= Astra::Entity::VERSION_MASK; ++v)
        {
            const Astra::Entity e(id, static_cast<VersionType>(v));
            if (slotOf(e) == 0) { chosen = e; break; }
        }
        sharedStarts += perSlot[slotOf(chosen)]++;
    }
    EXPECT_LE(sharedStarts, 4 * kKeys) << "versions steered handles into shared probe starts";

    // Ordinary dense ids spread as well.
    std::fill(perSlot.begin(), perSlot.end(), 0);
    sharedStarts = 0;
    for (IDType id = 0; id < kKeys; ++id)
        sharedStarts += perSlot[slotOf(Astra::Entity(id, 1))]++;
    EXPECT_LE(sharedStarts, 4 * kKeys);

    // Placement ignores the version; equality does not.
    Astra::RelationshipGraph graph;
    graph.AddLink(Astra::Entity(1, 1), Astra::Entity(2, 1));
    EXPECT_TRUE(graph.AreLinked(Astra::Entity(1, 1), Astra::Entity(2, 1)));
    EXPECT_FALSE(graph.AreLinked(Astra::Entity(1, 2), Astra::Entity(2, 1)));
}

// ---- unordered containers read by BinaryReader ---------------------------------------------

namespace
{
    // A hash that leaves the value as it is, as libstdc++'s std::hash<uint64_t> does: values
    // that are multiples of the bucket count all land in bucket 0.
    struct IdentityHash
    {
        size_t operator()(uint64_t v) const noexcept { return static_cast<size_t>(v); }
    };

    template<typename Container, typename Write>
    SerializationError ReadBack(Container& out, uint64_t count, Write&& writeElement)
    {
        std::vector<std::byte> buf;
        {
            Astra::BinaryWriter w(buf);
            w(count);
            for (uint64_t i = 0; i < count; ++i)
                writeElement(w, i);
        }
        Astra::BinaryReader reader(buf);
        reader(out);
        return reader.GetError();
    }
}

// An insert into an unordered container walks its bucket. Values chosen to share one bucket
// make every insert walk all those before it; the read refuses once a bucket holds more than
// a valid container's hash would ever put there.
TEST(LoadIntegrity, UnorderedContainerBucketFloodIsRefused)
{
    constexpr uint64_t kCount = 2000;
    using Set = std::unordered_set<uint64_t, IdentityHash>;
    using Map = std::unordered_map<uint64_t, uint32_t, IdentityHash>;
    uint64_t buckets = 0;
    {
        Set probe;
        probe.reserve(kCount);
        buckets = probe.bucket_count();
    }

    Set set;
    EXPECT_EQ(ReadBack(set, kCount, [&](Astra::BinaryWriter& w, uint64_t i) { w((i + 1) * buckets); }),
              SerializationError::CorruptedData);
    Map map;
    EXPECT_EQ(ReadBack(map, kCount, [&](Astra::BinaryWriter& w, uint64_t i) { w((i + 1) * buckets)(uint32_t{7}); }),
              SerializationError::CorruptedData);

    // Dense and random values load whole.
    Set dense;
    EXPECT_EQ(ReadBack(dense, kCount, [](Astra::BinaryWriter& w, uint64_t i) { w(i); }), SerializationError::None);
    EXPECT_EQ(dense.size(), kCount);
    std::mt19937_64 rng(42);
    std::unordered_map<uint64_t, uint32_t> random;
    EXPECT_EQ(ReadBack(random, 100000, [&](Astra::BinaryWriter& w, uint64_t) { w(rng())(uint32_t{1}); }), SerializationError::None);
    EXPECT_EQ(random.size(), 100000u);
}
