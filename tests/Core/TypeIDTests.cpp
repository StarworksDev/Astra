#include <gtest/gtest.h>
#include <Astra/Core/TypeID.hpp>
#include <iostream>
#include <set>

#include "../Support/DiagnosticsTestGuards.hpp"

namespace
{
    struct Position { float x, y, z; };
    struct Velocity { float dx, dy, dz; };
    struct Health { int current, max; };
    struct Transform { float matrix[16]; };
    
    namespace Game
    {
        struct Player { int id; };
        struct Enemy { int health; };
    }
    
    template<typename T>
    struct TemplatedComponent { T value; };
}

class TypeIDTests : public ::testing::Test
{
protected:
    void SetUp() override {}
    void TearDown() override {}
};

TEST_F(TypeIDTests, RuntimeIDsAreUnique)
{
    using namespace Astra;
    
    auto posId = TypeID<Position>::Value();
    auto velId = TypeID<Velocity>::Value();
    auto healthId = TypeID<Health>::Value();
    
    EXPECT_NE(posId, velId);
    EXPECT_NE(posId, healthId);
    EXPECT_NE(velId, healthId);
    
    // Same type should always return same ID
    EXPECT_EQ(TypeID<Position>::Value(), posId);
    EXPECT_EQ(TypeID<Position>::Value(), TypeID<Position>::Value());
}

TEST_F(TypeIDTests, TypeNamesAreExtracted)
{
    using namespace Astra;
    
    auto posName = TypeID<Position>::Name();
    auto velName = TypeID<Velocity>::Name();
    
    // Names should contain the type name (exact format varies by compiler)
    EXPECT_NE(posName.find("Position"), std::string_view::npos) 
        << "Position name: " << posName;
    EXPECT_NE(velName.find("Velocity"), std::string_view::npos)
        << "Velocity name: " << velName;
    
    // Different types should have different names
    EXPECT_NE(posName, velName);
}

TEST_F(TypeIDTests, NamespacedTypesWork)
{
    using namespace Astra;
    
    auto playerName = TypeID<Game::Player>::Name();
    auto enemyName = TypeID<Game::Enemy>::Name();
    
    // Should include namespace info
    EXPECT_NE(playerName.find("Player"), std::string_view::npos)
        << "Player name: " << playerName;
    EXPECT_NE(enemyName.find("Enemy"), std::string_view::npos)
        << "Enemy name: " << enemyName;
    
    // Should be different
    EXPECT_NE(playerName, enemyName);
}

TEST_F(TypeIDTests, TemplatedTypesWork)
{
    using namespace Astra;
    
    auto intName = TypeID<TemplatedComponent<int>>::Name();
    auto floatName = TypeID<TemplatedComponent<float>>::Name();
    
    // Should include template info
    EXPECT_NE(intName.find("TemplatedComponent"), std::string_view::npos)
        << "Int template name: " << intName;
    EXPECT_NE(floatName.find("TemplatedComponent"), std::string_view::npos)
        << "Float template name: " << floatName;
    
    // Different template parameters should give different names
    EXPECT_NE(intName, floatName);
}

// GCC's __PRETTY_FUNCTION__ appends "; std::string_view = ..." after T; the
// extracted name must be T alone on every compiler.
TEST_F(TypeIDTests, NameIsTheTypeAlone)
{
    using namespace Astra;

    constexpr std::string_view player = TypeID<Game::Player>::Name();
    EXPECT_EQ(player.find(';'), std::string_view::npos) << player;
    EXPECT_TRUE(player.ends_with("Game::Player")) << player;

    constexpr std::string_view templated = TypeID<TemplatedComponent<int>>::Name();
    EXPECT_EQ(templated.find(';'), std::string_view::npos) << templated;
    EXPECT_TRUE(templated.ends_with("TemplatedComponent<int>")) << templated;

    EXPECT_EQ(Detail::FindTopLevelSemicolon("Foo; std::string_view = std::basic_string_view<char>"), 3u);
    EXPECT_EQ(Detail::FindTopLevelSemicolon("A<B<';'>>; tail"), 9u);
    EXPECT_EQ(Detail::FindTopLevelSemicolon("A<int>"), 6u);
}

TEST_F(TypeIDTests, HashesAreStable)
{
    using namespace Astra;
    
    // Hashes should be compile-time constants
    constexpr uint64_t posHash1 = TypeID<Position>::Hash();
    constexpr uint64_t posHash2 = TypeID<Position>::Hash();
    
    EXPECT_EQ(posHash1, posHash2);
    
    // Same type should always produce same hash
    EXPECT_EQ(TypeID<Position>::Hash(), TypeID<Position>::Hash());
}

TEST_F(TypeIDTests, HashesAreUnique)
{
    using namespace Astra;
    
    // Collect hashes from various types
    std::set<uint64_t> hashes;
    
    hashes.insert(TypeID<Position>::Hash());
    hashes.insert(TypeID<Velocity>::Hash());
    hashes.insert(TypeID<Health>::Hash());
    hashes.insert(TypeID<Transform>::Hash());
    hashes.insert(TypeID<Game::Player>::Hash());
    hashes.insert(TypeID<Game::Enemy>::Hash());
    hashes.insert(TypeID<TemplatedComponent<int>>::Hash());
    hashes.insert(TypeID<TemplatedComponent<float>>::Hash());
    hashes.insert(TypeID<TemplatedComponent<double>>::Hash());
    
    // All hashes should be unique (no collisions)
    EXPECT_EQ(hashes.size(), 9u) << "Hash collision detected!";
}

TEST_F(TypeIDTests, HashCheckWorks)
{
    using namespace Astra;
    
    uint64_t posHash = TypeID<Position>::Hash();
    uint64_t velHash = TypeID<Velocity>::Hash();
    
    EXPECT_TRUE(TypeID<Position>::HasHash(posHash));
    EXPECT_FALSE(TypeID<Position>::HasHash(velHash));
    EXPECT_TRUE(TypeID<Velocity>::HasHash(velHash));
    EXPECT_FALSE(TypeID<Velocity>::HasHash(posHash));
}

TEST_F(TypeIDTests, XXHashProducesExpectedValues)
{
    using namespace Astra::Detail::XXHash;
    
    // Test vectors from XXHash specification
    // These ensure our implementation matches the reference
    
    // Empty string
    constexpr uint64_t emptyHash = XXHash64("", 0, 0);
    EXPECT_EQ(emptyHash, 0xEF46DB3751D8E999ULL);
    
    // Single character
    constexpr uint64_t aHash = XXHash64("a", 1, 0);
    EXPECT_EQ(aHash, 0xD24EC4F1A98C6E5BULL);
    
    // Known string
    constexpr uint64_t helloHash = XXHash64("Hello", 5, 0);
    EXPECT_NE(helloHash, 0u); // Just verify it produces something
    
    // With different seeds
    constexpr uint64_t seed1 = XXHash64("test", 4, 1);
    constexpr uint64_t seed2 = XXHash64("test", 4, 2);
    EXPECT_NE(seed1, seed2);
}

TEST_F(TypeIDTests, CompileTimeConstexpr)
{
    using namespace Astra;
    
    // These should all be compile-time evaluable
    constexpr std::string_view name = TypeID<Position>::Name();
    constexpr uint64_t hash = TypeID<Position>::Hash();
    constexpr bool hasHash = TypeID<Position>::HasHash(hash);
    
    // Use them to ensure they're actually evaluated
    static_assert(hash != 0);
    static_assert(hasHash);
    static_assert(!name.empty());
}

namespace  // Theme E factory checks (local types; MakeTypeIdentity does NOT assign an id)
{
    struct Sz16 { char data[16]; };
    struct EmptyTag {};
}

// The factory captures structural fields from T.
TEST(TypeIdentityFactory, CapturesStructuralFields)
{
    const auto a = Astra::MakeTypeIdentity<Sz16>();
    EXPECT_EQ(a.size, 16u);
    EXPECT_EQ(a.align, static_cast<uint32_t>(alignof(Sz16)));
    EXPECT_NE(a.flags & Astra::TIF_TriviallyCopyable, 0);

    const auto e = Astra::MakeTypeIdentity<EmptyTag>();
    EXPECT_NE(e.flags & Astra::TIF_Empty, 0);
    EXPECT_NE(e.size, 0u);  // sizeof is always >= 1, so "present" is detectable
}

// Wiring smoke test: distinct real types still get distinct ids (built-in types,
// no component registration).
TEST(TypeIdentityFactory, DistinctRealTypesStillGetDistinctIds)
{
    EXPECT_NE(Astra::TypeID<int>::Value(), Astra::TypeID<double>::Value());
}

#if defined(__cpp_rtti) || defined(_CPPRTTI)
namespace { struct LayoutA { int x; }; struct LayoutB { int x; }; }  // identical layout, distinct types
TEST(TypeIdentityFactory, RttiCatchesSameLayoutDistinctTypes)
{
    // Capture the refuse-path Error log; install ScopedAssertHandler(nullptr) so the
    // ENSURE routes through the sink instead of the default (potentially fatal) path.
    struct Capture { int errors = 0; };
    Capture cap;
    Astra::Testing::ScopedLogSink sink(
        [](const Astra::LogRecord& r, void* user) noexcept
        {
            if (r.level == Astra::LogLevel::Error) static_cast<Capture*>(user)->errors++;
        },
        &cap);
    Astra::Testing::ScopedAssertHandler handler(nullptr);

    Astra::TypeContext ctx;
    const auto id0 = ctx.GetOrAssignComponentID(9999, "Layout", Astra::MakeTypeIdentity<LayoutA>());
    ASSERT_NE(id0, Astra::INVALID_COMPONENT);
    // Same hash+name; structural fields are IDENTICAL (both {int x;}), so ONLY the RTTI
    // type_info cross-check can distinguish them -> the second is refused.
    const auto id1 = ctx.GetOrAssignComponentID(9999, "Layout", Astra::MakeTypeIdentity<LayoutB>());
    EXPECT_EQ(id1, Astra::INVALID_COMPONENT);
    EXPECT_GE(cap.errors, 1);
}

// The RTTI discriminator is a self-contained value (a hash of the mangled name),
// NOT a pointer into the resolving image -- so it survives that image's unload,
// which is the whole point of the field's redesign (a plugin DLL that first
// resolved a type used to leave a dangling type_info* here). It must still be
// stable per type and distinct for same-layout distinct types.
TEST(TypeIdentityFactory, RttiDiscriminatorIsStableSelfContainedValue)
{
    static_assert(std::is_same_v<decltype(Astra::TypeIdentity{}.rttiName), uint64_t>,
                  "discriminator must be an owned value, not a pointer that can dangle");
    const auto a1 = Astra::MakeTypeIdentity<LayoutA>();
    const auto a2 = Astra::MakeTypeIdentity<LayoutA>();
    const auto b  = Astra::MakeTypeIdentity<LayoutB>();
    EXPECT_NE(a1.rttiName, 0u);                 // present under RTTI
    EXPECT_EQ(a1.rttiName, a2.rttiName);         // stable across calls for the same type
    EXPECT_NE(a1.rttiName, b.rttiName);          // same layout {int x;}, distinct types -> distinct
}
#endif

// ---- Linux inventory 2026-10-01, finding I1 ----------------------------------
// GCC's __PRETTY_FUNCTION__ lists the function's OTHER bindings after T:
//   "... [with T = X; std::string_view = std::basic_string_view<char>]".
// The type name, and therefore every TypeHash, must stop at T. A named, non-template
// namespace type keeps the expected spelling identical on MSVC, Clang and GCC.
// Name()/Hash()/TypeNameInternal mint NO ComponentID.
namespace AstraTypeNameProbe
{
    struct Probe { int v; };
    template<typename T> struct Box { T v; };
}

// Compile-time pin: this is what fails the GCC build before the fix.
static_assert(Astra::Detail::TypeNameInternal<AstraTypeNameProbe::Probe>().find(';') == std::string_view::npos,
              "I1: a type name must not carry the compiler's trailing binding list");

TEST(TypeNameSpelling, NamespacedTypeIsTheBareQualifiedName)
{
    constexpr std::string_view name = Astra::TypeID<AstraTypeNameProbe::Probe>::Name();
    EXPECT_EQ(name, std::string_view("AstraTypeNameProbe::Probe"));
    EXPECT_EQ(Astra::TypeID<AstraTypeNameProbe::Probe>::Hash(),
              Astra::Detail::XXHash::XXHash64(std::string_view("AstraTypeNameProbe::Probe")));
}

namespace AstraTypeIDProbe
{
    struct NeverAsked { int v; };
    struct AskedOnce { int v; };
}

// Cached() must not claim an id Value() has not resolved: the typed fetches read "not a hot
// id" from it and only then ask Value(). It never resolves one itself.
TEST(TypeIDCached, IsInvalidUntilValueRunsThenAgreesWithIt)
{
    using Never = Astra::TypeID<AstraTypeIDProbe::NeverAsked>;
    using Once = Astra::TypeID<AstraTypeIDProbe::AskedOnce>;
    EXPECT_EQ(Never::Cached(), Astra::INVALID_COMPONENT);
    EXPECT_EQ(Never::Cached(), Astra::INVALID_COMPONENT);
    const Astra::ComponentID id = Once::Value();
    ASSERT_NE(id, Astra::INVALID_COMPONENT);
    EXPECT_EQ(Once::Cached(), id);
    EXPECT_EQ(Never::Cached(), Astra::INVALID_COMPONENT);
}

TEST(TypeNameSpelling, TemplateNameCarriesNoBindingList)
{
    // MSVC spells template arguments differently from GCC/Clang. That is spec s8.4 and out
    // of scope, so this test pins only the GCC binding-list tail.
    constexpr std::string_view name = Astra::TypeID<AstraTypeNameProbe::Box<int>>::Name();
    EXPECT_EQ(name.find(';'), std::string_view::npos) << name;
    EXPECT_NE(name.find("AstraTypeNameProbe::Box<"), std::string_view::npos) << name;
}
