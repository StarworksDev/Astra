#include <gtest/gtest.h>
#include <Astra/Astra.hpp>

#include <bit>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "../TestComponents.hpp"
#include "SparseStructureTestComponents.hpp"

// Pins the behaviour the single-lookup accessors and the hoisted carry gate must keep.
//
// Accessors: a Table read validates its handle once, against the entity record the
// archetype path already fetches; Sparse and Universal reads validate it before the
// store. The sparse set also compares the full handle (version included), so the
// IsValid on the Sparse const read is a backstop. Every handle that does not name a
// live entity must miss on every kind.
//
// Carries: a structural move skips the disabled-bit, tick and sparse-presence carry
// work when neither the archetype nor the chunk holds any such state, and must still
// carry all three whenever one exists. AstraTestCold repeats both for cold component ids,
// and AstraTestNarrow checks handles to a retired slot.

using namespace Astra::Test;
using Astra::Entity;
using Astra::Registry;
using Astra::Tick;

namespace
{
    void AdvanceTo(Registry& reg, Tick t)
    {
        while (reg.CurrentTick() < t) reg.AdvanceTick();
    }

    template<typename T>
    Astra::EntityTicks TicksOf(Registry& reg, Entity e)
    {
        const auto* rec = reg.GetArchetypeManager()->GetEntityRecord(e);
        if (!rec || !rec->chunk) { ADD_FAILURE() << "entity not located"; return {}; }
        const int col = rec->archetype->GetColumnMeta().ColumnOf(Astra::TypeID<T>::Value());
        if (col < 0) { ADD_FAILURE() << "T has no storage column"; return {}; }
        const Astra::EntityTicks* ticks = rec->chunk->GetTicks(col);
        if (!ticks) { ADD_FAILURE() << "T is not change-tracked"; return {}; }
        return ticks[rec->location.GetEntityIndex()];
    }

    template<typename T>
    Tick ColumnVersionOf(Registry& reg, Entity e)
    {
        const auto* rec = reg.GetArchetypeManager()->GetEntityRecord(e);
        if (!rec || !rec->chunk) { ADD_FAILURE() << "entity not located"; return 0; }
        const int col = rec->archetype->GetColumnMeta().ColumnOf(Astra::TypeID<T>::Value());
        if (col < 0) { ADD_FAILURE() << "T has no storage column"; return 0; }
        return rec->chunk->GetColumnVersion(col);
    }

    // Every enableable column of every chunk: disabledCount == popcount, and no bit
    // is set at a slot at or past the live count (a swap-remove must clear the tail).
    void ExpectDisabledBookkeeping(Registry& reg)
    {
        for (Astra::Archetype* arch : reg.GetArchetypeManager()->GetArchetypes())
        {
            const Astra::ArchetypeColumnMeta& meta = arch->GetColumnMeta();
            for (const auto& chunk : arch->GetChunks())
            {
                const size_t words = (chunk->GetCapacity() + 63) / 64;
                for (uint16_t e = 0; e < meta.enableableColumnCount; ++e)
                {
                    const int col = meta.enableableColumns[e];
                    const uint64_t* bits = chunk->GetDisabledWords(col);
                    ASSERT_NE(bits, nullptr);
                    uint32_t pop = 0;
                    for (size_t w = 0; w < words; ++w) pop += static_cast<uint32_t>(std::popcount(bits[w]));
                    EXPECT_EQ(pop, chunk->GetDisabledCount(col));
                    for (size_t i = chunk->GetCount(); i < words * 64; ++i)
                        EXPECT_FALSE(chunk->IsDisabled(col, i)) << "tail bit set at slot " << i;
                }
            }
        }
    }

    // One handle per way a handle can fail to name a live entity, plus the live
    // `occupant` that now holds the stale handle's id.
    struct DeadHandles
    {
        Entity occupant;
        std::vector<std::pair<const char*, Entity>> handles;
    };

    // `make` creates a live entity with the components under test. The occupant is
    // made by it too, so a handle that wrongly resolved to the occupant's slot would
    // find every component present.
    template<typename Make>
    DeadHandles MakeDeadHandles(Registry& reg, Make&& make)
    {
        DeadHandles out;

        const Entity stale = make(reg);
        reg.DestroyEntity(stale);
        out.occupant = make(reg);   // LIFO recycling: same id, next version
        EXPECT_EQ(out.occupant.GetID(), stale.GetID()) << "the occupant must reuse the stale handle's id";
        EXPECT_NE(out.occupant.GetVersion(), stale.GetVersion());

        const Entity destroyed = make(reg);   // left dead: nothing created after it
        reg.DestroyEntity(destroyed);

        out.handles = {
            {"stale (recycled id)", stale},
            {"destroyed", destroyed},
            // In an allocated segment, so the record exists but was never live.
            {"never created", Entity(out.occupant.GetID() + 1000, 1)},
            // No segment holds this id at all.
            {"beyond the table", Entity(Entity::MAX_SAFE_ID, 1)},
            {"null", Entity{}},
            // Version 0 is the dead-slot marker: a handle carrying it names nothing,
            // whether its slot is dead or live.
            {"version 0, dead slot", Entity(destroyed.GetID(), 0)},
            {"version 0, live slot", Entity(out.occupant.GetID(), 0)},
            // The live id with a version that differs only above the low 8, 16 or 31 bits:
            // a comparison narrowed to fewer bits would take these for the occupant.
            {"version + 2^8", Entity(out.occupant.GetID(), out.occupant.GetVersion() + (1u << 8))},
            {"version + 2^16", Entity(out.occupant.GetID(), out.occupant.GetVersion() + (1u << 16))},
            {"version + 2^31", Entity(out.occupant.GetID(), out.occupant.GetVersion() + (1u << 31))},
        };
        return out;
    }

    template<typename T>
    void ExpectReadsMiss(Registry& reg, const DeadHandles& dh)
    {
        for (const auto& [what, h] : dh.handles)
        {
            EXPECT_EQ(std::as_const(reg).GetComponent<T>(h), nullptr) << what;
            EXPECT_EQ(reg.GetComponent<T>(h), nullptr) << what;
            EXPECT_FALSE(reg.HasComponent<T>(h)) << what;
        }
        EXPECT_NE(std::as_const(reg).GetComponent<T>(dh.occupant), nullptr);
        EXPECT_NE(reg.GetComponent<T>(dh.occupant), nullptr);
        EXPECT_TRUE(reg.HasComponent<T>(dh.occupant));
    }

    // An add through a dead handle answers false, emits nothing, and never reaches
    // the occupant of the same id.
    template<typename T>
    void ExpectAddsRefused(Registry& reg, const DeadHandles& dh, const T& value)
    {
        int added = 0;
        reg.EnableSignals(Astra::Signal::ComponentAdded);
        auto* signals = reg.GetSignalManager();
        auto sub = signals->On<Astra::Events::ComponentAdded>().Register(
            [&](const Astra::Events::ComponentAdded&) { ++added; });
        for (const auto& [what, h] : dh.handles)
        {
            EXPECT_FALSE(reg.AddComponent<T>(h, value)) << what;
            EXPECT_FALSE(reg.EmplaceComponent<T>(h, value)) << what;
        }
        signals->On<Astra::Events::ComponentAdded>().Unregister(sub);
        EXPECT_EQ(added, 0);
        EXPECT_FALSE(reg.HasComponent<T>(dh.occupant));
    }
}

// ---------------------------------------------------------------------------
// Accessor validity
// ---------------------------------------------------------------------------

TEST(FastPathValidity, TableReadsMissForEveryDeadHandle)
{
    Registry reg;
    const DeadHandles dh = MakeDeadHandles(reg, [](Registry& r)
    {
        return r.CreateEntityWith(Position{7, 8, 9}, Player{}, EnTag{});
    });
    ExpectReadsMiss<Position>(reg, dh);   // value column
    ExpectReadsMiss<Player>(reg, dh);     // tag: presence from the mask
    ExpectReadsMiss<EnTag>(reg, dh);      // enableable tag: bit-only column
    EXPECT_EQ(reg.GetComponent<Position>(dh.occupant)->x, 7.0f);

    // A live entity that lacks the component misses too.
    EXPECT_EQ(reg.GetComponent<Velocity>(dh.occupant), nullptr);
    EXPECT_FALSE(reg.HasComponent<Velocity>(dh.occupant));
}

TEST(FastPathValidity, MutableTableReadThroughADeadHandleStampsNothing)
{
    Registry reg;
    const DeadHandles dh = MakeDeadHandles(reg, [](Registry& r) { return r.CreateEntityWith(Position{}, TrackedPos{}); });
    const Tick before = ColumnVersionOf<Position>(reg, dh.occupant);
    const Tick trackedBefore = TicksOf<TrackedPos>(reg, dh.occupant).changed;
    AdvanceTo(reg, reg.CurrentTick() + 3);

    for (const auto& [what, h] : dh.handles)
    {
        EXPECT_EQ(reg.GetComponent<Position>(h), nullptr) << what;
        EXPECT_EQ(reg.GetComponent<TrackedPos>(h), nullptr) << what;
        EXPECT_FALSE(reg.Modified<Position>(h)) << what;
        EXPECT_FALSE(reg.Modified(h, Astra::TypeID<TrackedPos>::Value())) << what;
        EXPECT_FALSE(reg.SetIfNeq(h, Position{5, 5, 5})) << what;
    }
    EXPECT_EQ(std::as_const(reg).GetComponent<Position>(dh.occupant)->x, 0.0f);   // SetIfNeq never reached it
    EXPECT_EQ(ColumnVersionOf<Position>(reg, dh.occupant), before);
    EXPECT_EQ(TicksOf<TrackedPos>(reg, dh.occupant).changed, trackedBefore);
}

TEST(FastPathValidity, TableAddsAreRefusedForEveryDeadHandle)
{
    Registry reg;
    const DeadHandles dh = MakeDeadHandles(reg, [](Registry& r) { return r.CreateEntityWith(Position{}); });
    ExpectAddsRefused(reg, dh, Velocity{1, 2, 3});
    ExpectAddsRefused(reg, dh, Player{});

    // Live handle: an add answers true, and a repeat add of a present component too.
    EXPECT_TRUE(reg.AddComponent<Velocity>(dh.occupant, Velocity{1, 2, 3}));
    EXPECT_TRUE(reg.AddComponent<Velocity>(dh.occupant, Velocity{4, 5, 6}));
    EXPECT_EQ(reg.GetComponent<Velocity>(dh.occupant)->dx, 1.0f);
}

TEST(FastPathValidity, SparseReadsAndAddsMissForEveryDeadHandle)
{
    Registry reg;
    const DeadHandles dh = MakeDeadHandles(reg, [](Registry& r)
    {
        const Entity e = r.CreateEntityWith(Position{});
        r.AddComponent<PosS>(e, PosS{4, 5, 6});
        return e;
    });
    ExpectReadsMiss<PosS>(reg, dh);
    EXPECT_EQ(reg.GetComponent<PosS>(dh.occupant)->y, 5.0f);
    for (const auto& [what, h] : dh.handles)
    {
        EXPECT_FALSE(reg.Modified<PosS>(h)) << what;
        EXPECT_FALSE(reg.SetIfNeq(h, PosS{9, 9, 9})) << what;
    }
    EXPECT_EQ(reg.GetComponent<PosS>(dh.occupant)->y, 5.0f);

    // The sparse add path: the occupant already holds PosS, so take it off first.
    ASSERT_TRUE(reg.RemoveComponent<PosS>(dh.occupant));
    ExpectAddsRefused(reg, dh, PosS{1, 1, 1});
}

TEST(FastPathValidity, UniversalReadsAndAddsMissForEveryDeadHandle)
{
    Registry::Config cfg;
    cfg.AddUniversal<Position>();
    Registry reg(cfg);
    const DeadHandles dh = MakeDeadHandles(reg, [](Registry& r) { return r.CreateEntity(); });
    ExpectReadsMiss<Position>(reg, dh);
    for (const auto& [what, h] : dh.handles)
    {
        EXPECT_FALSE(reg.AddComponent<Position>(h, Position{})) << what;
        EXPECT_FALSE(reg.EmplaceComponent<Position>(h)) << what;
    }
    EXPECT_TRUE(reg.AddComponent<Position>(dh.occupant, Position{}));   // present: a no-op answering true
}

TEST(FastPathValidity, UniversalWritesThroughADeadHandleStampNothing)
{
    Registry::Config cfg;
    cfg.AddUniversal<Position>();
    Registry reg(cfg);
    const DeadHandles dh = MakeDeadHandles(reg, [](Registry& r) { return r.CreateEntity(); });
    const Tick before = reg.CurrentTick();
    AdvanceTo(reg, before + 3);
    for (const auto& [what, h] : dh.handles)
    {
        EXPECT_FALSE(reg.Modified<Position>(h)) << what;
        EXPECT_FALSE(reg.Modified(h, Astra::TypeID<Position>::Value())) << what;
        EXPECT_FALSE(reg.SetIfNeq(h, Position{5, 5, 5})) << what;
        EXPECT_EQ(reg.GetComponent<Position>(h), nullptr) << what;
    }
    EXPECT_FALSE(reg.IsChanged<Position>(dh.occupant, before));
    EXPECT_EQ(std::as_const(reg).GetComponent<Position>(dh.occupant)->x, 0.0f);
}

TEST(FastPathValidity, ByIdAddsAndRemovesAreRefusedForEveryDeadHandle)
{
    Registry reg;
    const DeadHandles dh = MakeDeadHandles(reg, [](Registry& r)
    {
        const Entity e = r.CreateEntityWith(Position{});
        r.AddComponent<PosS>(e, PosS{});
        return e;
    });
    reg.GetComponentRegistry()->RegisterComponent<Velocity>();
    const Velocity v{1, 2, 3};
    for (const auto& [what, h] : dh.handles)
    {
        EXPECT_FALSE(reg.AddComponentByID(h, Astra::TypeID<Velocity>::Value(), &v, sizeof(v))) << what;
        EXPECT_FALSE(reg.RemoveComponentByID(h, Astra::TypeID<Position>::Value())) << what;
        EXPECT_FALSE(reg.RemoveComponentByID(h, Astra::TypeID<PosS>::Value())) << what;
    }
    EXPECT_FALSE(reg.HasComponent<Velocity>(dh.occupant));
    EXPECT_TRUE(reg.HasComponent<Position>(dh.occupant));
    EXPECT_TRUE(reg.HasComponent<PosS>(dh.occupant));
}

// An id inside the table's range whose page was released again.
TEST(FastPathValidity, HandlesIntoAReleasedPageMiss)
{
    constexpr size_t kPage = Astra::EntityTable::Config::DEFAULT_ENTITIES_PER_SEGMENT;
    Registry reg;
    const Entity keep = reg.CreateEntityWith(Position{1, 2, 3});
    std::vector<Entity> es(kPage * 5);
    ASSERT_EQ(reg.CreateEntities<Position>(es.size(), es), es.size());
    const Entity keepLast = reg.CreateEntityWith(Position{4, 5, 6});   // keeps the last page, and so the range
    reg.DestroyEntities(es);

    size_t released = 0;
    for (size_t i = 0; i < es.size(); i += kPage / 2)
    {
        const Entity h = es[i];
        released += reg.GetEntityManager().GetRecordTable().GetRecord(h.GetID()) == nullptr;
        EXPECT_EQ(std::as_const(reg).GetComponent<Position>(h), nullptr);
        EXPECT_EQ(reg.GetComponent<Position>(h), nullptr);
        EXPECT_FALSE(reg.HasComponent<Position>(h));
        EXPECT_FALSE(reg.AddComponent<Velocity>(h, Velocity{}));
        EXPECT_FALSE(reg.EmplaceComponent<Velocity>(h));
        EXPECT_FALSE(reg.Modified<Position>(h));
        EXPECT_FALSE(reg.SetIfNeq(h, Position{}));
    }
    EXPECT_GT(released, 0u) << "no page was released, so the null-page case was not reached";
    EXPECT_EQ(reg.GetComponent<Position>(keep)->x, 1.0f);
    EXPECT_EQ(reg.GetComponent<Position>(keepLast)->x, 4.0f);
}

// Version 0 is refused for its own sake, not because a dead slot happens to have no
// location: an entity destroyed through the entity manager alone leaves one behind.
TEST(FastPathValidity, VersionZeroIsRefusedEvenWhenTheDeadSlotStillHasALocation)
{
    Registry reg;
    const Entity e = reg.CreateEntityWith(Position{1, 2, 3});
    ASSERT_TRUE(reg.GetEntityManager().Destroy(e));
    const Entity zero(e.GetID(), 0);
    ASSERT_NE(reg.GetEntityManager().GetRecordTable().GetRecord(e.GetID())->archetype, nullptr);

    EXPECT_EQ(std::as_const(reg).GetComponent<Position>(zero), nullptr);
    EXPECT_EQ(reg.GetComponent<Position>(zero), nullptr);
    EXPECT_FALSE(reg.HasComponent<Position>(zero));
    EXPECT_FALSE(reg.Modified<Position>(zero));
    EXPECT_FALSE(reg.Modified(zero, Astra::TypeID<Position>::Value()));
    EXPECT_FALSE(reg.SetIfNeq(zero, Position{9, 9, 9}));
    EXPECT_FALSE(reg.AddComponent<Velocity>(zero, Velocity{}));
    EXPECT_FALSE(reg.EmplaceComponent<Velocity>(zero));
}

// A live entity the registry has not placed yet (made through the entity manager) holds
// nothing, and an add to it changes nothing.
TEST(FastPathValidity, ALiveEntityWithoutALocationHoldsNothing)
{
    Registry reg;
    const Entity e = reg.GetEntityManager().Create();
    ASSERT_TRUE(reg.IsValid(e));
    reg.AddComponent<Position>(e, Position{});
    reg.EmplaceComponent<Position>(e);
    EXPECT_EQ(std::as_const(reg).GetComponent<Position>(e), nullptr);
    EXPECT_EQ(reg.GetComponent<Position>(e), nullptr);
    EXPECT_FALSE(reg.HasComponent<Position>(e));
    EXPECT_FALSE(reg.Modified<Position>(e));
}

// ---------------------------------------------------------------------------
// Structural-move carries
// ---------------------------------------------------------------------------

namespace
{
    using Astra::Test::SparseC::PresentBit;

    // Two entities share one source chunk: `mover` in slot 0, `tail` in slot 1, with
    // OPPOSITE state on every carried axis. `move` takes the mover to another
    // archetype; the tail then swap-fills slot 0. Both must keep their own state.
    // With `sparseMember` false no chunk holds sparse presence, so only the column
    // state can open the carry gate.
    template<typename Move>
    void ExpectMoveCarriesEveryState(bool sparseMember, Move&& move)
    {
        SCOPED_TRACE(sparseMember ? "mover is a sparse member" : "no sparse state");
        Registry reg;
        AdvanceTo(reg, 3);
        const Entity mover = reg.CreateEntityWith(Position{1, 0, 0}, Velocity{}, TrackedVel{}, Timer{});
        AdvanceTo(reg, 4);
        const Entity tail = reg.CreateEntityWith(Position{2, 0, 0}, Velocity{}, TrackedVel{}, Timer{});
        ASSERT_EQ(reg.GetArchetypeManager()->GetEntityRecord(mover)->location.GetEntityIndex(), 0u);
        ASSERT_EQ(reg.GetArchetypeManager()->GetEntityRecord(tail)->location.GetEntityIndex(), 1u);

        reg.SetEnabled<Timer>(mover, false);       // mover: Timer off, TrackedVel on, PosS member
        if (sparseMember)
            reg.AddComponent<PosS>(mover, PosS{});
        reg.SetEnabled<TrackedVel>(tail, false);   // tail:  Timer on, TrackedVel off, no PosS

        AdvanceTo(reg, 9);
        move(reg, mover);

        EXPECT_FALSE(reg.IsEnabled<Timer>(mover));
        EXPECT_TRUE(reg.IsEnabled<TrackedVel>(mover));
        EXPECT_EQ(reg.HasComponent<PosS>(mover), sparseMember);
        if (sparseMember) { EXPECT_TRUE(PresentBit<PosS>(reg, mover)); }
        EXPECT_EQ(TicksOf<TrackedVel>(reg, mover).added, 3u);   // carried, not re-born at 9
        EXPECT_EQ(reg.GetComponent<Position>(mover)->x, 1.0f);

        ASSERT_EQ(reg.GetArchetypeManager()->GetEntityRecord(tail)->location.GetEntityIndex(), 0u);
        EXPECT_TRUE(reg.IsEnabled<Timer>(tail));
        EXPECT_FALSE(reg.IsEnabled<TrackedVel>(tail));
        EXPECT_FALSE(reg.HasComponent<PosS>(tail));
        if (sparseMember) { EXPECT_FALSE(PresentBit<PosS>(reg, tail)); }
        EXPECT_EQ(TicksOf<TrackedVel>(reg, tail).added, 4u);
        EXPECT_EQ(reg.GetComponent<Position>(tail)->x, 2.0f);

        ExpectDisabledBookkeeping(reg);
        Astra::Test::SparseC::ExpectInvariants(reg);
    }
}

TEST(FastPathCarry, TypedAddCarriesDisabledBitsTicksAndSparseMembership)
{
    for (const bool sparse : {true, false})
        ExpectMoveCarriesEveryState(sparse, [](Registry& reg, Entity e) { ASSERT_TRUE(reg.AddComponent<Health>(e, Health{})); });
}

TEST(FastPathCarry, EmplaceCarriesDisabledBitsTicksAndSparseMembership)
{
    for (const bool sparse : {true, false})
        ExpectMoveCarriesEveryState(sparse, [](Registry& reg, Entity e) { ASSERT_TRUE(reg.EmplaceComponent<Health>(e, 5, 10)); });
}

TEST(FastPathCarry, ByIdAddCarriesDisabledBitsTicksAndSparseMembership)
{
    for (const bool sparse : {true, false})
    {
        ExpectMoveCarriesEveryState(sparse, [](Registry& reg, Entity e)
        {
            reg.GetComponentRegistry()->RegisterComponent<Health>();
            const Health h{};
            ASSERT_TRUE(reg.AddComponentByID(e, Astra::TypeID<Health>::Value(), &h, sizeof(h)));
        });
    }
}

TEST(FastPathCarry, RemoveCarriesDisabledBitsTicksAndSparseMembership)
{
    for (const bool sparse : {true, false})
        ExpectMoveCarriesEveryState(sparse, [](Registry& reg, Entity e) { ASSERT_TRUE(reg.RemoveComponent<Velocity>(e)); });
}

// Removing the enableable component itself drops its bit; the others still carry,
// and a re-add is born enabled.
TEST(FastPathCarry, RemovingTheStateComponentDropsOnlyItsOwnState)
{
    Registry reg;
    AdvanceTo(reg, 2);
    const Entity e = reg.CreateEntityWith(Position{}, TrackedVel{}, Timer{});
    reg.SetEnabled<Timer>(e, false);
    reg.SetEnabled<TrackedVel>(e, false);
    AdvanceTo(reg, 5);
    ASSERT_TRUE(reg.RemoveComponent<Timer>(e));
    EXPECT_FALSE(reg.IsEnabled<TrackedVel>(e));
    EXPECT_EQ(TicksOf<TrackedVel>(reg, e).added, 2u);
    ASSERT_TRUE(reg.AddComponent<Timer>(e, Timer{}));
    EXPECT_TRUE(reg.IsEnabled<Timer>(e));
    EXPECT_FALSE(reg.IsEnabled<TrackedVel>(e));
    ExpectDisabledBookkeeping(reg);
}

// The same for a change-tracked component: the move that removes it has no column to
// carry its ticks to, and a re-add is born at the current tick.
TEST(FastPathCarry, RemovingATrackedComponentDropsOnlyItsOwnTicks)
{
    Registry reg;
    AdvanceTo(reg, 2);
    const Entity e = reg.CreateEntityWith(Position{1, 2, 3}, TrackedPos{4, 5, 6}, TrackedVel{7, 8, 9});
    AdvanceTo(reg, 5);
    ASSERT_TRUE(reg.RemoveComponent<TrackedPos>(e));
    EXPECT_EQ(TicksOf<TrackedVel>(reg, e).added, 2u);
    EXPECT_EQ(std::as_const(reg).GetComponent<TrackedVel>(e)->dx, 7.0f);
    EXPECT_EQ(std::as_const(reg).GetComponent<Position>(e)->x, 1.0f);
    ASSERT_TRUE(reg.AddComponent<TrackedPos>(e, TrackedPos{}));
    EXPECT_EQ(TicksOf<TrackedPos>(reg, e).added, 5u);
    ASSERT_TRUE(reg.RemoveComponent<TrackedVel>(e));
    EXPECT_EQ(TicksOf<TrackedPos>(reg, e).added, 5u);
}

// An archetype whose only state is ticks, and one whose only state is a disabled bit:
// either kind alone must open the gate, on the move and on the tail's swap.
TEST(FastPathCarry, TicksAloneOrDisabledBitsAloneStillCarry)
{
    Registry reg;
    AdvanceTo(reg, 2);
    const Entity tMover = reg.CreateEntityWith(Position{}, TrackedPos{});
    AdvanceTo(reg, 3);
    const Entity tTail = reg.CreateEntityWith(Position{}, TrackedPos{});
    const Entity eMover = reg.CreateEntityWith(Position{}, Timer{});
    const Entity eTail = reg.CreateEntityWith(Position{}, Timer{});
    ASSERT_EQ(reg.GetArchetypeManager()->GetEntityRecord(tMover)->archetype->GetColumnMeta().enableableColumnCount, 0u);
    ASSERT_EQ(reg.GetArchetypeManager()->GetEntityRecord(eMover)->archetype->GetColumnMeta().trackedColumnCount, 0u);
    reg.SetEnabled<Timer>(eMover, false);

    AdvanceTo(reg, 7);
    ASSERT_TRUE(reg.AddComponent<Health>(tMover, Health{}));
    ASSERT_TRUE(reg.AddComponent<Health>(eMover, Health{}));

    EXPECT_EQ(TicksOf<TrackedPos>(reg, tMover).added, 2u);
    EXPECT_EQ(TicksOf<TrackedPos>(reg, tTail).added, 3u);   // swapped into slot 0
    EXPECT_EQ(reg.GetArchetypeManager()->GetEntityRecord(tTail)->location.GetEntityIndex(), 0u);
    EXPECT_FALSE(reg.IsEnabled<Timer>(eMover));
    EXPECT_TRUE(reg.IsEnabled<Timer>(eTail));
    EXPECT_EQ(reg.GetArchetypeManager()->GetEntityRecord(eTail)->location.GetEntityIndex(), 0u);
    ExpectDisabledBookkeeping(reg);
}

// No enableable or tracked column anywhere: only the chunk's sparse presence needs
// carrying, so the gate must still open for it.
TEST(FastPathCarry, SparseMembershipCarriesInAnArchetypeWithNoStateColumns)
{
    Registry reg;
    const Entity mover = reg.CreateEntityWith(Position{1, 0, 0}, Velocity{});
    const Entity tail = reg.CreateEntityWith(Position{2, 0, 0}, Velocity{});
    reg.AddComponent<PosS>(mover, PosS{3, 0, 0});
    const auto* src = reg.GetArchetypeManager()->GetEntityRecord(mover)->archetype;
    ASSERT_EQ(src->GetColumnMeta().enableableColumnCount, 0u);
    ASSERT_EQ(src->GetColumnMeta().trackedColumnCount, 0u);

    ASSERT_TRUE(reg.AddComponent<Health>(mover, Health{}));
    EXPECT_TRUE(PresentBit<PosS>(reg, mover));
    EXPECT_EQ(reg.GetComponent<PosS>(mover)->x, 3.0f);
    EXPECT_FALSE(PresentBit<PosS>(reg, tail));

    ASSERT_TRUE(reg.RemoveComponent<Velocity>(mover));
    EXPECT_TRUE(PresentBit<PosS>(reg, mover));

    // The type-erased add takes its own move path (MoveAndAddByID) with the same gate.
    const Velocity v{};
    ASSERT_TRUE(reg.AddComponentByID(mover, Astra::TypeID<Velocity>::Value(), &v, sizeof(v)));
    EXPECT_TRUE(PresentBit<PosS>(reg, mover));
    EXPECT_EQ(reg.GetComponent<PosS>(mover)->x, 3.0f);
    EXPECT_FALSE(PresentBit<PosS>(reg, tail));
    Astra::Test::SparseC::ExpectInvariants(reg);
}

// A module that overrides a component's descriptor may switch its change tracking off while
// entities live in archetypes built from the old descriptor. The next archetype then has no
// tick column for it: a move into that one drops the ticks and keeps the value. With an
// enableable column beside it, the disabled bit still carries.
TEST(FastPathCarry, AComponentWhoseNewDescriptorIsNotTrackedMovesWithoutItsTicks)
{
    const auto id = Astra::TypeID<TrackedPos>::Value();
    const auto expectMoves = [id](auto&& move)
    {
        for (const bool enableable : {false, true})
        {
            Registry reg;
            reg.GetComponentRegistry()->RegisterComponent<Health>();
            const Entity e = reg.CreateEntityWith(Position{}, TrackedPos{4, 5, 6});
            if (enableable)
            {
                ASSERT_TRUE(reg.AddComponent<Timer>(e, Timer{}));
                ASSERT_TRUE(reg.SetEnabled<Timer>(e, false));
            }
            auto desc = *reg.GetComponentRegistry()->GetComponentDescriptor(id);
            desc.isChangeTracked = false;
            ASSERT_EQ(reg.GetComponentRegistry()->InstallOwned(id, 1u, desc, Astra::Detail::CurrentModuleIdentity().token),
                      Astra::InstallResult::Overrode);

            ASSERT_TRUE(move(reg, e));
            ASSERT_EQ(reg.GetArchetypeManager()->GetEntityRecord(e)->archetype->GetColumnMeta().trackedColumnCount, 0u);
            EXPECT_EQ(std::as_const(reg).GetComponent<TrackedPos>(e)->x, 4.0f);
            EXPECT_FALSE(reg.IsEnabled<Timer>(e));   // absent, or still off
        }
    };
    const Health h{};
    expectMoves([&](Registry& reg, Entity e) { return reg.AddComponent<Health>(e, h); });
    expectMoves([&](Registry& reg, Entity e) { return reg.AddComponentByID(e, Astra::TypeID<Health>::Value(), &h, sizeof(h)); });
    expectMoves([&](Registry& reg, Entity e) { return reg.RemoveComponent<Position>(e); });
}

// No state on either side: every value survives add, remove and swap-remove, and a
// state column that a move ADDS starts fresh (enabled, added == now).
TEST(FastPathCarry, StatelessMovesKeepValuesAndNewStateColumnsStartFresh)
{
    Registry reg;
    std::vector<Entity> es;
    for (int i = 0; i < 6; ++i)
        es.push_back(reg.CreateEntityWith(Position{float(i), 0, 0}, Velocity{float(i), 0, 0}, Name{std::to_string(i)}));

    ASSERT_TRUE(reg.AddComponent<Health>(es[1], Health{11, 20}));
    ASSERT_TRUE(reg.RemoveComponent<Velocity>(es[2]));
    reg.DestroyEntity(es[0]);

    for (int i = 1; i < 6; ++i)
    {
        EXPECT_EQ(reg.GetComponent<Position>(es[i])->x, float(i));
        EXPECT_EQ(reg.GetComponent<Name>(es[i])->value, std::to_string(i));
        if (i != 2) { EXPECT_EQ(reg.GetComponent<Velocity>(es[i])->dx, float(i)); }
    }
    EXPECT_EQ(reg.GetComponent<Health>(es[1])->current, 11);
    EXPECT_FALSE(reg.HasComponent<Velocity>(es[2]));

    AdvanceTo(reg, 6);
    ASSERT_TRUE(reg.AddComponent<Timer>(es[3], Timer{}));
    ASSERT_TRUE(reg.AddComponent<TrackedPos>(es[4], TrackedPos{}));
    EXPECT_TRUE(reg.IsEnabled<Timer>(es[3]));
    EXPECT_EQ(TicksOf<TrackedPos>(reg, es[4]).added, 6u);
    EXPECT_EQ(TicksOf<TrackedPos>(reg, es[4]).changed, 6u);
    ExpectDisabledBookkeeping(reg);
}

// ---------------------------------------------------------------------------
// By-id add without a source value
// ---------------------------------------------------------------------------

// A null source default-constructs the component, as the Sparse by-id add does, for a
// trivially copyable, a copyable and a move-only type. Each row is a reused one, so bytes
// of the entity that left it must not show through.
TEST(ByIdAddNullData, DefaultConstructsTheComponent)
{
    const int trackedBefore = Tracked::s_live;
    {
        Registry reg;
        auto components = reg.GetComponentRegistry();
        components->RegisterComponents<Health, Name, Tracked, PosS>();

        const Entity old = reg.CreateEntityWith(Position{1, 0, 0});
        reg.AddComponent<Health>(old, Health{3, 4, 5.0f});
        ASSERT_TRUE(reg.RemoveComponent<Health>(old));

        const Entity e = reg.CreateEntityWith(Position{2, 0, 0});
        ASSERT_TRUE(reg.AddComponentByID(e, Astra::TypeID<Health>::Value(), nullptr, sizeof(Health)));
        EXPECT_EQ(*reg.GetComponent<Health>(e), (Health{100, 100, 0.0f}));
        ASSERT_TRUE(reg.AddComponentByID(e, Astra::TypeID<Name>::Value(), nullptr, sizeof(Name)));
        EXPECT_EQ(reg.GetComponent<Name>(e)->value, "");
        ASSERT_TRUE(reg.AddComponentByID(e, Astra::TypeID<Tracked>::Value(), nullptr, sizeof(Tracked)));
        EXPECT_EQ(reg.GetComponent<Tracked>(e)->value, 0);
        EXPECT_EQ(Tracked::s_live, trackedBefore + 1);
        ASSERT_TRUE(reg.AddComponentByID(e, Astra::TypeID<PosS>::Value(), nullptr, sizeof(PosS)));
        EXPECT_EQ(*reg.GetComponent<PosS>(e), PosS{});
        EXPECT_EQ(reg.GetComponent<Position>(e)->x, 2.0f);

        Entity batch[2] = { reg.CreateEntity(), reg.CreateEntity() };
        EXPECT_EQ(reg.AddComponentsByID(batch, Astra::TypeID<Health>::Value(), nullptr, sizeof(Health)), 2u);
        EXPECT_EQ(reg.GetComponent<Health>(batch[1])->max, 100);

        // A wrong size is still refused.
        EXPECT_FALSE(reg.AddComponentByID(old, Astra::TypeID<Health>::Value(), nullptr, 0));
    }
    EXPECT_EQ(Tracked::s_live, trackedBefore);
}
