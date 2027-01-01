#include <gtest/gtest.h>
#include "Astra/Component/ComponentModule.hpp"
#include "Astra/Component/ComponentRegistry.hpp"
#include "Astra/Core/TypeContext.hpp"
#include "Astra/Serialization/BinaryWriter.hpp"
#include "Astra/Serialization/BinaryReader.hpp"
#include "../TestComponents.hpp"
#include <string>
#include <vector>
#include <memory>
#include <chrono>
#include <atomic>
#include <thread>
#include "../Support/RawDescriptors.hpp"
#include "../Support/StorageOverride.hpp"

class ComponentRegistryTest : public ::testing::Test
{
protected:
    void SetUp() override {}
    void TearDown() override {}
};

// Use test components from shared header
using namespace Astra::Test;

// Test basic component registration
TEST_F(ComponentRegistryTest, BasicRegistration)
{
    Astra::ComponentRegistry registry;
    
    // Register a simple component
    registry.RegisterComponent<Position>();
    
    // Get component descriptor
    Astra::ComponentID id = Astra::TypeID<Position>::Value();
    const Astra::ComponentDescriptor* desc = registry.GetComponentDescriptor(id);
    
    ASSERT_NE(desc, nullptr);
    EXPECT_EQ(desc->id, id);
    EXPECT_EQ(desc->size, sizeof(Position));
    EXPECT_EQ(desc->alignment, alignof(Position));
    EXPECT_TRUE(desc->is_trivially_copyable);
    EXPECT_FALSE(desc->is_empty);
}

// Test registering multiple components at once
TEST_F(ComponentRegistryTest, MultipleRegistration)
{
    Astra::ComponentRegistry registry;
    
    // Register multiple components
    registry.RegisterComponents<Position, Velocity, Health>();
    
    // Verify all are registered
    EXPECT_NE(registry.GetComponentDescriptor(Astra::TypeID<Position>::Value()), nullptr);
    EXPECT_NE(registry.GetComponentDescriptor(Astra::TypeID<Velocity>::Value()), nullptr);
    EXPECT_NE(registry.GetComponentDescriptor(Astra::TypeID<Health>::Value()), nullptr);
}

// Test duplicate registration (should be idempotent)
TEST_F(ComponentRegistryTest, DuplicateRegistration)
{
    Astra::ComponentRegistry registry;
    
    // Register component twice
    registry.RegisterComponent<Position>();
    const Astra::ComponentDescriptor* desc1 = registry.GetComponentDescriptor(Astra::TypeID<Position>::Value());
    
    registry.RegisterComponent<Position>();
    const Astra::ComponentDescriptor* desc2 = registry.GetComponentDescriptor(Astra::TypeID<Position>::Value());
    
    // Should be the same descriptor
    EXPECT_EQ(desc1, desc2);
    EXPECT_EQ(desc1->id, desc2->id);
}

// Test component type traits
TEST_F(ComponentRegistryTest, ComponentTypeTraits)
{
    Astra::ComponentRegistry registry;
    
    // Register components with different traits
    registry.RegisterComponents<Position, Name, Player, RenderData>();
    
    // Position - trivially copyable
    {
        const auto* desc = registry.GetComponentDescriptor(Astra::TypeID<Position>::Value());
        ASSERT_NE(desc, nullptr);
        EXPECT_TRUE(desc->is_trivially_copyable);
        EXPECT_TRUE(desc->is_nothrow_move_constructible);
        EXPECT_TRUE(desc->is_nothrow_default_constructible);
        EXPECT_FALSE(desc->is_empty);
    }
    
    // Name - non-trivially copyable (has std::string)
    {
        const auto* desc = registry.GetComponentDescriptor(Astra::TypeID<Name>::Value());
        ASSERT_NE(desc, nullptr);
        EXPECT_FALSE(desc->is_trivially_copyable);
        EXPECT_TRUE(desc->is_nothrow_move_constructible);
        EXPECT_FALSE(desc->is_empty);
    }
    
    // Player - empty component
    {
        const auto* desc = registry.GetComponentDescriptor(Astra::TypeID<Player>::Value());
        ASSERT_NE(desc, nullptr);
        EXPECT_TRUE(desc->is_trivially_copyable);
        EXPECT_TRUE(desc->is_empty);
        EXPECT_EQ(desc->size, 0u);  // Empty components should report size 0 for optimization
    }
    
    // RenderData - special alignment
    {
        const auto* desc = registry.GetComponentDescriptor(Astra::TypeID<RenderData>::Value());
        ASSERT_NE(desc, nullptr);
        EXPECT_EQ(desc->alignment, 32u);
        EXPECT_TRUE(desc->is_trivially_copyable);
    }
}

// Test component operations through function pointers
TEST_F(ComponentRegistryTest, ComponentOperations)
{
    Astra::ComponentRegistry registry;
    registry.RegisterComponent<Health>();
    
    const auto* desc = registry.GetComponentDescriptor(Astra::TypeID<Health>::Value());
    ASSERT_NE(desc, nullptr);
    
    // Test default construction
    alignas(Health) char buffer1[sizeof(Health)];
    desc->defaultConstruct(buffer1);
    Health* health1 = reinterpret_cast<Health*>(buffer1);
    EXPECT_EQ(health1->current, 100);
    EXPECT_EQ(health1->max, 100);
    
    // Test copy construction
    alignas(Health) char buffer2[sizeof(Health)];
    health1->current = 50;
    desc->copyConstruct(buffer2, buffer1);
    Health* health2 = reinterpret_cast<Health*>(buffer2);
    EXPECT_EQ(health2->current, 50);
    EXPECT_EQ(health2->max, 100);
    
    // Test move construction
    alignas(Health) char buffer3[sizeof(Health)];
    desc->moveConstruct(buffer3, buffer1);
    Health* health3 = reinterpret_cast<Health*>(buffer3);
    EXPECT_EQ(health3->current, 50);
    
    // Test copy assignment
    health3->current = 75;
    desc->copyAssign(buffer2, buffer3);
    EXPECT_EQ(health2->current, 75);
    
    // Test move assignment
    health3->current = 25;
    desc->moveAssign(buffer2, buffer3);
    EXPECT_EQ(health2->current, 25);
    
    // Test destruction
    desc->destruct(buffer1);
    desc->destruct(buffer2);
    desc->destruct(buffer3);
}

// Test with non-trivially copyable component
TEST_F(ComponentRegistryTest, NonTriviallyCopyableOperations)
{
    Astra::ComponentRegistry registry;
    registry.RegisterComponent<Name>();
    
    const auto* desc = registry.GetComponentDescriptor(Astra::TypeID<Name>::Value());
    ASSERT_NE(desc, nullptr);
    EXPECT_FALSE(desc->is_trivially_copyable);
    
    // Test default construction
    alignas(Name) char buffer1[sizeof(Name)];
    desc->defaultConstruct(buffer1);
    Name* name1 = reinterpret_cast<Name*>(buffer1);
    EXPECT_TRUE(name1->value.empty());
    
    // Set a value
    name1->value = "Test Name";
    
    // Test copy construction
    alignas(Name) char buffer2[sizeof(Name)];
    desc->copyConstruct(buffer2, buffer1);
    Name* name2 = reinterpret_cast<Name*>(buffer2);
    EXPECT_EQ(name2->value, "Test Name");
    
    // Test move construction
    alignas(Name) char buffer3[sizeof(Name)];
    desc->moveConstruct(buffer3, buffer1);
    Name* name3 = reinterpret_cast<Name*>(buffer3);
    EXPECT_EQ(name3->value, "Test Name");
    // Note: name1->value is now in moved-from state
    
    // Test copy assignment
    name3->value = "Modified";
    desc->copyAssign(buffer2, buffer3);
    EXPECT_EQ(name2->value, "Modified");
    
    // Clean up - important for non-trivial types
    desc->destruct(buffer1);
    desc->destruct(buffer2);
    desc->destruct(buffer3);
}

// Test with move-only component
TEST_F(ComponentRegistryTest, MoveOnlyComponent)
{
    Astra::ComponentRegistry registry;
    registry.RegisterComponent<Resource>();
    
    const auto* desc = registry.GetComponentDescriptor(Astra::TypeID<Resource>::Value());
    ASSERT_NE(desc, nullptr);
    EXPECT_FALSE(desc->is_trivially_copyable);
    EXPECT_FALSE(desc->is_copy_constructible);
    
    // Verify copy operations are null for move-only type
    EXPECT_EQ(desc->copyConstruct, nullptr);
    EXPECT_EQ(desc->copyAssign, nullptr);
    
    // But move operations should be valid
    EXPECT_NE(desc->moveConstruct, nullptr);
    EXPECT_NE(desc->moveAssign, nullptr);
    
    // Test default construction
    alignas(Resource) char buffer1[sizeof(Resource)];
    desc->defaultConstruct(buffer1);
    Resource* res1 = reinterpret_cast<Resource*>(buffer1);
    ASSERT_NE(res1->data, nullptr);
    EXPECT_EQ(*res1->data, 0);  // Resource default constructor initializes to 0
    
    // Set a value before moving
    *res1->data = 42;
    
    // Test move construction
    alignas(Resource) char buffer2[sizeof(Resource)];
    desc->moveConstruct(buffer2, buffer1);
    Resource* res2 = reinterpret_cast<Resource*>(buffer2);
    ASSERT_NE(res2->data, nullptr);
    EXPECT_EQ(*res2->data, 42);  // Should have the moved value
    EXPECT_EQ(res1->data, nullptr); // Moved from
    
    // Test move assignment
    alignas(Resource) char buffer3[sizeof(Resource)];
    desc->defaultConstruct(buffer3);
    Resource* res3 = reinterpret_cast<Resource*>(buffer3);
    *res3->data = 100;
    
    desc->moveAssign(buffer2, buffer3);
    ASSERT_NE(res2->data, nullptr);
    EXPECT_EQ(*res2->data, 100);
    EXPECT_EQ(res3->data, nullptr); // Moved from
    
    // Clean up
    desc->destruct(buffer1);
    desc->destruct(buffer2);
    desc->destruct(buffer3);
}

// Test empty component registration
TEST_F(ComponentRegistryTest, EmptyComponent)
{
    Astra::ComponentRegistry registry;
    registry.RegisterComponent<Player>();
    
    const auto* desc = registry.GetComponentDescriptor(Astra::TypeID<Player>::Value());
    ASSERT_NE(desc, nullptr);
    EXPECT_TRUE(desc->is_empty);
    EXPECT_EQ(desc->size, 0u);  // Empty components should report size 0 for optimization
    EXPECT_EQ(desc->alignment, 1u);  // Empty components should have alignment of 1
    
    // Operations should still work
    alignas(Player) char buffer[sizeof(Player)];
    desc->defaultConstruct(buffer);
    desc->destruct(buffer);
}

// Test getting non-registered component
TEST_F(ComponentRegistryTest, NonRegisteredComponent)
{
    Astra::ComponentRegistry registry;
    
    // Try to get a non-registered component
    const auto* desc = registry.GetComponentDescriptor(Astra::TypeID<Position>::Value());
    EXPECT_EQ(desc, nullptr);
}

// Test registering many components
TEST_F(ComponentRegistryTest, ManyComponents)
{
    Astra::ComponentRegistry registry;
    
    // Define many component types
    struct Component1 { int a; };
    struct Component2 { float b; };
    struct Component3 { double c; };
    struct Component4 { char d[16]; };
    struct Component5 { long e; };
    struct Component6 { short f; };
    struct Component7 { bool g; };
    struct Component8 { int h[4]; };
    
    // Register all at once
    registry.RegisterComponents<
        Component1, Component2, Component3, Component4,
        Component5, Component6, Component7, Component8,
        Position, Velocity, Health, Name, Player
    >();
    
    // Verify all are registered
    EXPECT_NE(registry.GetComponentDescriptor(Astra::TypeID<Component1>::Value()), nullptr);
    EXPECT_NE(registry.GetComponentDescriptor(Astra::TypeID<Component8>::Value()), nullptr);
    EXPECT_NE(registry.GetComponentDescriptor(Astra::TypeID<Position>::Value()), nullptr);
    EXPECT_NE(registry.GetComponentDescriptor(Astra::TypeID<Name>::Value()), nullptr);
}

// Test component with arrays
TEST_F(ComponentRegistryTest, ComponentWithArrays)
{
    struct Transform
    {
        float matrix[16];
        float position[3];
        float rotation[4];
    };
    
    Astra::ComponentRegistry registry;
    registry.RegisterComponent<Transform>();
    
    const auto* desc = registry.GetComponentDescriptor(Astra::TypeID<Transform>::Value());
    ASSERT_NE(desc, nullptr);
    EXPECT_EQ(desc->size, sizeof(Transform));
    EXPECT_TRUE(desc->is_trivially_copyable);
    
    // Test operations
    alignas(Transform) char buffer1[sizeof(Transform)];
    desc->defaultConstruct(buffer1);
    Transform* t1 = reinterpret_cast<Transform*>(buffer1);
    
    // Set some values
    t1->matrix[0] = 1.0f;
    t1->position[0] = 10.0f;
    t1->rotation[0] = 0.5f;
    
    // Copy
    alignas(Transform) char buffer2[sizeof(Transform)];
    desc->copyConstruct(buffer2, buffer1);
    Transform* t2 = reinterpret_cast<Transform*>(buffer2);
    
    EXPECT_EQ(t2->matrix[0], 1.0f);
    EXPECT_EQ(t2->position[0], 10.0f);
    EXPECT_EQ(t2->rotation[0], 0.5f);
    
    desc->destruct(buffer1);
    desc->destruct(buffer2);
}

// Test component ID consistency
TEST_F(ComponentRegistryTest, ComponentIDConsistency)
{
    Astra::ComponentRegistry registry1;
    Astra::ComponentRegistry registry2;
    
    // Register in different order
    registry1.RegisterComponents<Position, Velocity, Health>();
    registry2.RegisterComponents<Health, Position, Velocity>();
    
    // IDs should be the same regardless of registration order
    auto posID1 = registry1.GetComponentDescriptor(Astra::TypeID<Position>::Value())->id;
    auto posID2 = registry2.GetComponentDescriptor(Astra::TypeID<Position>::Value())->id;
    EXPECT_EQ(posID1, posID2);
    
    auto velID1 = registry1.GetComponentDescriptor(Astra::TypeID<Velocity>::Value())->id;
    auto velID2 = registry2.GetComponentDescriptor(Astra::TypeID<Velocity>::Value())->id;
    EXPECT_EQ(velID1, velID2);
}

// Test function pointer validity
TEST_F(ComponentRegistryTest, FunctionPointerValidity)
{
    Astra::ComponentRegistry registry;
    registry.RegisterComponents<Position, Name, Resource>();
    
    // Check all function pointers are set
    for (auto id : {Astra::TypeID<Position>::Value(), 
                     Astra::TypeID<Name>::Value(),
                     Astra::TypeID<Resource>::Value()})
    {
        const auto* desc = registry.GetComponentDescriptor(id);
        ASSERT_NE(desc, nullptr);
        EXPECT_NE(desc->defaultConstruct, nullptr);
        EXPECT_NE(desc->destruct, nullptr);
        EXPECT_NE(desc->moveConstruct, nullptr);
        EXPECT_NE(desc->moveAssign, nullptr);
        
        // Copy operations should be set for copyable types
        if (id != Astra::TypeID<Resource>::Value()) // Resource is move-only
        {
            EXPECT_NE(desc->copyConstruct, nullptr);
            EXPECT_NE(desc->copyAssign, nullptr);
        }
        else
        {
            EXPECT_EQ(desc->copyConstruct, nullptr);
            EXPECT_EQ(desc->copyAssign, nullptr);
        }
    }
}

// Test edge case: component with reference member (should not compile)
// This is a compile-time test, so we comment it out
/*
TEST_F(ComponentRegistryTest, ComponentWithReference)
{
    struct BadComponent
    {
        int& ref;
    };
    
    Astra::ComponentRegistry registry;
    // This should not compile due to Component concept
    // registry.RegisterComponent<BadComponent>();
}
*/

// Test that empty RegisterComponents call is handled
TEST_F(ComponentRegistryTest, EmptyRegisterComponents)
{
    Astra::ComponentRegistry registry;
    
    // Should not crash or do anything
    registry.RegisterComponents<>();
    
    // Registry should still work
    registry.RegisterComponent<Position>();
    EXPECT_NE(registry.GetComponentDescriptor(Astra::TypeID<Position>::Value()), nullptr);
}

// Test component with union
TEST_F(ComponentRegistryTest, ComponentWithUnion)
{
    union UnionData
    {
        int i;
        float f;
        char c[4];
    };
    
    struct ComponentWithUnion
    {
        UnionData data;
        int type;
    };
    
    Astra::ComponentRegistry registry;
    registry.RegisterComponent<ComponentWithUnion>();
    
    const auto* desc = registry.GetComponentDescriptor(Astra::TypeID<ComponentWithUnion>::Value());
    ASSERT_NE(desc, nullptr);
    EXPECT_EQ(desc->size, sizeof(ComponentWithUnion));
    EXPECT_TRUE(desc->is_trivially_copyable);
}

// Test registration idempotency
TEST_F(ComponentRegistryTest, RegistrationIdempotency)
{
    struct TestComp1 { int x; };
    struct TestComp2 { float y; };
    struct TestComp3 { double z; };
    struct TestComp4 { char w[8]; };
    struct TestComp5 { long a; };
    struct TestComp6 { short b; };
    struct TestComp7 { bool c; };
    struct TestComp8 { int d[2]; };
    struct TestComp9 { float e[3]; };
    struct TestComp10 { double f[4]; };
    
    Astra::ComponentRegistry registry;
    
    // Register components multiple times (should be idempotent)
    for (int i = 0; i < 100; ++i)
    {
        registry.RegisterComponents<
            TestComp1, TestComp2, TestComp3, TestComp4, TestComp5,
            TestComp6, TestComp7, TestComp8, TestComp9, TestComp10
        >();
    }
    
    // Verify all are registered
    EXPECT_NE(registry.GetComponentDescriptor(Astra::TypeID<TestComp1>::Value()), nullptr);
    EXPECT_NE(registry.GetComponentDescriptor(Astra::TypeID<TestComp10>::Value()), nullptr);
}

// Test serialization metadata
TEST_F(ComponentRegistryTest, SerializationMetadata)
{
    Astra::ComponentRegistry registry;
    
    // Register a test component
    registry.RegisterComponent<Position>();
    
    Astra::ComponentID id = Astra::TypeID<Position>::Value();
    const Astra::ComponentDescriptor* desc = registry.GetComponentDescriptor(id);
    
    ASSERT_NE(desc, nullptr);
    
    // Check serialization metadata
    EXPECT_EQ(desc->hash, Astra::TypeID<Position>::Hash());
    EXPECT_NE(desc->name, nullptr);
    EXPECT_EQ(desc->version, 1u);  // Default version from SerializationTraits
    EXPECT_EQ(desc->minVersion, 1u);  // Default min version
    
    // Check serialization function pointers
    EXPECT_NE(desc->serialize, nullptr);
    EXPECT_NE(desc->deserialize, nullptr);
    EXPECT_NE(desc->serializeVersioned, nullptr);
    EXPECT_NE(desc->deserializeVersioned, nullptr);
    
    // Check hash lookup
    const Astra::ComponentDescriptor* descByHash = registry.GetComponentDescriptorByHash(desc->hash);
    EXPECT_EQ(descByHash, desc);
    
    // Check ID from hash
    auto idResult = registry.GetComponentIDFromHash(desc->hash);
    EXPECT_TRUE(idResult.IsOk());
    EXPECT_EQ(*idResult.GetValue(), id);
}

// Test serialization functions work correctly
TEST_F(ComponentRegistryTest, SerializationFunctions)
{
    Astra::ComponentRegistry registry;
    registry.RegisterComponent<Health>();
    
    const auto* desc = registry.GetComponentDescriptor(Astra::TypeID<Health>::Value());
    ASSERT_NE(desc, nullptr);
    
    // Create a health component
    Health health{75, 100};
    
    // Test basic serialization
    std::vector<std::byte> buffer;
    {
        Astra::BinaryWriter writer(buffer);
        desc->serialize(writer, &health);
    }
    
    // Test basic deserialization
    {
        Health readHealth{0, 0};
        Astra::BinaryReader reader(buffer);
        desc->deserialize(reader, &readHealth);
        
        EXPECT_EQ(readHealth.current, 75);
        EXPECT_EQ(readHealth.max, 100);
    }
    
    // Test versioned serialization
    buffer.clear();
    {
        Astra::BinaryWriter writer(buffer);
        desc->serializeVersioned(writer, &health);
    }
    
    // Test versioned deserialization
    {
        Health readHealth{0, 0};
        Astra::BinaryReader reader(buffer);
        bool success = desc->deserializeVersioned(reader, &readHealth);
        
        EXPECT_TRUE(success);
        EXPECT_EQ(readHealth.current, 75);
        EXPECT_EQ(readHealth.max, 100);
    }
}

// Test multiple component registration with serialization
TEST_F(ComponentRegistryTest, MultipleComponentSerialization)
{
    Astra::ComponentRegistry registry;
    registry.RegisterComponents<Position, Velocity, Health, Name>();
    
    // Verify all have serialization metadata
    for (auto id : {Astra::TypeID<Position>::Value(), 
                     Astra::TypeID<Velocity>::Value(),
                     Astra::TypeID<Health>::Value(),
                     Astra::TypeID<Name>::Value()})
    {
        const auto* desc = registry.GetComponentDescriptor(id);
        ASSERT_NE(desc, nullptr);
        
        EXPECT_NE(desc->hash, 0u);
        EXPECT_NE(desc->name, nullptr);
        EXPECT_NE(desc->serialize, nullptr);
        EXPECT_NE(desc->deserialize, nullptr);
        EXPECT_NE(desc->serializeVersioned, nullptr);
        EXPECT_NE(desc->deserializeVersioned, nullptr);
    }
    
    // Verify hash lookups work
    EXPECT_NE(registry.GetComponentDescriptorByHash(Astra::TypeID<Position>::Hash()), nullptr);
    EXPECT_NE(registry.GetComponentDescriptorByHash(Astra::TypeID<Name>::Hash()), nullptr);
    
    // Test unknown hash
    EXPECT_EQ(registry.GetComponentDescriptorByHash(0xDEADBEEF), nullptr);
    auto badResult = registry.GetComponentIDFromHash(0xDEADBEEF);
    EXPECT_TRUE(badResult.IsErr());
}

// Test component enumeration via Size() and ForEachComponent()
TEST_F(ComponentRegistryTest, ComponentEnumeration)
{
    Astra::ComponentRegistry registry;

    EXPECT_EQ(registry.Size(), 0u);

    registry.RegisterComponents<Position, Velocity, Health>();

    EXPECT_EQ(registry.Size(), 3u);

    // Each registered component has a descriptor
    EXPECT_NE(registry.GetComponentDescriptor(Astra::TypeID<Position>::Value()), nullptr);
    EXPECT_NE(registry.GetComponentDescriptor(Astra::TypeID<Velocity>::Value()), nullptr);
    EXPECT_NE(registry.GetComponentDescriptor(Astra::TypeID<Health>::Value()), nullptr);

    // ForEachComponent visits exactly the registered set
    size_t visited = 0;
    registry.ForEachComponent([&](Astra::ComponentID, const Astra::ComponentDescriptor&) { ++visited; });
    EXPECT_EQ(visited, 3u);
}

// Probe types at namespace scope to avoid MSVC concept/name issues with local structs
namespace Astra_Test_ReReg
{
    struct ReRegProbe { int v; };
    struct IdemProbe  { int v; };
    struct FreshProbe { int v; };
}

namespace
{
    // Same RAII guard as ComponentModuleTest.cpp (plan-review finding 3):
    // a failed ASSERT must not leak an installed slot into later tests --
    // OpenRefusesWithoutInstalledContext asserts a null slot as its
    // precondition. Duplicated 6 lines; anonymous namespace, no ODR issue.
    struct InstalledContext
    {
        InstalledContext()  { Astra::SetTypeContext(&Astra::DefaultTypeContext()); }
        ~InstalledContext() { Astra::SetTypeContext(nullptr); }
    };
}

TEST(ComponentRegistryReRegister, ModuleOverrideRebuildsDescriptor)
{
    InstalledContext ctx;
    auto registry = std::make_shared<Astra::ComponentRegistry>();
    registry->RegisterComponent<Astra_Test_ReReg::ReRegProbe>();
    const auto* before = registry->GetComponentDescriptor(Astra::TypeID<Astra_Test_ReReg::ReRegProbe>::Value());
    ASSERT_NE(before, nullptr);
    const auto id = before->id; const auto hash = before->hash;

    auto mod = Astra::ComponentModule::Open(registry, "ReRegTest");
    mod.Register<Astra_Test_ReReg::ReRegProbe>();     // the hot-reload rebind, RAII form
    const auto* after = registry->GetComponentDescriptor(id);
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(after->id, id);
    EXPECT_EQ(after->hash, hash);
    EXPECT_NE(after->defaultConstruct, nullptr);
    EXPECT_NE(after->destruct, nullptr);
}

TEST(ComponentRegistryReRegister, RegisterRemainsIdempotent)
{
    Astra::ComponentRegistry registry;                 // unchanged from today
    registry.RegisterComponent<Astra_Test_ReReg::IdemProbe>();
    const size_t count = registry.Size();
    registry.RegisterComponent<Astra_Test_ReReg::IdemProbe>();
    EXPECT_EQ(registry.Size(), count);
}

TEST(ComponentRegistryReRegister, ModuleRegisterOnFreshTypeActsAsRegister)
{
    InstalledContext ctx;
    auto registry = std::make_shared<Astra::ComponentRegistry>();
    auto mod = Astra::ComponentModule::Open(registry, "FreshTest");
    mod.Register<Astra_Test_ReReg::FreshProbe>();
    const auto* desc = registry->GetComponentDescriptor(Astra::TypeID<Astra_Test_ReReg::FreshProbe>::Value());
    ASSERT_NE(desc, nullptr);
    EXPECT_EQ(registry->Size(), 1u);
}

namespace Astra_Test_RegStability
{
    struct ProbeA { int v; };
    struct ProbeB { int v; };
    struct ProbeC { int v; };
    struct ProbeD { int v; };
}

// ==========================================================================
// Descriptor-pointer stability. GetComponentDescriptor() returns a pointer into the
// registry's per-id slots, which consumers cache. A slot never moves for the
// registry's life, hot or cold, so registering more types never moves it. (The slots
// once lived in a hash map whose rehash relocated them and dangled cached pointers ->
// a ResourceStorage teardown segfault.) DescriptorPointerSurvivesColdRegistration
// below does the same with a thousand raw ids.
// ==========================================================================
TEST(ComponentRegistryStability, DescriptorPointerStableAsMoreTypesRegister)
{
    Astra::ComponentRegistry registry;
    registry.RegisterComponent<Astra_Test_RegStability::ProbeA>();
    const auto* before = registry.GetComponentDescriptor(
        Astra::TypeID<Astra_Test_RegStability::ProbeA>::Value());
    ASSERT_NE(before, nullptr);

    registry.RegisterComponent<Astra_Test_RegStability::ProbeB>();
    registry.RegisterComponent<Astra_Test_RegStability::ProbeC>();
    registry.RegisterComponent<Astra_Test_RegStability::ProbeD>();

    EXPECT_EQ(registry.GetComponentDescriptor(
                  Astra::TypeID<Astra_Test_RegStability::ProbeA>::Value()),
              before)
        << "descriptor pointer for an early type moved after further registrations";
}

namespace
{
    // Empty (is_empty) tag with a lifetime-counting destructor. Unique name (Theme-E:
    // generic-named file-local component types hard-fail on collision). Empty Serialize
    // is required because RegisterComponentImpl odr-uses Serialize<T> for a
    // non-trivially-copyable type (a user dtor makes it non-trivially-copyable).
    struct ThemeFCountedTag
    {
        static inline int s_live = 0;
        ThemeFCountedTag() { ++s_live; }
        ~ThemeFCountedTag() { --s_live; }
        template<typename Archive> void Serialize(Archive&) {}
    };
    static_assert(std::is_empty_v<ThemeFCountedTag>, "ThemeFCountedTag must be empty (size 0 descriptor)");
}

// Theme F1: ComponentDescriptor::Destruct must be a no-op for a size==0 (tag) component,
// symmetric with DefaultConstruct.
TEST(ComponentDescriptorTagTest, DestructSkipsEmptyComponent)
{
    Astra::ComponentRegistry registry;
    registry.RegisterComponent<ThemeFCountedTag>();
    const Astra::ComponentDescriptor* desc =
        registry.GetComponentDescriptor(Astra::TypeID<ThemeFCountedTag>::Value());
    ASSERT_NE(desc, nullptr);
    ASSERT_EQ(desc->size, 0u);

    ThemeFCountedTag::s_live = 0;
    std::byte dummy{};
    desc->Destruct(&dummy);   // must NOT invoke ~ThemeFCountedTag() for a tag

    EXPECT_EQ(ThemeFCountedTag::s_live, 0);   // BUG: -1 (the dtor ran on non-object storage)
}

// ---------------------------------------------------------------------------
// UnregisterModuleRange -- module-unload safety valve.
//
// A descriptor's function pointers live in whichever module registered the type.
// When that module unloads they dangle, and the first-registration guard means
// nothing ever rebuilds them: a reloaded module's RegisterComponent<T> early-
// returns and the stale pointers survive until something calls one and faults.
//
// A real DLL unload cannot be staged in a unit test, so the unloading module's
// image range is simulated by the exact address of the descriptor's own
// defaultConstruct -- which is precisely what the production caller passes a
// range containing.
// ---------------------------------------------------------------------------

TEST_F(ComponentRegistryTest, UnregisterModuleRangeDropsDescriptorsOwnedByThatRange)
{
    Astra::ComponentRegistry registry;
    registry.RegisterComponent<Position>();

    const Astra::ComponentID id = Astra::TypeID<Position>::Value();
    const Astra::ComponentDescriptor* desc = registry.GetComponentDescriptor(id);
    ASSERT_NE(desc, nullptr);

    const auto fn = reinterpret_cast<uintptr_t>(desc->defaultConstruct);
    ASSERT_NE(fn, 0u);

    EXPECT_EQ(registry.UnregisterModuleRange(reinterpret_cast<const void*>(fn), 1), 1u);

    // The lookup now MISSES instead of handing back a callable pointer into what
    // would be freed code. Both accessors, because the by-hash path is the one
    // scene deserialization uses.
    EXPECT_EQ(registry.GetComponentDescriptor(id), nullptr);
    EXPECT_EQ(registry.GetComponentDescriptorByHash(Astra::TypeID<Position>::Hash()), nullptr);
}

TEST_F(ComponentRegistryTest, UnregisterModuleRangeLeavesOtherModulesAlone)
{
    Astra::ComponentRegistry registry;
    registry.RegisterComponent<Position>();

    const Astra::ComponentID id = Astra::TypeID<Position>::Value();
    ASSERT_NE(registry.GetComponentDescriptor(id), nullptr);

    // A range that cannot contain any real code. Unloading one module must not
    // disturb types owned by another -- otherwise a plugin unload would silently
    // strip the engine's own roster.
    EXPECT_EQ(registry.UnregisterModuleRange(reinterpret_cast<const void*>(uintptr_t{16}), 16), 0u);
    EXPECT_NE(registry.GetComponentDescriptor(id), nullptr);

    // Degenerate inputs are a no-op, not a wipe.
    EXPECT_EQ(registry.UnregisterModuleRange(nullptr, 128), 0u);
    EXPECT_EQ(registry.UnregisterModuleRange(reinterpret_cast<const void*>(uintptr_t{16}), 0), 0u);
    EXPECT_NE(registry.GetComponentDescriptor(id), nullptr);
}

TEST_F(ComponentRegistryTest, RegisterComponentRebuildsAfterUnregisterModuleRange)
{
    // THE regression. Without clearing the first-registration guard, the reloaded
    // module's RegisterComponent<T> early-returns and the dropped type can never
    // come back -- which is the half of the defect that makes it permanent rather
    // than transient.
    Astra::ComponentRegistry registry;
    registry.RegisterComponent<Position>();

    const Astra::ComponentID id = Astra::TypeID<Position>::Value();
    const Astra::ComponentDescriptor* before = registry.GetComponentDescriptor(id);
    ASSERT_NE(before, nullptr);
    const auto fn = reinterpret_cast<uintptr_t>(before->defaultConstruct);

    ASSERT_EQ(registry.UnregisterModuleRange(reinterpret_cast<const void*>(fn), 1), 1u);
    ASSERT_EQ(registry.GetComponentDescriptor(id), nullptr);

    registry.RegisterComponent<Position>();

    const Astra::ComponentDescriptor* after = registry.GetComponentDescriptor(id);
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(after->id, id);
    EXPECT_EQ(after->size, sizeof(Position));
    EXPECT_NE(after->defaultConstruct, nullptr);
    // And it is usable again, not merely present.
    EXPECT_EQ(registry.GetComponentDescriptorByHash(Astra::TypeID<Position>::Hash()), after);
}

// ==========================================================================
// Enableable-components (spec 2026-07-25 Task 1): trait detection + descriptor
// snapshot. File-scope (specializations cannot target function-local types).
// Compile-time only -- never registered, zero TypeIDs consumed.
// ==========================================================================
namespace EnableableTraitTestDetail
{
    struct MemberSpelled { static constexpr bool AstraEnableable = true; int v; };
    struct Plain         { int v; };
    struct SpecSpelled   { int v; };
}
template<> struct Astra::EnableableTraits<EnableableTraitTestDetail::SpecSpelled>
{
    static constexpr bool value = true;
};

TEST(EnableableTrait, DetectionCoversBothSpellingsAndNegative)
{
    using namespace Astra;
    using namespace EnableableTraitTestDetail;
    static_assert(IsEnableableV<MemberSpelled>);
    static_assert(IsEnableableV<SpecSpelled>);     // specialization escape hatch
    static_assert(!IsEnableableV<Plain>);
    static_assert(!IsEnableableV<int>);
    SUCCEED();
}

TEST(EnableableTrait, DescriptorSnapshotsTrait)
{
    // The two suite components Task 1 marks enableable (Hierarchy, Timer)
    // must snapshot true; an unmarked sibling (Position) stays false.
    Astra::ComponentRegistry registry;
    registry.RegisterComponents<Hierarchy, Timer, Position>();

    const auto* dHierarchy = registry.GetComponentDescriptor(Astra::TypeID<Hierarchy>::Value());
    const auto* dTimer = registry.GetComponentDescriptor(Astra::TypeID<Timer>::Value());
    const auto* dOff = registry.GetComponentDescriptor(Astra::TypeID<Position>::Value());
    ASSERT_NE(dHierarchy, nullptr);
    ASSERT_NE(dTimer, nullptr);
    ASSERT_NE(dOff, nullptr);

    EXPECT_TRUE(dHierarchy->isEnableable);
    EXPECT_TRUE(dTimer->isEnableable);
    EXPECT_FALSE(dOff->isEnableable);
}

// ---- Per-id slots: pointer stability, walk order, lock-free reads, counts ----------------

TEST(ComponentRegistry, SlotsArePointerStableAcrossInstalls)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    Astra::ComponentRegistry creg;
    ASSERT_EQ(Astra::TestSupport::InstallRaw(creg, {10}), 1u);
    const Astra::ComponentDescriptor* held = creg.GetComponentDescriptor(10);
    ASSERT_NE(held, nullptr);

    EXPECT_EQ(Astra::TestSupport::InstallRawRange(creg, 11, 110), 100u);

    EXPECT_EQ(creg.GetComponentDescriptor(10), held);
    EXPECT_STREQ(held->name, "raw");
    EXPECT_EQ(held->hash, Astra::TestSupport::RawDescriptor(10).hash);
}

TEST(ComponentRegistry, ForEachOrderUnchanged)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    Astra::ComponentRegistry creg;
    ASSERT_EQ(Astra::TestSupport::InstallRaw(creg, {40, 7, 90}), 3u);

    std::vector<Astra::ComponentID> visited;
    creg.ForEachComponent([&](Astra::ComponentID id, const Astra::ComponentDescriptor& d)
    {
        EXPECT_EQ(d.id, id);
        visited.push_back(id);
    });
    EXPECT_EQ(visited, (std::vector<Astra::ComponentID>{7, 40, 90}));
    EXPECT_EQ(creg.Size(), 3u);

    std::vector<Astra::ComponentDescriptor> all;
    creg.GetAllDescriptors(all);
    ASSERT_EQ(all.size(), 3u);
    EXPECT_EQ(all[0].id, 7u);
    EXPECT_EQ(all[1].id, 40u);
    EXPECT_EQ(all[2].id, 90u);
}

// Readers call GetComponentDescriptor without the registration lock while a writer
// installs new ids. A reader that sees a descriptor must see all of it.
TEST(ComponentRegistry, DescriptorReadRacesRegistration)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    auto creg = std::make_unique<Astra::ComponentRegistry>();
    // Hot ids, then cold ids: the writer publishes new cold pages while readers run.
    std::vector<Astra::ComponentID> ids;
    for (Astra::ComponentID id = 0; id <= 120; ++id)
        ids.push_back(id);
    for (Astra::ComponentID id = 1000; id <= 3000; ++id)
        ids.push_back(id);
    std::atomic<bool> done{false};
    std::atomic<uint32_t> mismatches{0};

    std::vector<std::thread> readers;
    for (int r = 0; r < 3; ++r)
    {
        readers.emplace_back([&]
        {
            while (!done.load(std::memory_order_acquire))
            {
                for (const Astra::ComponentID id : ids)
                {
                    const Astra::ComponentDescriptor* d = creg->GetComponentDescriptor(id);
                    if (d != nullptr && (d->id != id || d->hash != Astra::TestSupport::RawDescriptor(id).hash))
                        mismatches.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (const Astra::ComponentID id : ids)
        Astra::TestSupport::InstallRaw(*creg, {id});
    done.store(true, std::memory_order_release);
    for (auto& t : readers)
        t.join();

    EXPECT_EQ(mismatches.load(), 0u);
    EXPECT_EQ(creg->Size(), ids.size());
}

// Lookups by hash run without the registration lock while a writer installs enough
// types to grow the hash index several times. A reader must never look into a table the
// writer just replaced, and an entry it finds must lead to that type.
TEST(ComponentRegistry, HashLookupRacesRegistration)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    auto creg = std::make_unique<Astra::ComponentRegistry>();
    constexpr Astra::ComponentID kFirst = 1000;
    constexpr Astra::ComponentID kLast = 3999;
    constexpr int kReaders = 3;
    const auto hashOf = [](Astra::ComponentID id) { return Astra::TestSupport::RawDescriptor(id).hash; };
    std::atomic<int> started{0};
    std::atomic<bool> done{false};
    std::atomic<uint32_t> mismatches{0};

    std::vector<std::thread> readers;
    for (int r = 0; r < kReaders; ++r)
    {
        readers.emplace_back([&]
        {
            started.fetch_add(1, std::memory_order_acq_rel);
            while (!done.load(std::memory_order_acquire))
            {
                for (Astra::ComponentID id = kFirst; id <= kLast && !done.load(std::memory_order_relaxed); id += 7)
                {
                    const Astra::ComponentDescriptor* d = creg->GetComponentDescriptorByHash(hashOf(id));
                    if (d != nullptr && (d->id != id || d->hash != hashOf(id)))
                        mismatches.fetch_add(1, std::memory_order_relaxed);
                    const auto found = creg->GetComponentIDFromHash(hashOf(id));
                    if (found.IsOk() && *found.GetValue() != id)
                        mismatches.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    while (started.load(std::memory_order_acquire) < kReaders)
        std::this_thread::yield();
    const std::size_t installed = Astra::TestSupport::InstallRawRange(*creg, kFirst, kLast);
    done.store(true, std::memory_order_release);
    for (auto& t : readers)
        t.join();

    EXPECT_EQ(installed, std::size_t(kLast - kFirst) + 1);
    EXPECT_EQ(mismatches.load(), 0u);
    for (Astra::ComponentID id = kFirst; id <= kLast; ++id)
        ASSERT_EQ(creg->GetComponentDescriptorByHash(hashOf(id)), creg->GetComponentDescriptor(id)) << id;
}

// A cached descriptor pointer outlives any number of later registrations, for a hot id
// and for a cold one, across newly allocated cold pages.
TEST(ComponentRegistry, DescriptorPointerSurvivesColdRegistration)
{
    constexpr Astra::ComponentID kCold = Astra::kHotComponentThreshold + 44;
    constexpr Astra::ComponentID kMore = 1000;   // more than three pages past kCold
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    Astra::ComponentRegistry creg;
    ASSERT_EQ(Astra::TestSupport::InstallRaw(creg, {10, kCold}), 2u);
    const Astra::ComponentDescriptor* hot = creg.GetComponentDescriptor(10);
    const Astra::ComponentDescriptor* cold = creg.GetComponentDescriptor(kCold);
    ASSERT_NE(hot, nullptr);
    ASSERT_NE(cold, nullptr);
    const char* const hotName = hot->name;
    const char* const coldName = cold->name;

    ASSERT_EQ(Astra::TestSupport::InstallRawRange(creg, kCold + 1, kCold + kMore), std::size_t(kMore));

    EXPECT_EQ(creg.GetComponentDescriptor(10), hot);
    EXPECT_EQ(creg.GetComponentDescriptor(kCold), cold);
    EXPECT_EQ(hot->name, hotName);
    EXPECT_EQ(cold->name, coldName);
    EXPECT_STREQ(hot->name, "raw");
    EXPECT_STREQ(cold->name, "raw");
    EXPECT_EQ(hot->hash, Astra::TestSupport::RawDescriptor(10).hash);
    EXPECT_EQ(cold->hash, Astra::TestSupport::RawDescriptor(kCold).hash);
}

// Every id but INVALID_COMPONENT can be registered, up to the last one.
TEST(ComponentRegistry, ColdIdRegistersPastThreshold)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    Astra::ComponentRegistry creg;
    const Astra::ModuleToken me = Astra::Detail::CurrentModuleIdentity().token;
    constexpr Astra::ComponentID kLast = Astra::INVALID_COMPONENT - 1;
    for (const Astra::ComponentID id : {Astra::kHotComponentThreshold, kLast})
    {
        EXPECT_EQ(creg.InstallOwned(id, 1u, Astra::TestSupport::RawDescriptor(id), me), Astra::InstallResult::Installed) << id;
        const Astra::ComponentDescriptor* d = creg.GetComponentDescriptor(id);
        ASSERT_NE(d, nullptr) << id;
        EXPECT_EQ(d->id, id);
        EXPECT_EQ(creg.GetOwner(id), 1u) << id;
    }
    EXPECT_EQ(creg.InstallOwned(Astra::INVALID_COMPONENT, 1u, Astra::TestSupport::RawDescriptor(Astra::INVALID_COMPONENT), me),
              Astra::InstallResult::Refused);
    EXPECT_EQ(creg.GetComponentDescriptor(Astra::INVALID_COMPONENT), nullptr);
    EXPECT_EQ(creg.Size(), 2u);
}

TEST(ComponentRegistry, OverrideAndReleaseKeepCount)
{
    Astra::TestSupport::ScopedDefaultTypeContext ctx;
    Astra::ComponentRegistry creg;
    const Astra::ModuleToken me = Astra::Detail::CurrentModuleIdentity().token;

    EXPECT_EQ(creg.InstallOwned(7, 1u, Astra::TestSupport::RawDescriptor(7, "first"), me), Astra::InstallResult::Installed);
    EXPECT_EQ(creg.InstallOwned(7, 2u, Astra::TestSupport::RawDescriptor(7, "second"), me), Astra::InstallResult::Overrode);
    EXPECT_EQ(creg.Size(), 1u);
    EXPECT_EQ(creg.GetOwner(7), 2u);

    (void)creg.ReleaseModule(2u);
    EXPECT_EQ(creg.GetOwner(7), 1u);
    EXPECT_EQ(creg.Size(), 1u);
    ASSERT_NE(creg.GetComponentDescriptor(7), nullptr);
    EXPECT_STREQ(creg.GetComponentDescriptor(7)->name, "first");

    (void)creg.ReleaseModule(1u);
    EXPECT_EQ(creg.Size(), 0u);
    EXPECT_EQ(creg.GetComponentDescriptor(7), nullptr);
    EXPECT_EQ(creg.GetOwner(7), 0u);

    // The slot can be installed again, and counts once.
    EXPECT_EQ(creg.InstallOwned(7, 3u, Astra::TestSupport::RawDescriptor(7), me), Astra::InstallResult::Installed);
    EXPECT_EQ(creg.InstallOwned(7, 3u, Astra::TestSupport::RawDescriptor(7), me), Astra::InstallResult::Replaced);
    EXPECT_EQ(creg.Size(), 1u);
}
