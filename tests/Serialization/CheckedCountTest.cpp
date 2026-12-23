// Checked on-disk counts (lane step 1, Task 5, s3.3): record counts stay u32 on disk, so a
// count above UINT32_MAX fails the save with SizeMismatch instead of truncating.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>
#include <gtest/gtest.h>
#include "../Support/StorageOverride.hpp"
#include "Astra/Registry/Registry.hpp"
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

// Block sizes are u32 on disk. A block above UINT32_MAX fails the write BEFORE any byte (the
// u64 frame prefix included) is emitted; the guard returns before `data` is read, so a 1-byte
// buffer with a lying size proves it without a 4 GiB allocation. Both public block writers,
// under LZ4 and under None (the raw frame also carries the two u32 sizes).
TEST(CheckedCount, CompressedBlockOverU32IsRefused)
{
    const std::byte one{0x5A};
    const uint64_t tooBig = uint64_t{UINT32_MAX} + 1;
    for (const auto mode : {Astra::CompressionMode::LZ4, Astra::CompressionMode::None})
    {
        BinaryWriter::Config cfg;
        cfg.compressionMode = mode;
        {
            std::vector<std::byte> buf;
            BinaryWriter w(buf, cfg, 256);
            w.WriteCompressedBlock(&one, static_cast<size_t>(tooBig));
            w.Flush();
            EXPECT_EQ(w.GetError(), SerializationError::SizeMismatch);
            EXPECT_EQ(buf.size(), 0u);
        }
        {
            std::vector<std::byte> buf;
            BinaryWriter w(buf, cfg, 256);
            w.WriteLengthPrefixedCompressedBlock(&one, static_cast<size_t>(tooBig));
            w.Flush();
            EXPECT_EQ(w.GetError(), SerializationError::SizeMismatch);
            EXPECT_EQ(buf.size(), 0u);
        }
    }
}

namespace
{
    // A component whose Serialize fails the WRITER it is given (a user Serialize is the only
    // producer of a sub-writer error inside a column or storage-entry payload).
    struct FailingWriteComponent
    {
        std::string name;   // non-trivially-copyable: the reader's POD and Serialize overloads would be ambiguous otherwise
        template<typename Archive>
        void Serialize(Archive& ar)
        {
            if constexpr (std::is_same_v<Archive, Astra::BinaryWriter>)
                ar.SetError(SerializationError::IOError);
            else
                ar(name);
        }
    };

    enum class Where { Table, Sparse, Universal };

    Astra::Result<std::vector<std::byte>, SerializationError> SaveFailing(Where where, Astra::CompressionMode mode)
    {
        Astra::TestSupport::ScopedDefaultTypeContext ctx;
        auto creg = std::make_shared<Astra::ComponentRegistry>();
        Astra::Registry::Config cfg;
        Astra::ComponentID id = 0;
        if (where == Where::Sparse)
            id = Astra::TestSupport::InstallWithStorage<FailingWriteComponent>(*creg, Astra::Storage::Sparse);
        else
            creg->RegisterComponents<FailingWriteComponent>();
        if (where == Where::Universal)
            cfg.AddUniversal<FailingWriteComponent>();
        Astra::Registry reg(creg, cfg);
        if (where == Where::Table)
        {
            reg.CreateEntity<FailingWriteComponent>();
        }
        else
        {
            const Astra::Entity e = reg.CreateEntity();
            if (where == Where::Sparse)
            {
                FailingWriteComponent c{};
                EXPECT_TRUE(reg.AddComponentByID(e, id, &c, sizeof(c)));
            }
            // Universal: every entity carries the column, so CreateEntity() alone puts a value in it.
        }
        Astra::Registry::SaveConfig sc;
        sc.compressionMode = mode;
        return reg.Save(sc);
    }
}

// The four sub-writer forwarding sites (Archetype column x {None, LZ4}, ComponentStorage entry
// x {None, LZ4}): a failing sub-writer must fail the whole Save with ITS error. Universal
// columns ride the same ComponentStorage sites; they are covered too.
TEST(CheckedCount, SubWriterErrorFailsSaveAtEveryForwardingSite)
{
    for (const auto where : {Where::Table, Where::Sparse, Where::Universal})
    {
        for (const auto mode : {Astra::CompressionMode::None, Astra::CompressionMode::LZ4})
        {
            auto saved = SaveFailing(where, mode);
            ASSERT_TRUE(saved.IsErr()) << "where=" << static_cast<int>(where) << " mode=" << static_cast<int>(mode);
            EXPECT_EQ(*saved.GetError(), SerializationError::IOError)
                << "where=" << static_cast<int>(where) << " mode=" << static_cast<int>(mode);
        }
    }
}

TEST(CheckedCount, SetErrorNoneIsIgnored)
{
    std::vector<std::byte> buf;
    BinaryWriter w(buf, 256);
    w.SetError(SerializationError::None);
    EXPECT_FALSE(w.HasError());
}
