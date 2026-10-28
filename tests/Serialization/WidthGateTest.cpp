// Format v7 header widths (lane step 1, Task 4): reserved[0..2] record the saving
// build's entity/version/tag bits and ReadHeader refuses a foreign-width archive.
// Written against kBuildEntityWidths so it holds at 32/8 and after the 64/32 flip.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>
#include <gtest/gtest.h>
#include "../TestComponents.hpp"
#include "../Support/DiagnosticsTestGuards.hpp"
#include "../Support/StorageOverride.hpp"
#include "Astra/Core/Log.hpp"
#include "Astra/Registry/Registry.hpp"

namespace
{
    using namespace Astra::Test;

    struct Capture { int errors = 0; std::string message; };

    void CapturingSink(const Astra::LogRecord& r, void* user) noexcept
    {
        auto* c = static_cast<Capture*>(user);
        if (r.level == Astra::LogLevel::Error) { c->errors++; c->message = std::string(r.message); }
    }

    std::shared_ptr<Astra::ComponentRegistry> MakeCreg()
    {
        auto creg = std::make_shared<Astra::ComponentRegistry>();
        creg->RegisterComponent<Position>();
        return creg;
    }

    std::vector<std::byte> SaveOne()
    {
        Astra::Registry reg(MakeCreg(), Astra::Registry::Config{});
        const Astra::Entity e = reg.CreateEntity<Position>();
        reg.GetComponent<Position>(e)->x = 3.0f;
        auto saved = reg.Save();
        EXPECT_TRUE(saved.IsOk());
        return saved.IsOk() ? *saved.GetValue() : std::vector<std::byte>{};
    }

    Astra::Result<std::unique_ptr<Astra::Registry>, Astra::SerializationError> LoadBytes(std::span<const std::byte> bytes)
    {
        return Astra::Registry::Load(bytes, MakeCreg());
    }

    void Patch(std::vector<std::byte>& b, size_t reservedIndex, uint8_t value)
    {
        b[offsetof(Astra::BinaryHeader, reserved) + reservedIndex] = static_cast<std::byte>(value);
    }

    std::string Expected(unsigned se, unsigned sv, unsigned st)
    {
        const auto w = Astra::kBuildEntityWidths;
        return "Astra: archive entity widths " + std::to_string(se) + "/" + std::to_string(sv) + "/" + std::to_string(st)
             + " do not match this build's " + std::to_string(w.entity) + "/" + std::to_string(w.version) + "/" + std::to_string(w.tag)
             + "; binary archives do not migrate across entity widths";
    }

    struct LevelGuard
    {
        LevelGuard() { Astra::SetLogLevel(Astra::LogLevel::Trace); }
        ~LevelGuard() { Astra::SetLogLevel(Astra::LogLevel::Info); }
    };
}

TEST(WidthGate, SameBinaryV7Loads)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    const auto bytes = SaveOne();
    ASSERT_GE(bytes.size(), sizeof(Astra::BinaryHeader));
    Astra::BinaryHeader h;
    std::memcpy(&h, bytes.data(), sizeof(h));
    EXPECT_EQ(h.version, 7u);
    EXPECT_EQ(h.EntityBits(), Astra::kBuildEntityWidths.entity);
    EXPECT_EQ(h.VersionBits(), Astra::kBuildEntityWidths.version);
    EXPECT_EQ(h.TagBits(), Astra::kBuildEntityWidths.tag);
    const auto w = h.ArchiveWidths();
    EXPECT_EQ(w.entity, Astra::kBuildEntityWidths.entity);
    EXPECT_EQ(w.version, Astra::kBuildEntityWidths.version);
    EXPECT_EQ(w.tag, Astra::kBuildEntityWidths.tag);
    EXPECT_TRUE(LoadBytes(bytes).IsOk());
}

TEST(WidthGate, ForeignV7IsRefused)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    auto bytes = SaveOne();
    const uint8_t foreign = Astra::kBuildEntityWidths.entity == 64 ? 32 : 64;
    Patch(bytes, 0, foreign);

    Capture cap;
    Astra::Testing::ScopedLogSink guard(&CapturingSink, &cap);
    LevelGuard level;
    auto loaded = LoadBytes(bytes);
    ASSERT_TRUE(loaded.IsErr());
    EXPECT_EQ(*loaded.GetError(), Astra::SerializationError::EntityWidthMismatch);
    EXPECT_EQ(cap.errors, 1);
    EXPECT_EQ(cap.message, Expected(foreign, Astra::kBuildEntityWidths.version, Astra::kBuildEntityWidths.tag));
}

TEST(WidthGate, ForeignTagIsRefused)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    auto bytes = SaveOne();
    Patch(bytes, 2, 8);
    auto loaded = LoadBytes(bytes);
    ASSERT_TRUE(loaded.IsErr());
    EXPECT_EQ(*loaded.GetError(), Astra::SerializationError::EntityWidthMismatch);
}

TEST(WidthGate, TruncatedHeaderIsNotWidthError)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    const auto bytes = SaveOne();
    ASSERT_GT(bytes.size(), 20u);
    auto loaded = LoadBytes(std::span<const std::byte>(bytes.data(), 20));
    ASSERT_TRUE(loaded.IsErr());
    EXPECT_NE(*loaded.GetError(), Astra::SerializationError::EntityWidthMismatch);
}
