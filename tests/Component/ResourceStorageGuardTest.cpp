#include <gtest/gtest.h>
#include <Astra/Astra.hpp>
#include <memory>
#include "../Support/RawDescriptors.hpp"
#include "../Support/StorageOverride.hpp"

namespace { struct GuardRes { int v = 7; }; }

// The typed resource API on its ordinary path; the two tests after it take a cold id and
// the one id that names no resource.
TEST(ResourceStorageGuard, SetAndGetRoundTripsOnNormalPath)
{
    Astra::Registry reg;
    reg.SetResource(GuardRes{42});
    auto* r = reg.GetResource<GuardRes>();
    ASSERT_NE(r, nullptr);
    EXPECT_EQ(r->v, 42);
}

// A resource at a cold id is stored, found, replaced, saved, loaded and removed like one
// at a hot id.
TEST(ResourceStorageGuard, ColdRawIdIsStoredAndFound)
{
    using Astra::Test::Position;
    constexpr Astra::ComponentID kCold = 1000;
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    auto creg = std::make_shared<Astra::ComponentRegistry>();
    ASSERT_EQ(Astra::TestSupport::InstallRaw(*creg, {7, kCold, 5000}), 3u);
    Astra::Registry reg(creg);
    const Position first{1, 2, 3};
    const Position second{4, 5, 6};
    ASSERT_TRUE(reg.SetResourceByID(7, &first, sizeof(first)));
    ASSERT_TRUE(reg.SetResourceByID(kCold, &first, sizeof(first)));
    auto* stored = static_cast<Position*>(reg.GetResourceByID(kCold));
    ASSERT_NE(stored, nullptr);
    EXPECT_EQ(*stored, first);
    ASSERT_TRUE(reg.SetResourceByID(kCold, &second, sizeof(second)));
    EXPECT_EQ(reg.GetResourceByID(kCold), stored);
    EXPECT_EQ(*stored, second);
    EXPECT_EQ(reg.GetResourceByHash(Astra::TestSupport::RawDescriptor(kCold).hash), stored);
    EXPECT_EQ(reg.GetResourceByID(5000), nullptr);   // registered, never set
    EXPECT_EQ(reg.GetResourceByID(6000), nullptr);   // nothing at all in its page

    auto saved = reg.Save();
    ASSERT_TRUE(saved.IsOk());
    auto loaded = Astra::Registry::Load(*saved.GetValue(), creg);
    ASSERT_TRUE(loaded.IsOk());
    const auto* restored = static_cast<const Position*>((**loaded.GetValue()).GetResourceByID(kCold));
    ASSERT_NE(restored, nullptr);
    EXPECT_EQ(*restored, second);

    // Removing the hot one moves the cold one's entry; it must still be found by id.
    EXPECT_TRUE(reg.RemoveResourceByID(7));
    EXPECT_EQ(reg.GetResourceByID(kCold), stored);
    EXPECT_TRUE(reg.RemoveResourceByID(kCold));
    EXPECT_EQ(reg.GetResourceByID(kCold), nullptr);
    EXPECT_FALSE(reg.RemoveResourceByID(kCold));
}

TEST(ResourceStorageGuard, InvalidIdIsRefused)
{
    Astra::Registry reg;
    const GuardRes value{1};
    EXPECT_FALSE(reg.SetResourceByID(Astra::INVALID_COMPONENT, &value, sizeof(value)));
    EXPECT_EQ(reg.GetResourceByID(Astra::INVALID_COMPONENT), nullptr);
    EXPECT_FALSE(reg.RemoveResourceByID(Astra::INVALID_COMPONENT));
}

namespace { struct alignas(2 * Astra::CACHE_LINE_SIZE) OverAlignedRes { float v[4]; }; }  // > CACHE_LINE_SIZE on every target

// Regression guard for the over-aligned-resource descriptor fix: since
// ComponentRegistry::RegisterComponent<T>() refuses an over-aligned component
// (Task 3's all-config guard), GetComponentDescriptor(id) can legitimately
// return nullptr here - a caller-reachable condition, not a broken invariant.
// ResourceStorage::Set/Emplace must treat a null descriptor as a graceful
// failure (return nullptr, resource stays absent) in ALL configs, rather than
// relying on an ASTRA_ASSERT that Release/Dist compile out - which would have
// fallen through to allocate storage and mark the slot valid with a null
// descriptor, leaking the (heap, since 2x cache line > SBO) allocation on teardown
// (Clear/Remove both gate destruction+free on slot.descriptor).
TEST(ResourceStorageGuard, SetResourceOnOverAlignedTypeReturnsNullNotSet)
{
    Astra::Registry reg;

    OverAlignedRes* r = reg.SetResource(OverAlignedRes{});
    EXPECT_EQ(r, nullptr);
    EXPECT_FALSE(reg.HasResource<OverAlignedRes>());
    EXPECT_EQ(reg.GetResource<OverAlignedRes>(), nullptr);
}
