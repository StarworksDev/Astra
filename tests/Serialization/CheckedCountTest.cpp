// Checked on-disk counts (lane step 1, Task 5, s3.3): record counts stay u32 on disk, so a
// count above UINT32_MAX fails the save with SizeMismatch instead of truncating.
#include <cstddef>
#include <cstdint>
#include <vector>
#include <gtest/gtest.h>
#include "Astra/Serialization/BinaryWriter.hpp"

namespace
{
    using Astra::BinaryWriter;
    using Astra::SerializationError;
}

TEST(CheckedCount, WriteCount32InRangeWritesFourBytes)
{
    std::vector<std::byte> buf;
    BinaryWriter w(buf, 256);
    w.SetChecksumEnabled(false);
    w.WriteCount32(static_cast<uint64_t>(UINT32_MAX));
    w.Flush();
    EXPECT_FALSE(w.HasError());
    ASSERT_EQ(buf.size(), 4u);
    for (std::byte b : buf) EXPECT_EQ(b, std::byte{0xFF});
}

TEST(CheckedCount, WriteCount32OverflowSetsSizeMismatch)
{
    std::vector<std::byte> buf;
    BinaryWriter w(buf, 256);
    w.SetChecksumEnabled(false);
    w.WriteCount32(UINT32_MAX + 1ull);
    w.Flush();
    EXPECT_TRUE(w.HasError());
    EXPECT_EQ(w.GetError(), SerializationError::SizeMismatch);
    EXPECT_EQ(buf.size(), 0u);
}

TEST(CheckedCount, FirstErrorWins)
{
    std::vector<std::byte> buf;
    BinaryWriter w(buf, 256);
    w.SetError(SerializationError::IOError);
    w.WriteCount32(UINT32_MAX + 1ull);
    EXPECT_EQ(w.GetError(), SerializationError::IOError);
}

// The v7 column/storage-entry framing serializes payloads into checksum-off SUB-writers.
// A count overflow inside one sets the SUB-writer's error; the call sites forward it with
// `if (sub.HasError()) writer.SetError(sub.GetError())`. Overflowing a real sub-writer needs
// 4 billion elements, so this test drives the forwarding seam directly: a sub-writer carrying
// an overflow error, forwarded into an outer writer, fails the outer writer, which then
// refuses all further writes (Registry::Save returns Err(writer.GetError()) on that state).
TEST(CheckedCount, SubWriterErrorPropagatesToOuterWriter)
{
    std::vector<std::byte> outerBuf;
    BinaryWriter outer(outerBuf, 256);
    outer.SetChecksumEnabled(false);

    std::vector<std::byte> subBuf;
    {
        BinaryWriter sub(subBuf, 256);
        sub.SetChecksumEnabled(false);
        sub.WriteCount32(UINT32_MAX + 1ull);
        sub.Flush();
        ASSERT_TRUE(sub.HasError());
        if (sub.HasError()) outer.SetError(sub.GetError());
    }
    EXPECT_TRUE(outer.HasError());
    EXPECT_EQ(outer.GetError(), SerializationError::SizeMismatch);

    // Poisoned: the block copy of the failed payload and later writes are no-ops.
    outer(static_cast<uint32_t>(7));
    outer.WriteBytes(subBuf.data(), subBuf.size());
    outer.Flush();
    EXPECT_EQ(outerBuf.size(), 0u);
}

TEST(CheckedCount, SetErrorNoneIsIgnored)
{
    std::vector<std::byte> buf;
    BinaryWriter w(buf, 256);
    w.SetError(SerializationError::None);
    EXPECT_FALSE(w.HasError());
}
