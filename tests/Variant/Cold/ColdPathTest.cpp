// The cold component path end to end. In this binary only Position and Velocity are hot
// (ColdEnvironment.cpp); every other type here has an id of kHotComponentThreshold or more.
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <Astra/Astra.hpp>
#include <Astra/Archetype/Archetype.hpp>
#include <Astra/Commands/CommandBuffer.hpp>
#include <Astra/Debug/Inspector.hpp>
#include "../../Support/DiagnosticsTestGuards.hpp"
#include "../../TestComponents.hpp"

namespace
{
    using Astra::Test::EnTag;
    using Astra::Test::Health;
    using Astra::Test::Hierarchy;
    using Astra::Test::Name;
    using Astra::Test::PosS;
    using Astra::Test::Position;
    using Astra::Test::Timer;
    using Astra::Test::TrackedPos;
    using Astra::Test::Transform;
    using Astra::Test::Velocity;

    bool ArchetypeHasCold(Astra::Registry& reg, Astra::Entity e)
    {
        return reg.GetArchetypeManager()->GetEntityRecord(e)->archetype->GetMask().HasCold();
    }

    const Astra::Debug::StoreInfo* FindStore(const Astra::Debug::InspectorSnapshot& snap, Astra::ComponentID id)
    {
        for (const auto& s : snap.components)
            if (s.id == id) return &s;
        return nullptr;
    }

    template<typename View>
    std::size_t Count(View&& view)
    {
        std::size_t n = 0;
        view.ForEach([&](auto&&...) { ++n; });
        return n;
    }
}

TEST(ColdEnv, SplitIsFixed)
{
    EXPECT_LT(Astra::TypeID<Position>::Value(), Astra::kHotComponentThreshold);
    EXPECT_LT(Astra::TypeID<Velocity>::Value(), Astra::kHotComponentThreshold);
    EXPECT_GE(Astra::TypeID<Health>::Value(), Astra::kHotComponentThreshold);
}

TEST(ColdPath, AddGetRemove)
{
    Astra::Registry reg;
    const Astra::Entity e = reg.CreateEntity<Position>();
    EXPECT_FALSE(ArchetypeHasCold(reg, e));
    ASSERT_TRUE(reg.AddComponent(e, Health{7, 9}));
    ASSERT_TRUE(ArchetypeHasCold(reg, e));
    Transform t;
    t.matrix[3] = 42.0f;
    ASSERT_TRUE(reg.AddComponent(e, std::move(t)));

    ASSERT_NE(reg.GetComponent<Health>(e), nullptr);
    EXPECT_EQ(*reg.GetComponent<Health>(e), Health(7, 9));
    ASSERT_NE(reg.GetComponent<Transform>(e), nullptr);
    EXPECT_EQ(reg.GetComponent<Transform>(e)->matrix[3], 42.0f);

    ASSERT_TRUE(reg.RemoveComponent<Health>(e));
    EXPECT_FALSE(reg.HasComponent<Health>(e));
    EXPECT_TRUE(ArchetypeHasCold(reg, e));   // Transform is still there
    EXPECT_EQ(reg.GetComponent<Transform>(e)->matrix[3], 42.0f);
    ASSERT_TRUE(reg.RemoveComponent<Transform>(e));
    EXPECT_FALSE(ArchetypeHasCold(reg, e));
    EXPECT_TRUE(reg.HasComponent<Position>(e));
}

TEST(ColdPath, ViewsMixHotAndCold)
{
    Astra::Registry reg;
    for (int i = 0; i < 1000; ++i)
    {
        const Astra::Entity e = reg.CreateEntityWith(Position{static_cast<float>(i), 0, 0});
        if (i % 2 == 0) { ASSERT_TRUE(reg.AddComponent(e, Health{i, 2000})); }
        if (i % 3 == 0) { ASSERT_TRUE(reg.AddComponent(e, Velocity{})); }
        if (i % 5 == 0) { ASSERT_TRUE(reg.AddComponent(e, Transform{})); }
    }

    std::size_t with = 0;
    reg.CreateView<Position, Health>().ForEach([&](Astra::Entity, Position& p, Health& h)
    {
        ++with;
        EXPECT_EQ(h.current, static_cast<int>(p.x));
        EXPECT_EQ(h.current % 2, 0);
    });
    EXPECT_EQ(with, 500u);

    std::size_t without = 0;
    reg.CreateView<Position, Astra::Not<Health>>().ForEach([&](Astra::Entity, Position& p)
    {
        ++without;
        EXPECT_EQ(static_cast<int>(p.x) % 2, 1);
    });
    EXPECT_EQ(without, 500u);

    // Of 0..999: 500 even, 334 multiples of 3, 167 of 6, 200 of 5, 100 of 10.
    EXPECT_EQ(Count(reg.CreateView<Position, Astra::Any<Health, Velocity>>()), 667u);
    EXPECT_EQ(Count(reg.CreateView<Position, Astra::OneOf<Health, Velocity>>()), 500u);
    EXPECT_EQ(Count(reg.CreateView<Position, Astra::Any<Health, Transform>>()), 600u);
    EXPECT_EQ(Count(reg.CreateView<Position, Astra::OneOf<Health, Transform>>()), 500u);
}

TEST(ColdPath, SparseAndUniversalCold)
{
    Astra::Registry::Config cfg;
    cfg.AddUniversal<Timer>();
    Astra::Registry reg(cfg);
    const Astra::ComponentID sparseId = Astra::TypeID<PosS>::Value();
    const Astra::ComponentID timerId = Astra::TypeID<Timer>::Value();
    ASSERT_GE(sparseId, Astra::kHotComponentThreshold);
    ASSERT_GE(timerId, Astra::kHotComponentThreshold);

    std::vector<Astra::Entity> es;
    for (int i = 0; i < 100; ++i)
    {
        const Astra::Entity e = reg.CreateEntityWith(Position{static_cast<float>(i), 0, 0});
        es.push_back(e);
        ASSERT_NE(reg.GetComponent<Timer>(e), nullptr);
        reg.GetComponent<Timer>(e)->duration = static_cast<float>(i);
        if (i % 2 == 0) { ASSERT_TRUE(reg.AddComponent(e, PosS{static_cast<float>(i), 1, 0})); }
    }
    EXPECT_NE(reg.GetComponentStorage()->FindUniversal(timerId), nullptr);
    EXPECT_FALSE(ArchetypeHasCold(reg, es[0]));   // neither store is part of the archetype

    std::size_t n = 0;
    reg.CreateView<Position, PosS, Timer>().ForEach([&](Astra::Entity, Position& p, PosS& s, Timer& t)
    {
        ++n;
        EXPECT_EQ(s, (PosS{p.x, 1, 0}));
        EXPECT_EQ(t.duration, p.x);
    });
    EXPECT_EQ(n, 50u);

    for (std::size_t i = 0; i < es.size(); i += 4) ASSERT_TRUE(reg.RemoveComponent<PosS>(es[i]));
    EXPECT_EQ(Count(reg.CreateView<Position, PosS>()), 25u);
    EXPECT_EQ(Count(reg.CreateView<Timer>()), 100u);
    EXPECT_EQ(reg.GetComponent<PosS>(es[0]), nullptr);
    ASSERT_NE(reg.GetComponent<PosS>(es[2]), nullptr);
    EXPECT_EQ(reg.GetComponent<PosS>(es[2])->x, 2.0f);
    EXPECT_EQ(reg.ValidateStorageInvariants(), "");
}

// The sparse set drives this walk, which skips the archetype test only when nothing is
// excluded. Here the excluded table type is a cold id, so it lies in the mask's spill.
TEST(ColdPath, SparseDrivenWalkTurnsAwayAColdExcludedType)
{
    Astra::Registry reg;
    ASSERT_GE(Astra::TypeID<PosS>::Value(), Astra::kHotComponentThreshold);
    ASSERT_GE(Astra::TypeID<Health>::Value(), Astra::kHotComponentThreshold);
    std::vector<Astra::Entity> plain;
    for (int i = 0; i < 10; ++i)
    {
        const Astra::Entity e = i % 2 == 0 ? reg.CreateEntityWith(Position{}) : reg.CreateEntityWith(Position{}, Health{});
        ASSERT_TRUE(reg.AddComponent(e, PosS{static_cast<float>(i), 0, 0}));
        if (i % 2 == 0) plain.push_back(e);
    }
    const Astra::Tick since = reg.CurrentTick();
    reg.AdvanceTick();
    std::vector<Astra::Entity> seen;
    reg.CreateView<PosS, Astra::Not<Health>>().ForEach([&](Astra::Entity e, PosS&) { seen.push_back(e); });
    EXPECT_EQ(seen, plain);
    EXPECT_TRUE(reg.IsChanged<PosS>(plain[0], since));   // the walk stamped the cold id's coarse version
    EXPECT_EQ(Count(reg.CreateView<PosS>()), 10u);
}

TEST(ColdPath, EnableableCold)
{
    Astra::Registry reg;
    std::vector<Astra::Entity> es;
    for (int i = 0; i < 100; ++i)
    {
        const Astra::Entity e = reg.CreateEntity<Position>();
        es.push_back(e);
        Hierarchy h;
        h.parent = static_cast<uint32_t>(i);
        ASSERT_TRUE(reg.AddComponent(e, std::move(h)));
        ASSERT_TRUE(reg.AddComponent(e, EnTag{}));
    }
    for (std::size_t i = 0; i < es.size(); i += 4) ASSERT_TRUE(reg.SetEnabled<Hierarchy>(es[i], false));
    for (std::size_t i = 0; i < es.size(); i += 5) ASSERT_TRUE(reg.SetEnabled<EnTag>(es[i], false));

    std::size_t n = 0;
    reg.CreateView<Position, Hierarchy>().ForEach([&](Astra::Entity, Position&, Hierarchy& h)
    {
        ++n;
        EXPECT_NE(h.parent % 4, 0u);
    });
    EXPECT_EQ(n, 75u);
    EXPECT_EQ(Count(reg.CreateView<Position, EnTag>()), 80u);
    EXPECT_EQ(Count(reg.CreateView<Position, Astra::IncludeDisabled<Hierarchy>>()), 100u);
    EXPECT_FALSE(reg.IsEnabled<Hierarchy>(es[4]));
    EXPECT_TRUE(reg.IsEnabled<Hierarchy>(es[5]));
    EXPECT_TRUE(reg.HasComponent<Hierarchy>(es[4]));

    // The bit moves with the row when the entity changes archetype.
    ASSERT_TRUE(reg.AddComponent(es[4], Health{}));
    EXPECT_FALSE(reg.IsEnabled<Hierarchy>(es[4]));
    ASSERT_TRUE(reg.SetEnabled<Hierarchy>(es[4], true));
    EXPECT_EQ(Count(reg.CreateView<Position, Hierarchy>()), 76u);
}

TEST(ColdPath, ChangeDetectionCold)
{
    Astra::Registry reg;
    std::vector<Astra::Entity> es;
    for (int i = 0; i < 10; ++i) es.push_back(reg.CreateEntity<Position>());

    const Astra::Tick beforeAdd = reg.CurrentTick();
    reg.AdvanceTick();
    for (const Astra::Entity e : es) ASSERT_TRUE(reg.AddComponent(e, TrackedPos{}));
    const Astra::Tick afterAdd = reg.CurrentTick();

    auto added = reg.CreateView<const TrackedPos, Astra::Added<TrackedPos>>();
    auto changed = reg.CreateView<const TrackedPos, Astra::Changed<TrackedPos>>();
    EXPECT_EQ(Count(added.Since(beforeAdd)), 10u);
    EXPECT_EQ(Count(added.Since(afterAdd)), 0u);
    EXPECT_EQ(Count(changed.Since(afterAdd)), 0u);

    reg.AdvanceTick();
    ASSERT_TRUE(reg.Modified<TrackedPos>(es[3]));
    std::vector<Astra::Entity> seen;
    changed.Since(afterAdd).ForEach([&](Astra::Entity e, const TrackedPos&) { seen.push_back(e); });
    EXPECT_EQ(seen, std::vector<Astra::Entity>{es[3]});
    EXPECT_EQ(Count(added.Since(afterAdd)), 0u);
    EXPECT_TRUE(reg.IsChanged<TrackedPos>(es[3], afterAdd));
    EXPECT_FALSE(reg.IsChanged<TrackedPos>(es[4], afterAdd));
}

// A non-const typed fetch is a write and a const one is not, for a cold column whose type
// tracks changes per entity (TrackedPos) and for one that does not (Health).
TEST(ColdPath, TypedFetchStampsAColdColumn)
{
    ASSERT_GE(Astra::TypeID<TrackedPos>::Value(), Astra::kHotComponentThreshold);
    Astra::Registry reg;
    const Astra::Registry& creg = reg;
    const Astra::Entity a = reg.CreateEntityWith(Health{1, 2}, TrackedPos{});
    const Astra::Entity b = reg.CreateEntityWith(Health{3, 4}, TrackedPos{});
    const Astra::Entity without = reg.CreateEntity<Position>();
    const Astra::Tick before = reg.CurrentTick();
    reg.AdvanceTick();

    ASSERT_NE(creg.GetComponent<Health>(b), nullptr);
    EXPECT_EQ(*creg.GetComponent<Health>(b), Health(3, 4));
    EXPECT_NE(creg.GetComponent<TrackedPos>(b), nullptr);
    EXPECT_FALSE(reg.IsChanged<Health>(b, before));
    EXPECT_FALSE(reg.IsChanged<TrackedPos>(b, before));

    ASSERT_NE(reg.GetComponent<Health>(b), nullptr);
    EXPECT_EQ(*reg.GetComponent<Health>(b), Health(3, 4));
    EXPECT_TRUE(reg.IsChanged<Health>(b, before));
    EXPECT_FALSE(reg.IsChanged<TrackedPos>(b, before));   // another column of the same chunk

    EXPECT_NE(reg.GetComponent<TrackedPos>(b), nullptr);
    EXPECT_TRUE(reg.IsChanged<TrackedPos>(b, before));
    EXPECT_FALSE(reg.IsChanged<TrackedPos>(a, before));   // another entity of the same chunk

    EXPECT_EQ(reg.GetComponent<Health>(without), nullptr);
    EXPECT_EQ(creg.GetComponent<Health>(without), nullptr);
    reg.DestroyEntity(b);
    EXPECT_EQ(reg.GetComponent<Health>(b), nullptr);
    EXPECT_EQ(creg.GetComponent<TrackedPos>(b), nullptr);
}

// The same for a cold component kept in a store: a sparse set (PosS) and a universal column
// (Timer).
TEST(ColdPath, TypedFetchStampsAColdStore)
{
    Astra::Registry::Config cfg;
    cfg.AddUniversal<Timer>();
    Astra::Registry reg(cfg);
    const Astra::Registry& creg = reg;
    const Astra::Entity e = reg.CreateEntity<Position>();
    const Astra::Entity without = reg.CreateEntity<Position>();
    ASSERT_TRUE(reg.AddComponent(e, PosS{5, 6, 7}));
    const Astra::Tick before = reg.CurrentTick();
    reg.AdvanceTick();

    ASSERT_NE(creg.GetComponent<PosS>(e), nullptr);
    EXPECT_NE(creg.GetComponent<Timer>(e), nullptr);
    EXPECT_FALSE(reg.IsChanged<PosS>(e, before));
    EXPECT_FALSE(reg.IsChanged<Timer>(e, before));

    ASSERT_NE(reg.GetComponent<PosS>(e), nullptr);
    EXPECT_EQ(*reg.GetComponent<PosS>(e), (PosS{5, 6, 7}));
    EXPECT_TRUE(reg.IsChanged<PosS>(e, before));
    EXPECT_FALSE(reg.IsChanged<Timer>(e, before));
    EXPECT_NE(reg.GetComponent<Timer>(e), nullptr);
    EXPECT_TRUE(reg.IsChanged<Timer>(e, before));

    EXPECT_TRUE(reg.HasComponent<PosS>(e));
    EXPECT_TRUE(reg.HasComponent<Timer>(e));
    EXPECT_FALSE(reg.HasComponent<PosS>(without));
    EXPECT_EQ(reg.GetComponent<PosS>(without), nullptr);
    reg.DestroyEntity(e);
    EXPECT_EQ(reg.GetComponent<Timer>(e), nullptr);
    EXPECT_FALSE(reg.HasComponent<Timer>(e));
}

TEST(ColdPath, CommandsCold)
{
    Astra::Registry reg;
    const Astra::Entity e = reg.CreateEntity<Position>();
    ASSERT_TRUE(reg.AddComponent(e, Transform{}));

    Astra::CommandBuffer cmd(&reg);
    cmd.AddComponent(e, Health{7, 9});
    cmd.AddComponent(e, PosS{1, 2, 3});
    cmd.AddComponent(e, Hierarchy{});
    cmd.SetEnabled<Hierarchy>(e, false);
    cmd.RemoveComponent<Transform>(e);
    EXPECT_FALSE(reg.HasComponent<Health>(e));
    ASSERT_TRUE(cmd.Execute().IsOk());

    ASSERT_NE(reg.GetComponent<Health>(e), nullptr);
    EXPECT_EQ(*reg.GetComponent<Health>(e), Health(7, 9));
    ASSERT_NE(reg.GetComponent<PosS>(e), nullptr);
    EXPECT_EQ(*reg.GetComponent<PosS>(e), (PosS{1, 2, 3}));
    EXPECT_TRUE(reg.HasComponent<Hierarchy>(e));
    EXPECT_FALSE(reg.IsEnabled<Hierarchy>(e));
    EXPECT_FALSE(reg.HasComponent<Transform>(e));

    cmd.RemoveComponent<PosS>(e);
    cmd.RemoveComponent<Health>(e);
    cmd.SetEnabled<Hierarchy>(e, true);
    ASSERT_TRUE(cmd.Execute().IsOk());
    EXPECT_FALSE(reg.HasComponent<PosS>(e));
    EXPECT_FALSE(reg.HasComponent<Health>(e));
    EXPECT_TRUE(reg.IsEnabled<Hierarchy>(e));
}

TEST(ColdPath, SaveLoadRoundTrip)
{
    Astra::Registry::Config cfg;
    cfg.AddUniversal<Timer>();
    Astra::Registry reg(cfg);

    std::vector<Astra::Entity> es;
    for (int i = 0; i < 200; ++i)
    {
        const Astra::Entity e = reg.CreateEntityWith(Position{static_cast<float>(i), 0, 0});
        es.push_back(e);
        ASSERT_TRUE(reg.AddComponent(e, Health{i, 500}));
        ASSERT_TRUE(reg.AddComponent(e, Name{"entity " + std::to_string(i)}));
        ASSERT_TRUE(reg.AddComponent(e, TrackedPos{static_cast<float>(i), 2, 0}));
        Hierarchy h;
        h.parent = static_cast<uint32_t>(i);
        ASSERT_TRUE(reg.AddComponent(e, std::move(h)));
        if (i % 2 == 0) { ASSERT_TRUE(reg.AddComponent(e, PosS{static_cast<float>(i), 1, 0})); }
        if (i % 3 == 0) { ASSERT_TRUE(reg.AddComponent(e, EnTag{})); }
        reg.GetComponent<Timer>(e)->duration = static_cast<float>(i);
        if (i % 4 == 0) { ASSERT_TRUE(reg.SetEnabled<Hierarchy>(e, false)); }
        if (i % 5 == 0) { ASSERT_TRUE(reg.SetEnabled<Timer>(e, false)); }
        if (i % 6 == 0) { ASSERT_TRUE(reg.SetEnabled<EnTag>(e, false)); }
    }

    for (const auto mode : {Astra::CompressionMode::None, Astra::CompressionMode::LZ4})
    {
        SCOPED_TRACE(static_cast<int>(mode));
        Astra::Registry::SaveConfig save;
        save.compressionMode = mode;
        auto saved = reg.Save(save);
        ASSERT_TRUE(saved.IsOk());

        auto creg = std::make_shared<Astra::ComponentRegistry>();
        creg->RegisterComponents<Position, Health, Name, TrackedPos, Hierarchy, PosS, EnTag, Timer>();
        auto loaded = Astra::Registry::Load(*saved.GetValue(), creg, cfg);
        ASSERT_TRUE(loaded.IsOk());
        Astra::Registry& back = **loaded.GetValue();
        EXPECT_EQ(back.ValidateStorageInvariants(), "");
        EXPECT_EQ(back.Size(), 200u);

        for (int i = 0; i < 200; ++i)
        {
            SCOPED_TRACE(i);
            const Astra::Entity e = es[i];
            const auto x = static_cast<float>(i);
            ASSERT_NE(back.GetComponent<Health>(e), nullptr);
            EXPECT_EQ(*back.GetComponent<Health>(e), Health(i, 500));
            ASSERT_NE(back.GetComponent<Name>(e), nullptr);
            EXPECT_EQ(back.GetComponent<Name>(e)->value, "entity " + std::to_string(i));
            ASSERT_NE(back.GetComponent<TrackedPos>(e), nullptr);
            EXPECT_EQ(*back.GetComponent<TrackedPos>(e), TrackedPos(x, 2, 0));
            ASSERT_NE(back.GetComponent<Hierarchy>(e), nullptr);
            EXPECT_EQ(back.GetComponent<Hierarchy>(e)->parent, static_cast<uint32_t>(i));
            EXPECT_EQ(back.IsEnabled<Hierarchy>(e), i % 4 != 0);
            ASSERT_EQ(back.HasComponent<PosS>(e), i % 2 == 0);
            if (i % 2 == 0) { EXPECT_EQ(*back.GetComponent<PosS>(e), (PosS{x, 1, 0})); }
            ASSERT_EQ(back.HasComponent<EnTag>(e), i % 3 == 0);
            EXPECT_EQ(back.IsEnabled<EnTag>(e), i % 3 == 0 && i % 6 != 0);
            ASSERT_NE(back.GetComponent<Timer>(e), nullptr);
            EXPECT_EQ(back.GetComponent<Timer>(e)->duration, x);
            EXPECT_EQ(back.IsEnabled<Timer>(e), i % 5 != 0);
        }

        const auto snap = Astra::Debug::Capture(back);
        const auto kind = [&](Astra::ComponentID id)
        {
            const auto* store = FindStore(snap, id);
            return store ? std::optional(store->kind) : std::nullopt;
        };
        EXPECT_EQ(kind(Astra::TypeID<Health>::Value()), Astra::StorageKind::Table);
        EXPECT_EQ(kind(Astra::TypeID<PosS>::Value()), Astra::StorageKind::Sparse);
        EXPECT_EQ(kind(Astra::TypeID<Timer>::Value()), Astra::StorageKind::Universal);
    }
}

TEST(ColdArchive, LegacyStampRefusesColdId)
{
    Astra::ComponentRegistry creg;
    creg.RegisterComponents<Health>();
    const Astra::ComponentID id = Astra::TypeID<Health>::Value();
    const auto* desc = creg.GetComponentDescriptor(id);
    ASSERT_NE(desc, nullptr);
    Astra::ComponentMask mask;
    mask.Set(id);

    Astra::ArchetypeChunkPool pool;
    Astra::Archetype arch(mask);
    arch.SetComponentPool(&pool);
    arch.Initialize({*desc});
    ASSERT_TRUE(arch.IsInitialized());

    // A record older than kArchetypeCountRecordVersion holds mask words, which have no bit
    // for a cold id.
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
    {
        std::vector<std::byte> buf;
        Astra::BinaryWriter writer(buf);
        arch.Serialize(writer);
        EXPECT_FALSE(writer.HasError());
    }
}

namespace
{
    struct ColdWrite1 : Astra::SystemTraits<Astra::Writes<Health>> { void operator()(Astra::Registry&) {} };
    struct ColdWrite2 : Astra::SystemTraits<Astra::Writes<Health>> { void operator()(Astra::Registry&) {} };

    struct Warnings { int count = 0; std::string last; };
    void WarningSink(const Astra::LogRecord& r, void* user) noexcept
    {
        if (r.level == Astra::LogLevel::Warn)
        {
            auto* w = static_cast<Warnings*>(user);
            ++w->count;
            w->last = std::string(r.message);
        }
    }
}

TEST(ColdPath, ColdIdsInSchedulerMasks)
{
    Warnings warnings;
    Astra::Testing::ScopedLogSink guard(&WarningSink, &warnings);
    Astra::SystemScheduler s;
    s.SetAmbiguityReporting(true);
    ASSERT_TRUE(s.AddSystem<ColdWrite1>().IsOk());
    ASSERT_TRUE(s.AddSystem<ColdWrite2>().IsOk());

    const auto& plan = s.GetExecutionPlan();
    ASSERT_EQ(plan.size(), 2u);   // not one group of two
    EXPECT_EQ(plan[0].size(), 1u);
    EXPECT_EQ(plan[1].size(), 1u);
    EXPECT_EQ(warnings.count, 1);
    const std::string expected = "component id " + std::to_string(Astra::TypeID<Health>::Value());
    EXPECT_NE(warnings.last.find(expected), std::string::npos) << warnings.last;
}

TEST(ColdPath, ColdResource)
{
    Astra::Registry reg;
    const Astra::ComponentID id = Astra::TypeID<Health>::Value();
    EXPECT_EQ(reg.GetResource<Health>(), nullptr);

    ASSERT_NE(reg.SetResource(Health{7, 9}), nullptr);
    ASSERT_NE(reg.GetResource<Health>(), nullptr);
    EXPECT_EQ(*reg.GetResource<Health>(), Health(7, 9));
    EXPECT_EQ(reg.GetResourceByID(id), reg.GetResource<Health>());

    ASSERT_NE(reg.SetResource(Health{3, 4}), nullptr);
    EXPECT_EQ(*reg.GetResource<Health>(), Health(3, 4));
    EXPECT_EQ(reg.GetResourceByID(id), reg.GetResource<Health>());

    reg.RemoveResource<Health>();
    EXPECT_FALSE(reg.HasResource<Health>());
    EXPECT_EQ(reg.GetResourceByID(id), nullptr);
}

TEST(ColdPath, InspectorCountsColdChurn)
{
    Astra::Registry reg;
    Astra::Debug::ChurnTracker churn(reg);
    const Astra::ComponentID id = Astra::TypeID<Health>::Value();
    std::vector<Astra::Entity> es;
    for (int i = 0; i < 10; ++i) es.push_back(reg.CreateEntity<Position>());

    for (const Astra::Entity e : es) ASSERT_TRUE(reg.AddComponent(e, Health{}));
    {
        const auto snap = Astra::Debug::Capture(reg, &churn);
        const auto* health = FindStore(snap, id);
        ASSERT_NE(health, nullptr);
        EXPECT_EQ(health->population, 10u);
        EXPECT_EQ(health->adds, 10u);
    }
    for (const Astra::Entity e : es) ASSERT_TRUE(reg.RemoveComponent<Health>(e));
    EXPECT_EQ(churn.Adds(id), 10u);
    EXPECT_EQ(churn.Removes(id), 10u);
}

namespace Astra::Test::ColdMany
{
    template<std::size_t N> struct ColdFiller2 { int v; };

    constexpr std::size_t kTypes = 300;

    template<std::size_t... I>
    void RegisterAll(ComponentRegistry& registry, std::index_sequence<I...>)
    {
        // An array, not a fold: clang limits a fold expression to 256 arguments.
        constexpr void (*registerType[])(ComponentRegistry&) = {
            +[](ComponentRegistry& r) { r.RegisterComponent<ColdFiller2<I>>(); }... };
        for (const auto next : registerType) next(registry);
    }

    // 40 of the 300 types, every seventh, so their ids span more than one cold page.
    template<std::size_t... I>
    Entity CreateWith(Registry& registry, std::index_sequence<I...>)
    {
        return registry.CreateEntityWith(ColdFiller2<I * 7>{static_cast<int>(I * 7)}...);
    }

    template<std::size_t... I>
    void ExpectValues(Registry& registry, Entity e, std::index_sequence<I...>)
    {
        const auto one = [&]<std::size_t N>()
        {
            EXPECT_GE(TypeID<ColdFiller2<N>>::Value(), kHotComponentThreshold) << N;
            const ColdFiller2<N>* c = registry.GetComponent<ColdFiller2<N>>(e);
            ASSERT_NE(c, nullptr) << N;
            EXPECT_EQ(c->v, static_cast<int>(N));
        };
        (one.template operator()<I * 7>(), ...);
    }
}

TEST(ColdPath, ManyColdTypes)
{
    namespace Many = Astra::Test::ColdMany;
    Astra::Registry reg;
    Many::RegisterAll(*reg.GetComponentRegistry(), std::make_index_sequence<Many::kTypes>{});

    constexpr auto used = std::make_index_sequence<40>{};
    const Astra::Entity e = Many::CreateWith(reg, used);
    Many::ExpectValues(reg, e, used);

    std::size_t n = 0;
    reg.CreateView<Many::ColdFiller2<0>, Many::ColdFiller2<140>, Many::ColdFiller2<273>>().ForEach(
        [&](Astra::Entity found, Many::ColdFiller2<0>& a, Many::ColdFiller2<140>& b, Many::ColdFiller2<273>& c)
        {
            ++n;
            EXPECT_EQ(found, e);
            EXPECT_EQ(a.v + b.v + c.v, 413);
        });
    EXPECT_EQ(n, 1u);

    reg.DestroyEntity(e);
    EXPECT_EQ(Count(reg.CreateView<Many::ColdFiller2<0>>()), 0u);
    EXPECT_EQ(reg.Size(), 0u);
}

// A dead handle misses on the cold fetch paths, and its slot's new occupant is untouched.
TEST(ColdPath, DeadHandlesMiss)
{
    Astra::Registry::Config cfg;
    cfg.AddUniversal<Name>();
    Astra::Registry reg(cfg);
    const auto make = [&]
    {
        const Astra::Entity e = reg.CreateEntityWith(Health{1, 2}, EnTag{});
        reg.AddComponent(e, PosS{1, 2, 3});
        return e;
    };
    const Astra::Entity stale = make();
    reg.DestroyEntity(stale);
    const Astra::Entity live = make();
    ASSERT_EQ(live.GetID(), stale.GetID());

    const Astra::Entity dead[] = { stale, Astra::Entity(live.GetID(), 0), Astra::Entity(live.GetID() + 1000, 1),
                                   Astra::Entity(live.GetID(), live.GetVersion() + (1u << 16)),
                                   Astra::Entity(Astra::Entity::MAX_SAFE_ID, 1), Astra::Entity{} };
    const Timer timer{};
    reg.GetComponentRegistry()->RegisterComponent<Timer>();
    const auto expectMiss = [&]<typename T>(std::type_identity<T>, Astra::Entity h)
    {
        EXPECT_EQ(std::as_const(reg).GetComponent<T>(h), nullptr);
        EXPECT_EQ(reg.GetComponent<T>(h), nullptr);
        EXPECT_FALSE(reg.HasComponent<T>(h));
        EXPECT_FALSE(reg.Modified<T>(h));
    };
    for (const Astra::Entity h : dead)
    {
        expectMiss(std::type_identity<Health>{}, h);
        expectMiss(std::type_identity<EnTag>{}, h);
        expectMiss(std::type_identity<PosS>{}, h);
        expectMiss(std::type_identity<Name>{}, h);
        EXPECT_FALSE(reg.SetIfNeq(h, Health{8, 8}));
        EXPECT_FALSE(reg.AddComponent(h, Timer{}));
        EXPECT_FALSE(reg.EmplaceComponent<Timer>(h));
        EXPECT_FALSE(reg.AddComponentByID(h, Astra::TypeID<Timer>::Value(), &timer, sizeof(timer)));
    }
    EXPECT_EQ(*reg.GetComponent<Health>(live), Health(1, 2));
    EXPECT_TRUE(reg.HasComponent<EnTag>(live));
    EXPECT_TRUE(reg.HasComponent<PosS>(live));
    EXPECT_NE(reg.GetComponent<Name>(live), nullptr);
    EXPECT_FALSE(reg.HasComponent<Timer>(live));
}

// Disabled bits, ticks and sparse presence of cold components follow the entity through
// each kind of move, and the tail entity that fills its row keeps its own.
TEST(ColdPath, MovesCarryColdState)
{
    Astra::Registry reg;
    reg.GetComponentRegistry()->RegisterComponent<Health>();
    while (reg.CurrentTick() < 3) reg.AdvanceTick();
    const Astra::Entity mover = reg.CreateEntityWith(Position{}, Velocity{}, Timer{}, TrackedPos{});
    const Astra::Tick born = reg.CurrentTick();
    reg.AdvanceTick();
    const Astra::Entity tail = reg.CreateEntityWith(Position{}, Velocity{}, Timer{}, TrackedPos{});
    ASSERT_TRUE(reg.SetEnabled<Timer>(mover, false));
    ASSERT_TRUE(reg.AddComponent(mover, PosS{7, 8, 9}));
    reg.AdvanceTick();

    const auto check = [&](const char* move)
    {
        SCOPED_TRACE(move);
        EXPECT_FALSE(reg.IsEnabled<Timer>(mover));
        EXPECT_TRUE(reg.IsEnabled<Timer>(tail));
        EXPECT_FALSE(reg.IsAdded<TrackedPos>(mover, born));
        EXPECT_TRUE(reg.IsAdded<TrackedPos>(tail, born));
        EXPECT_FALSE(reg.IsAdded<TrackedPos>(tail, born + 1));
        EXPECT_TRUE(reg.HasComponent<PosS>(mover));
        EXPECT_FALSE(reg.HasComponent<PosS>(tail));
        const std::string report = reg.ValidateStorageInvariants();
        EXPECT_TRUE(report.empty()) << report;
    };
    ASSERT_TRUE(reg.AddComponent(mover, Health{}));
    check("typed add");
    ASSERT_TRUE(reg.RemoveComponent<Health>(mover));
    check("remove");
    const Health h{};
    ASSERT_TRUE(reg.AddComponentByID(mover, Astra::TypeID<Health>::Value(), &h, sizeof(h)));
    check("by-id add");
}

// Ticks are the only state here, and the component they belong to is cold.
TEST(ColdPath, MovesCarryTheTicksOfAColdComponent)
{
    Astra::Registry reg;
    while (reg.CurrentTick() < 3) reg.AdvanceTick();
    const Astra::Entity e = reg.CreateEntityWith(Position{}, TrackedPos{1, 2, 3});
    const Astra::Tick born = reg.CurrentTick();
    ASSERT_TRUE(reg.IsAdded<TrackedPos>(e, born - 1));
    reg.AdvanceTick();

    ASSERT_TRUE(reg.AddComponent(e, Velocity{}));
    EXPECT_FALSE(reg.IsAdded<TrackedPos>(e, born));
    EXPECT_TRUE(reg.IsAdded<TrackedPos>(e, born - 1));
    ASSERT_TRUE(reg.RemoveComponent<Velocity>(e));
    EXPECT_FALSE(reg.IsAdded<TrackedPos>(e, born));
    EXPECT_TRUE(reg.IsAdded<TrackedPos>(e, born - 1));
    const Velocity v{};
    ASSERT_TRUE(reg.AddComponentByID(e, Astra::TypeID<Velocity>::Value(), &v, sizeof(v)));
    EXPECT_FALSE(reg.IsAdded<TrackedPos>(e, born));
    EXPECT_TRUE(reg.IsAdded<TrackedPos>(e, born - 1));

    // The move that drops the component has no column to carry its ticks to.
    ASSERT_TRUE(reg.RemoveComponent<TrackedPos>(e));
    EXPECT_FALSE(reg.HasComponent<TrackedPos>(e));
    EXPECT_TRUE(reg.ValidateStorageInvariants().empty());
}
