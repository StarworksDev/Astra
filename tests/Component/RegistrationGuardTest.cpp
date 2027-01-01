#include <gtest/gtest.h>
#include <Astra/Astra.hpp>
#include <array>
#include "../Support/DiagnosticsTestGuards.hpp"
#include "../TestComponents.hpp"

namespace
{
    // Its name hash is claimed by another name before it first asks for an id, so
    // TypeID<RefusedIdProbe>::Value() is INVALID_COMPONENT for the whole process.
    struct RefusedIdProbe
    {
        int v = 0;
        bool operator==(const RefusedIdProbe&) const = default;
    };

    Astra::AssertAction CountAndContinue(const Astra::AssertContext&, void* user) noexcept
    {
        ++*static_cast<int*>(user);
        return Astra::AssertAction::Continue;
    }
}

namespace { struct alignas(2 * Astra::CACHE_LINE_SIZE) OverAligned { float v[4]; }; }  // > CACHE_LINE_SIZE on every target

// The forceable arm of the over-alignment guard: ComponentRegistry must refuse
// (not silently accept) a component whose alignof() exceeds CACHE_LINE_SIZE,
// since chunk storage can only honor alignments up to CACHE_LINE_SIZE. Refusal
// is observable: no descriptor is installed, so GetComponentDescriptor(id) stays
// nullptr.
TEST(RegistrationGuard, OverAlignedComponentIsRefusedNotMisaligned)
{
    Astra::Registry reg;
    auto* creg = reg.GetComponentRegistry();

    creg->RegisterComponent<OverAligned>();

    Astra::ComponentID id = Astra::TypeID<OverAligned>::Value();
    const Astra::ComponentDescriptor* desc = creg->GetComponentDescriptor(id);
    EXPECT_EQ(desc, nullptr);
}

// INVALID_COMPONENT is the one id every typed path must still turn away: such a type
// has no slot in any id-indexed table, so a missing check writes out of bounds.
TEST(RegistrationGuard, TypeWithoutAnIdIsRefusedByEveryTypedPath)
{
    using Astra::Test::Position;
    int calls = 0;
    {
        Astra::Testing::ScopedAssertHandler guard(&CountAndContinue, &calls);
        (void)Astra::DefaultTypeContext().GetOrAssignComponentID(Astra::TypeID<RefusedIdProbe>::Hash(), "TheHashOwner");
        ASSERT_EQ(Astra::TypeID<RefusedIdProbe>::Value(), Astra::INVALID_COMPONENT);

        Astra::Registry::Config cfg;
        cfg.AddUniversal<RefusedIdProbe>();
        EXPECT_TRUE(cfg.universal.empty());
    }

    // No assert may fire past this point: refusing is ordinary control flow.
    calls = 0;
    Astra::Testing::ScopedAssertHandler guard(&CountAndContinue, &calls);
    Astra::Registry reg;
    std::array<Astra::Entity, 1> es{reg.CreateEntityWith(Position{1, 2, 3})};
    const Astra::Entity e = es[0];
    auto* creg = reg.GetComponentRegistry();
    creg->RegisterComponent<RefusedIdProbe>();
    EXPECT_EQ(creg->GetComponentDescriptor(Astra::INVALID_COMPONENT), nullptr);

    (void)reg.AddComponent<RefusedIdProbe>(e, RefusedIdProbe{1});
    reg.AddComponents<RefusedIdProbe>(es, RefusedIdProbe{1});
    EXPECT_FALSE(reg.HasComponent<RefusedIdProbe>(e));
    EXPECT_EQ(reg.GetComponent<RefusedIdProbe>(e), nullptr);
    EXPECT_FALSE(reg.Modified<RefusedIdProbe>(e));
    EXPECT_FALSE(reg.IsChanged<RefusedIdProbe>(e, Astra::Tick{0}));
    EXPECT_FALSE(reg.IsAdded<RefusedIdProbe>(e, Astra::Tick{0}));
    EXPECT_FALSE(reg.SetIfNeq<RefusedIdProbe>(e, RefusedIdProbe{2}));
    EXPECT_FALSE(reg.RemoveComponent<RefusedIdProbe>(e));

    const RefusedIdProbe value{3};
    EXPECT_FALSE(reg.AddComponentByID(e, Astra::INVALID_COMPONENT, &value, sizeof(value)));
    EXPECT_FALSE(reg.RemoveComponentByID(e, Astra::INVALID_COMPONENT));
    EXPECT_FALSE(reg.SetEnabledByID(e, Astra::INVALID_COMPONENT, false));
    EXPECT_FALSE(reg.IsEnabledByID(e, Astra::INVALID_COMPONENT));

    EXPECT_EQ(reg.SetResource(RefusedIdProbe{4}), nullptr);
    EXPECT_EQ(reg.EmplaceResource<RefusedIdProbe>(), nullptr);
    EXPECT_FALSE(reg.HasResource<RefusedIdProbe>());
    EXPECT_EQ(reg.GetResource<RefusedIdProbe>(), nullptr);
    reg.RemoveResource<RefusedIdProbe>();

    EXPECT_EQ(calls, 0);
    ASSERT_NE(reg.GetComponent<Position>(e), nullptr);
    EXPECT_EQ(*reg.GetComponent<Position>(e), (Position{1, 2, 3}));

    // Creation in a registry with a universal type places each member on its own path. A
    // value with no column to go to is dropped with an assert; the rest of the pack stays.
    Astra::Registry::Config cfg;
    cfg.AddUniversal<Astra::Test::Health>();
    Astra::Registry withUniversal(cfg);
    withUniversal.EnableSignals(Astra::Signal::ComponentAdded);
    const Astra::Entity made = withUniversal.CreateEntityWith(Position{4, 5, 6}, RefusedIdProbe{5});
    ASSERT_NE(withUniversal.GetComponent<Position>(made), nullptr);
    EXPECT_EQ(*withUniversal.GetComponent<Position>(made), (Position{4, 5, 6}));
    EXPECT_FALSE(withUniversal.HasComponent<RefusedIdProbe>(made));
}
