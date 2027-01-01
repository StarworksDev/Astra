// Makes every component type but Position and Velocity cold in this binary (AstraTestCold).
// Ids are handed out in order of first use, so a global environment uses up the hot ids
// before any test runs, under any shuffle. Nothing here or in the other sources of this
// binary may ask for a TypeID during static initialization.
#include <cstddef>
#include <utility>

#include <gtest/gtest.h>
#include <Astra/Astra.hpp>
#include "../../TestComponents.hpp"

namespace Astra::Test::ColdSetup
{
    template<std::size_t N> struct ColdFiller { int v; };

    template<std::size_t... I>
    void FillHotIds(ComponentID last, std::index_sequence<I...>)
    {
        // An array, not a fold: clang limits a fold expression to 256 arguments.
        constexpr ComponentID (*mint[])() = { &TypeID<ColdFiller<I>>::Value... };
        for (const auto next : mint)
        {
            if (last < kHotComponentThreshold - 1) last = next();
        }
    }

    class ColdEnvironment : public ::testing::Environment
    {
    public:
        void SetUp() override
        {
            // The two hot types come first, as an engine registers its own roster.
            const ComponentID position = TypeID<Position>::Value();
            const ComponentID velocity = TypeID<Velocity>::Value();
            ASSERT_LT(position, kHotComponentThreshold);
            ASSERT_LT(velocity, kHotComponentThreshold);
            FillHotIds(velocity, std::make_index_sequence<kHotComponentThreshold>{});
            ASSERT_GE(TypeID<Health>::Value(), kHotComponentThreshold);
        }
    };

    const auto* kColdEnv = ::testing::AddGlobalTestEnvironment(new ColdEnvironment);
}
