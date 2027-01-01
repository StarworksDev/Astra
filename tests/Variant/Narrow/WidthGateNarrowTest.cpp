// A 16/8 build refuses the checked-in v6 blob: v6 and older count as 32/8/0.
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <vector>
#include <gtest/gtest.h>
#include "../../TestComponents.hpp"
#include "../../Support/DiagnosticsTestGuards.hpp"
#include "Astra/Core/Log.hpp"
#include "Astra/Registry/Registry.hpp"

static_assert(Astra::Entity::ID_MASK == 0xFF && Astra::Entity::VERSION_MASK == 255);

#ifndef ASTRA_TEST_SOURCE_DIR
    #error "ASTRA_TEST_SOURCE_DIR must be defined by the build"
#endif

namespace
{
    struct Capture { int errors = 0; std::string message; };

    void CapturingSink(const Astra::LogRecord& r, void* user) noexcept
    {
        auto* c = static_cast<Capture*>(user);
        if (r.level == Astra::LogLevel::Error) { c->errors++; c->message = std::string(r.message); }
    }
}

TEST(WidthGate, V6ImpliesLegacyWidths)
{
    const auto path = std::filesystem::path(ASTRA_TEST_SOURCE_DIR) / "Variant" / "Legacy" / "data" / "v6_none.bin";
    std::ifstream in(path, std::ios::binary);
    std::vector<char> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    ASSERT_FALSE(raw.empty());
    std::vector<std::byte> blob(raw.size());
    std::memcpy(blob.data(), raw.data(), raw.size());

    Capture cap;
    Astra::Testing::ScopedLogSink guard(&CapturingSink, &cap);
    Astra::SetLogLevel(Astra::LogLevel::Trace);
    auto creg = std::make_shared<Astra::ComponentRegistry>();
    creg->RegisterComponent<Astra::Test::Position>();
    auto loaded = Astra::Registry::Load(std::span<const std::byte>(blob), creg);
    Astra::SetLogLevel(Astra::LogLevel::Info);
    ASSERT_TRUE(loaded.IsErr());
    EXPECT_EQ(*loaded.GetError(), Astra::SerializationError::EntityWidthMismatch);
    EXPECT_EQ(cap.errors, 1);
    EXPECT_NE(cap.message.find("32/8/0"), std::string::npos) << cap.message;
    EXPECT_NE(cap.message.find("16/8/0"), std::string::npos) << cap.message;
}
