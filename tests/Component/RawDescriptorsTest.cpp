// The raw-descriptor helpers install descriptors at chosen ids without minting a
// TypeID; later tests reach ids the shared test types never get through them.

#include <gtest/gtest.h>
#include <cstring>
#include <Astra/Component/ComponentRegistry.hpp>
#include "../Support/RawDescriptors.hpp"
#include "../Support/StorageOverride.hpp"

TEST(RawDescriptors, InstallAtChosenIds)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    Astra::ComponentRegistry creg;

    EXPECT_EQ(Astra::TestSupport::InstallRaw(creg, {40, 7}), 2u);
    EXPECT_EQ(Astra::TestSupport::InstallRawRange(creg, 10, 12), 3u);
    EXPECT_EQ(Astra::TestSupport::InstallRaw(creg, {7}), 0u);   // same owner again: not a fresh install
    EXPECT_EQ(creg.Size(), 5u);

    const Astra::ComponentDescriptor* d = creg.GetComponentDescriptor(40);
    ASSERT_NE(d, nullptr);
    EXPECT_EQ(d->id, 40u);
    EXPECT_EQ(d->hash, Astra::TestSupport::RawDescriptor(40).hash);
    EXPECT_EQ(d->size, sizeof(Astra::Test::Position));
    EXPECT_EQ(creg.GetComponentDescriptor(8), nullptr);
}
