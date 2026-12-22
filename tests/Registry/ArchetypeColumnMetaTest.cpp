// Per-archetype column metadata built from raw descriptors: the hot reverse index,
// the sorted columns as the cold id -> column table, and tag handling. Raw ids only;
// ids at or past the threshold are written relative to it.

#include <gtest/gtest.h>
#include <utility>
#include <vector>
#include <Astra/Archetype/ArchetypeChunkPool.hpp>
#include "../Support/RawDescriptors.hpp"

namespace
{
    using Astra::ArchetypeColumnMeta;
    using Astra::ComponentDescriptor;
    using Astra::ComponentID;
    using Astra::TestSupport::RawDescriptor;

    constexpr ComponentID H = Astra::kHotComponentThreshold;

    std::vector<ComponentDescriptor> Descriptors(std::initializer_list<ComponentID> ids)
    {
        std::vector<ComponentDescriptor> out;
        for (ComponentID id : ids)
            out.push_back(RawDescriptor(id));
        return out;
    }

    TEST(ArchetypeColumnMeta, HotOnlyHasNoColdSuffix)
    {
        const auto descs = Descriptors({3, 7, 100});
        const ArchetypeColumnMeta meta = ArchetypeColumnMeta::FromDescriptors(descs);
        EXPECT_EQ(meta.columnCount, 3u);
        EXPECT_EQ(meta.firstColdColumn, meta.columnCount);
        EXPECT_EQ(meta.columns.size(), 3u);
        EXPECT_EQ(meta.ColumnOf(3), 0);
        EXPECT_EQ(meta.ColumnOf(7), 1);
        EXPECT_EQ(meta.ColumnOf(100), 2);
        EXPECT_EQ(meta.ColumnOf(8), -1);
        EXPECT_EQ(meta.ColumnOf(H + 44), -1);
    }

    TEST(ArchetypeColumnMeta, ColdIdsBinarySearch)
    {
        const auto descs = Descriptors({3, H, ComponentID(H + 44), 4000, 65534});
        const ArchetypeColumnMeta meta = ArchetypeColumnMeta::FromDescriptors(descs);
        EXPECT_EQ(meta.firstColdColumn, 1u);
        EXPECT_EQ(meta.ColumnOf(3), 0);
        EXPECT_EQ(meta.ColumnOf(H), 1);
        EXPECT_EQ(meta.ColumnOf(H + 44), 2);
        EXPECT_EQ(meta.ColumnOf(4000), 3);
        EXPECT_EQ(meta.ColumnOf(65534), 4);
        EXPECT_EQ(meta.ColumnOf(H + 45), -1);
        EXPECT_EQ(meta.ColumnOf(5000), -1);
        EXPECT_EQ(meta.ColumnOf(Astra::INVALID_COMPONENT), -1);
        for (uint16_t c = 0; c < meta.columnCount; ++c)
            EXPECT_EQ(meta.ColumnOf(meta.columns[c].id), int(c)) << c;
    }

    TEST(ArchetypeColumnMeta, UnsortedInputSorted)
    {
        const auto descs = Descriptors({4000, 100, ComponentID(H + 1), 2});
        const ArchetypeColumnMeta meta = ArchetypeColumnMeta::FromDescriptors(descs);
        ASSERT_EQ(meta.columnCount, 4u);
        EXPECT_EQ(meta.columns[0].id, 2u);
        EXPECT_EQ(meta.columns[1].id, 100u);
        EXPECT_EQ(meta.columns[2].id, ComponentID(H + 1));
        EXPECT_EQ(meta.columns[3].id, 4000u);
        EXPECT_EQ(meta.firstColdColumn, 2u);
        EXPECT_EQ(meta.ColumnOf(4000), 3);
        EXPECT_EQ(meta.ColumnOf(2), 0);
        // Each column still points at its own descriptor after the sort.
        for (uint16_t c = 0; c < meta.columnCount; ++c)
            EXPECT_EQ(meta.columns[c].descriptor->id, meta.columns[c].id);
    }

    TEST(ArchetypeColumnMeta, NonEnableableTagHasNoColumn)
    {
        std::vector<ComponentDescriptor> descs = Descriptors({ComponentID(H + 44), ComponentID(H + 45), 5});
        descs[0].size = 0;
        descs[0].is_empty = true;
        descs[0].isEnableable = false;
        descs[1].size = 0;
        descs[1].is_empty = true;
        descs[1].isEnableable = true;
        const ArchetypeColumnMeta meta = ArchetypeColumnMeta::FromDescriptors(descs);
        EXPECT_EQ(meta.columnCount, 2u);
        EXPECT_EQ(meta.ColumnOf(H + 44), -1);
        const int bitOnly = meta.ColumnOf(H + 45);
        ASSERT_GE(bitOnly, 0);
        EXPECT_EQ(meta.columns[static_cast<size_t>(bitOnly)].stride, 0u);
        ASSERT_EQ(meta.enableableColumnCount, 1u);
        EXPECT_EQ(meta.enableableColumns[0], static_cast<uint16_t>(bitOnly));
    }

    TEST(ArchetypeColumnMeta, MoveKeepsLookups)
    {
        const auto descs = Descriptors({1, 9, ComponentID(H + 3), 1234});
        ArchetypeColumnMeta source = ArchetypeColumnMeta::FromDescriptors(descs);
        const ArchetypeColumnMeta moved(std::move(source));
        EXPECT_EQ(moved.columnCount, 4u);
        EXPECT_EQ(moved.ColumnOf(1), 0);
        EXPECT_EQ(moved.ColumnOf(9), 1);
        EXPECT_EQ(moved.ColumnOf(H + 3), 2);
        EXPECT_EQ(moved.ColumnOf(1234), 3);
        EXPECT_EQ(moved.ColumnOf(2), -1);
    }
}
