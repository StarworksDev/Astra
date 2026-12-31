#pragma once

#include <algorithm>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>
#include <vector>
#include "../Container/Bitmap.hpp"

namespace Astra
{
    using ComponentID = std::uint16_t;

    inline constexpr ComponentID INVALID_COMPONENT = std::numeric_limits<ComponentID>::max();

    // Fast path, not a maximum: ids below this are a bit in the hot bitmap and an index
    // in every hot table. Any id except INVALID_COMPONENT is legal.
    inline constexpr ComponentID kHotComponentThreshold = 256;
    static_assert(kHotComponentThreshold > 0 && kHotComponentThreshold % 64 == 0,
                  "kHotComponentThreshold must be a positive multiple of 64 (the hot bitmap's word size)");

    #ifndef ASTRA_MAX_COMPONENTS
        #define ASTRA_MAX_COMPONENTS 128u
    #endif

    // Storage policies (spec 2026-10-01 s3.2, s4): sparse slots per registry, entries
    // per sparse-set page, slots per universal-column page. Overridable like
    // ASTRA_MAX_COMPONENTS; the constexpr mirrors below are what code reads.
    #ifndef ASTRA_MAX_SPARSE_COMPONENTS
        #define ASTRA_MAX_SPARSE_COMPONENTS 32u
    #endif
    #ifndef ASTRA_SPARSE_PAGE_SIZE
        #define ASTRA_SPARSE_PAGE_SIZE 4096u
    #endif
    #ifndef ASTRA_UNIVERSAL_PAGE_SLOTS
        #define ASTRA_UNIVERSAL_PAGE_SLOTS 1024u
    #endif

    constexpr std::size_t MAX_COMPONENTS = ASTRA_MAX_COMPONENTS;
    constexpr std::size_t MAX_SPARSE_COMPONENTS = ASTRA_MAX_SPARSE_COMPONENTS;
    constexpr std::size_t SPARSE_PAGE_SIZE = ASTRA_SPARSE_PAGE_SIZE;
    constexpr std::size_t UNIVERSAL_PAGE_SLOTS = ASTRA_UNIVERSAL_PAGE_SLOTS;

    static_assert(MAX_SPARSE_COMPONENTS >= 1 && MAX_SPARSE_COMPONENTS <= MAX_COMPONENTS && MAX_SPARSE_COMPONENTS <= 0x7FFF,
                  "ASTRA_MAX_SPARSE_COMPONENTS must be in [1, min(ASTRA_MAX_COMPONENTS, 32767)]");
    static_assert(SPARSE_PAGE_SIZE > 0 && (SPARSE_PAGE_SIZE & (SPARSE_PAGE_SIZE - 1)) == 0,
                  "ASTRA_SPARSE_PAGE_SIZE must be a power of two");
    static_assert(UNIVERSAL_PAGE_SLOTS >= 64 && (UNIVERSAL_PAGE_SLOTS & (UNIVERSAL_PAGE_SLOTS - 1)) == 0,
                  "ASTRA_UNIVERSAL_PAGE_SLOTS must be a power of two >= 64 (its bitmaps are 64-bit words)");
    
    // A set of component ids. Ids below kHotComponentThreshold are bits of `hot` (bit ==
    // id); higher ids ("cold") are bits of `spill`, whose word i holds ids
    // [kHotComponentThreshold + 64 * i, kHotComponentThreshold + 64 * i + 63].
    //
    // Normal form: `spill` never ends in a zero word, so an empty spill means "no cold
    // id" and two equal sets have equal members. operator== and GetHash depend on it;
    // every mutator restores it. A mask holding only hot ids allocates nothing.
    struct ComponentMask
    {
        using Word = std::uint64_t;
        // 16-aligned, not cache-line aligned: masks and probe keys are built on the stack
        // in creation paths, and a wider alignment would realign those frames.
        using HotBits = Bitmap<kHotComponentThreshold, 16>;
        static constexpr std::size_t BITS_PER_WORD = 64;
        static constexpr std::size_t HOT_WORDS = HotBits::WORD_COUNT;

        HotBits hot{};
        std::vector<Word> spill;

        // INVALID_COMPONENT is never a member: Set asserts on it (a no-op when asserts
        // are compiled out) and Test reports false.
        ASTRA_FORCEINLINE ComponentMask& Set(ComponentID id)
        {
            if (id < kHotComponentThreshold) ASTRA_LIKELY
                hot.Set(id);
            else
                SetCold(id);
            return *this;
        }

        ASTRA_FORCEINLINE ComponentMask& Reset(ComponentID id) noexcept
        {
            if (id < kHotComponentThreshold) ASTRA_LIKELY
                hot.Reset(id);
            else
                ResetCold(id);
            return *this;
        }

        ASTRA_NODISCARD ASTRA_FORCEINLINE bool Test(ComponentID id) const noexcept
        {
            if (id < kHotComponentThreshold) ASTRA_LIKELY
                return hot.Test(id);
            return TestCold(id);
        }

        ASTRA_NODISCARD ASTRA_FORCEINLINE bool HasAll(const ComponentMask& o) const noexcept
        {
            if (!hot.HasAll(o.hot))
                return false;
            if (!o.spill.empty()) ASTRA_UNLIKELY
                return SpillHasAll(o);
            return true;
        }

        // (*this & o).Any() without building the intersection.
        ASTRA_NODISCARD ASTRA_FORCEINLINE bool Intersects(const ComponentMask& o) const noexcept
        {
            if (hot.Intersects(o.hot))
                return true;
            if (!spill.empty() && !o.spill.empty()) ASTRA_UNLIKELY
                return SpillIntersects(o);
            return false;
        }

        ASTRA_NODISCARD ASTRA_FORCEINLINE bool Any() const noexcept { return hot.Any() || !spill.empty(); }
        ASTRA_NODISCARD ASTRA_FORCEINLINE bool None() const noexcept { return !Any(); }
        ASTRA_NODISCARD ASTRA_FORCEINLINE bool HasCold() const noexcept { return !spill.empty(); }

        ASTRA_NODISCARD std::size_t Count() const noexcept
        {
            std::size_t count = hot.Count();
            for (const Word w : spill)
                count += static_cast<std::size_t>(std::popcount(w));
            return count;
        }

        ASTRA_NODISCARD ASTRA_FORCEINLINE bool operator==(const ComponentMask& o) const noexcept
        {
            if (!(hot == o.hot) || spill.size() != o.spill.size())
                return false;
            if (!spill.empty()) ASTRA_UNLIKELY
                return SpillEqual(o);
            return true;
        }

        ASTRA_NODISCARD ComponentMask operator&(const ComponentMask& o) const
        {
            ComponentMask result;
            result.hot = hot & o.hot;
            if (!spill.empty() && !o.spill.empty()) ASTRA_UNLIKELY
                result.AndSpill(*this, o);
            return result;
        }

        ASTRA_NODISCARD ComponentMask operator|(const ComponentMask& o) const
        {
            ComponentMask result;
            result.hot = hot | o.hot;
            if (!spill.empty() || !o.spill.empty()) ASTRA_UNLIKELY
                result.OrSpill(*this, o);
            return result;
        }

        ComponentMask& operator|=(const ComponentMask& o)
        {
            hot |= o.hot;
            if (!o.spill.empty()) ASTRA_UNLIKELY
                OrSpillInPlace(o);
            return *this;
        }

        // Equal masks hash equal: the hot words hash as Bitmap does, and each spill word
        // is mixed in after them with the same combiner.
        ASTRA_NODISCARD ASTRA_FORCEINLINE std::size_t GetHash() const noexcept
        {
            const std::size_t h = hot.GetHash();
            if (!spill.empty()) ASTRA_UNLIKELY
                return SpillHash(h);
            return h;
        }

        // Calls fn(ComponentID) for every member in ascending id order: hot, then spill.
        template<typename Fn>
        void ForEachSetBit(Fn&& fn) const
        {
            const Word* words = hot.Data();
            for (std::size_t w = 0; w < HOT_WORDS; ++w)
                VisitWord(words[w], w * BITS_PER_WORD, fn);
            for (std::size_t w = 0; w < spill.size(); ++w)
                VisitWord(spill[w], kHotComponentThreshold + w * BITS_PER_WORD, fn);
        }

        // The lowest member, or INVALID_COMPONENT for an empty mask.
        ASTRA_NODISCARD ComponentID FirstSetBit() const noexcept
        {
            const Word* words = hot.Data();
            for (std::size_t w = 0; w < HOT_WORDS; ++w)
            {
                if (words[w] != 0)
                    return static_cast<ComponentID>(w * BITS_PER_WORD + static_cast<std::size_t>(std::countr_zero(words[w])));
            }
            for (std::size_t w = 0; w < spill.size(); ++w)
            {
                if (spill[w] != 0)
                    return static_cast<ComponentID>(kHotComponentThreshold + w * BITS_PER_WORD + static_cast<std::size_t>(std::countr_zero(spill[w])));
            }
            return INVALID_COMPONENT;
        }

    private:
        template<typename Fn>
        static void VisitWord(Word word, std::size_t base, Fn& fn)
        {
            while (word != 0)
            {
                fn(static_cast<ComponentID>(base + static_cast<std::size_t>(std::countr_zero(word))));
                word &= word - 1;
            }
        }

        static constexpr std::size_t ColdWord(ComponentID id) noexcept { return (std::size_t(id) - kHotComponentThreshold) / BITS_PER_WORD; }
        static constexpr Word ColdBit(ComponentID id) noexcept { return Word(1) << ((std::size_t(id) - kHotComponentThreshold) % BITS_PER_WORD); }

        void TrimSpill() noexcept
        {
            while (!spill.empty() && spill.back() == 0)
                spill.pop_back();
        }

        ASTRA_NOINLINE void SetCold(ComponentID id)
        {
            // Deliberately fatal where asserts are on, as Bitmap::Set is: a dropped bit
            // makes queries for that component silently return nothing.
            ASTRA_ASSERT(id != INVALID_COMPONENT, "ComponentMask::Set(INVALID_COMPONENT)");
            if (id == INVALID_COMPONENT) ASTRA_UNLIKELY
                return;
            const std::size_t w = ColdWord(id);
            if (w >= spill.size())
                spill.resize(w + 1, 0);
            spill[w] |= ColdBit(id);
        }

        ASTRA_NOINLINE void ResetCold(ComponentID id) noexcept
        {
            const std::size_t w = ColdWord(id);
            if (id == INVALID_COMPONENT || w >= spill.size())
                return;
            spill[w] &= ~ColdBit(id);
            TrimSpill();
        }

        ASTRA_NOINLINE bool TestCold(ComponentID id) const noexcept
        {
            const std::size_t w = ColdWord(id);
            return id != INVALID_COMPONENT && w < spill.size() && (spill[w] & ColdBit(id)) != 0;
        }

        ASTRA_NOINLINE bool SpillHasAll(const ComponentMask& o) const noexcept
        {
            // Both spills are normalized, so a longer required spill has a member past ours.
            if (o.spill.size() > spill.size())
                return false;
            for (std::size_t i = 0; i < o.spill.size(); ++i)
            {
                if ((spill[i] & o.spill[i]) != o.spill[i])
                    return false;
            }
            return true;
        }

        ASTRA_NOINLINE bool SpillIntersects(const ComponentMask& o) const noexcept
        {
            const std::size_t n = std::min(spill.size(), o.spill.size());
            for (std::size_t i = 0; i < n; ++i)
            {
                if ((spill[i] & o.spill[i]) != 0)
                    return true;
            }
            return false;
        }

        ASTRA_NOINLINE bool SpillEqual(const ComponentMask& o) const noexcept
        {
            return std::equal(spill.begin(), spill.end(), o.spill.begin());
        }

        ASTRA_NOINLINE std::size_t SpillHash(std::size_t h) const noexcept
        {
            for (const Word w : spill)
                h = Simd::Ops::HashCombine(h, w);
            return h;
        }

        ASTRA_NOINLINE void AndSpill(const ComponentMask& a, const ComponentMask& b)
        {
            const std::size_t n = std::min(a.spill.size(), b.spill.size());
            spill.resize(n);
            for (std::size_t i = 0; i < n; ++i)
                spill[i] = a.spill[i] & b.spill[i];
            TrimSpill();
        }

        ASTRA_NOINLINE void OrSpill(const ComponentMask& a, const ComponentMask& b)
        {
            // The longer input is normalized, so the union's last word is nonzero.
            const ComponentMask& longer = a.spill.size() >= b.spill.size() ? a : b;
            const ComponentMask& shorter = &longer == &a ? b : a;
            spill = longer.spill;
            for (std::size_t i = 0; i < shorter.spill.size(); ++i)
                spill[i] |= shorter.spill[i];
        }

        ASTRA_NOINLINE void OrSpillInPlace(const ComponentMask& o)
        {
            if (o.spill.size() > spill.size())
                spill.resize(o.spill.size(), 0);
            for (std::size_t i = 0; i < o.spill.size(); ++i)
                spill[i] |= o.spill[i];
        }
    };

    // A bare hot bitmap is also a key: it stands for the mask with exactly those hot ids
    // and no cold id. It hashes as that mask does (GetHash mixes nothing in for an empty
    // spill) and equals only that mask, so a map of masks can be probed with one without
    // building a ComponentMask.
    struct ComponentMaskHash
    {
        ASTRA_NODISCARD ASTRA_FORCEINLINE std::size_t operator()(const ComponentMask& mask) const noexcept { return mask.GetHash(); }
        ASTRA_NODISCARD ASTRA_FORCEINLINE std::size_t operator()(const ComponentMask::HotBits& hot) const noexcept { return hot.GetHash(); }
    };

    struct ComponentMaskEqual
    {
        ASTRA_NODISCARD ASTRA_FORCEINLINE bool operator()(const ComponentMask& a, const ComponentMask& b) const noexcept { return a == b; }
        ASTRA_NODISCARD ASTRA_FORCEINLINE bool operator()(const ComponentMask& a, const ComponentMask::HotBits& hot) const noexcept
        {
            return a.hot == hot && !a.HasCold();
        }
    };

    template<typename T>
    concept Component = std::is_nothrow_move_assignable_v<std::remove_const_t<T>> &&
                        std::is_nothrow_destructible_v<std::remove_const_t<T>> &&
                        std::is_move_constructible_v<std::remove_const_t<T>> &&
                        std::is_move_assignable_v<std::remove_const_t<T>> &&
                        std::is_destructible_v<std::remove_const_t<T>>;

    class BinaryWriter;
    class BinaryReader;
    class TypeMeta;          // Forward declaration for reflection integration
    class IFieldVisitor;     // Forward declaration for format-agnostic visitor seam

    // Per-module TypeMeta rebuild callback, retained by an owned component slot
    // so a later hot-reload/rebind can regenerate the meta against whichever
    // module is live. See Detail::MetaFactory<T> / Detail::BuildMetaThunk<T>
    // (MetaRegistry.hpp) for the adapter that targets this signature.
    using MetaBuildFn = TypeMeta (*)();

    /**
     * Opt-in enableability (spec 2026-07-25 §2). A component is enableable iff
     * it declares `static constexpr bool AstraEnableable = true` or specializes
     * Astra::EnableableTraits<T>. Enableable columns carry per-chunk disabled
     * bits; everything else pays nothing.
     */
    template<typename T>
    struct EnableableTraits
    {
        // NOTE: `requires {...} && T::AstraEnableable` (the spec's literal shape) does
        // NOT compile as a single expression -- the right operand of && is not inside
        // the requires-expression's SFINAE-protected scope, so for a T lacking the
        // member (or a non-class T like `int`) MSVC hard-errors resolving `T::AstraEnableable`
        // instead of short-circuiting. if constexpr genuinely gates instantiation of the
        // branch not taken, which is what the spec's short-circuit intent requires.
        static constexpr bool value = []() constexpr
        {
            if constexpr (requires { { T::AstraEnableable } -> std::convertible_to<bool>; })
                return T::AstraEnableable;
            else
                return false;
        }();
    };

    template<typename T>
    inline constexpr bool IsEnableableV = EnableableTraits<std::remove_const_t<T>>::value;

    /**
     * Opt-in exact change tracking (spec 2026-09-10 §3.2). A component is
     * change-tracked iff it declares `static constexpr bool AstraChangeTracked = true`
     * or specializes Astra::ChangeTrackedTraits<T>. Tracked columns carry per-entity
     * {added, changed} ticks (8 B per entity per tracked column) and are handed out as
     * Mut<T> by non-const views; everything else pays only the free per-chunk version.
     * Same if-constexpr-gated shape as EnableableTraits (MSVC short-circuit rationale).
     */
    template<typename T>
    struct ChangeTrackedTraits
    {
        static constexpr bool value = []() constexpr
        {
            if constexpr (requires { { T::AstraChangeTracked } -> std::convertible_to<bool>; })
                return T::AstraChangeTracked;
            else
                return false;
        }();
    };

    template<typename T>
    inline constexpr bool IsChangeTrackedV = ChangeTrackedTraits<std::remove_const_t<T>>::value;

    /**
     * Opt-out of persistence for a RESOURCE. A resource is transient iff it declares
     * `static constexpr bool AstraTransientResource = true` or specializes
     * Astra::TransientResourceTraits<T>. ResourceStorage::Serialize never writes a
     * transient resource, so a Registry::Save/Load round trip (a snapshot, an undo
     * memento, a hot-reload hand-off) never revives it: the loaded registry simply
     * lacks it until its owner publishes it again. For state that is re-derived or
     * republished every frame (a clock, an input view holding a pointer, a physics
     * world), where a restored copy would be stale or dangling. Meaningless on an
     * entity component (entity storage ignores it). Same if-constexpr-gated shape
     * as ChangeTrackedTraits.
     */
    template<typename T>
    struct TransientResourceTraits
    {
        static constexpr bool value = []() constexpr
        {
            if constexpr (requires { { T::AstraTransientResource } -> std::convertible_to<bool>; })
                return T::AstraTransientResource;
            else
                return false;
        }();
    };

    template<typename T>
    inline constexpr bool IsTransientResourceV = TransientResourceTraits<std::remove_const_t<T>>::value;

    /**
     * Storage policy (spec 2026-10-01 s3.2, decision D1). A component TYPE declares where
     * its data lives with `static constexpr auto AstraStorage = Astra::Storage::Sparse;`
     * or by specializing Astra::StorageTraits<T>. Default: Table (archetype columns).
     * Universal is NOT a type trait: a Registry declares it (Registry::Config::AddUniversal),
     * so the EFFECTIVE layout in one registry is a StorageKind (ComponentStorage::KindOf).
     * Same if-constexpr-gated shape as EnableableTraits (the MSVC short-circuit rationale).
     */
    enum class Storage : uint8_t { Table, Sparse };

    namespace Detail
    {
        // A type naming an AstraStorage member at all, and one whose member is a valid
        // Astra::Storage. StorageTraits refuses the first without the second, so a wrongly
        // typed declaration (an int, an Astra::StorageKind) can never silently stay Table
        // (final review M1).
        template<typename T>
        concept NamesAstraStorage = requires { T::AstraStorage; };
        template<typename T>
        concept DeclaresAstraStorage = requires { { T::AstraStorage } -> std::convertible_to<Storage>; };
    }

    template<typename T>
    struct StorageTraits
    {
        static constexpr Storage value = []() constexpr
        {
            if constexpr (Detail::DeclaresAstraStorage<T>)
                return static_cast<Storage>(T::AstraStorage);
            else
            {
                static_assert(!Detail::NamesAstraStorage<T>,
                    "AstraStorage must be an Astra::Storage: `static constexpr auto AstraStorage = Astra::Storage::Sparse;`. "
                    "(Universal is not a type trait: a Registry declares it with Registry::Config::AddUniversal.)");
                return Storage::Table;
            }
        }();
    };

    template<typename T>
    inline constexpr Storage StorageOfV = StorageTraits<std::remove_const_t<T>>::value;

    // Effective layout of a component in ONE registry: the trait's Table/Sparse, or
    // Universal when that registry declares it (Universal overrides the trait).
    enum class StorageKind : uint8_t { Table, Sparse, Universal };

    namespace Detail
    {
        // A yielded component whose access is non-const and which has storage. Only
        // these columns get the coarse change-detection stamp when a view enters a
        // chunk (spec 2026-09-10 §2.3): const yields never stamp, tags have no column.
        // Lives here (not Query.hpp) because Archetype::ForEachBody needs it and
        // Archetype.hpp cannot include Query.hpp (Query.hpp includes Archetype.hpp).
        template<typename C>
        inline constexpr bool IsMutableYield = !std::is_const_v<C> && !std::is_empty_v<std::remove_const_t<C>>;
    }

    struct ComponentDescriptor
    {
        using ConstructFn = void(void*);
        using DestructFn = void(void*);
        using CopyConstructFn = void(void*, const void*);
        using MoveConstructFn = void(void*, void*);
        using MoveAssignFn = void(void*, void*);
        using CopyAssignFn = void(void*, const void*);
        using ConstructWithFn = void(void*, const void*);  // Construct with value
        
        using SerializeFn = void(BinaryWriter&, void*);              // Non-const for unified Serialize method
        using DeserializeFn = void(BinaryReader&, void*);
        using SerializeVersionedFn = void(BinaryWriter&, void*);     // Non-const for unified Serialize method
        using DeserializeVersionedFn = bool(BinaryReader&, void*);  // Returns false on error
        using VisitFieldsFn = void(void* instance, IFieldVisitor& visitor);  // reflection-driven, format-agnostic

        ComponentID id;
        size_t size;
        size_t alignment;
        uint64_t hash;           // XXHash64 of component type name
        const char* name;        // Component type name (for debugging)
        uint32_t version;        // Current component version
        uint32_t minVersion;     // Minimum supported version for migration
        bool is_trivially_copyable;
        bool is_copy_constructible;
        bool is_nothrow_move_constructible;
        bool is_nothrow_default_constructible;
        bool is_trivially_default_constructible;
        bool is_trivially_destructible = false;   // ONLY trait bool with a default: false = always-call-fn-ptr, so a descriptor built outside the registry factory stays safe; siblings are factory-assigned only
        bool is_empty;
        bool isEnableable = false;   // defaults false (same rationale as is_trivially_destructible above): a hand-built descriptor stays safe; the registry factory assigns IsEnableableV<T>
        bool isChangeTracked = false;   // defaults false (hand-built descriptors stay safe); the registry factory assigns IsChangeTrackedV<T>
        bool isTransientResource = false;   // defaults false (a hand-built descriptor persists as before); the registry factory assigns IsTransientResourceV<T>
        Storage storage = Storage::Table;   // the type's Storage trait (spec 2026-10-01 s3.2); hand-built descriptors default to Table. Universal is per-registry (ComponentStorage::KindOf) and never stored here.
        ConstructFn* defaultConstruct;
        DestructFn* destruct;
        CopyConstructFn* copyConstruct;
        MoveConstructFn* moveConstruct;
        MoveAssignFn* moveAssign;
        CopyAssignFn* copyAssign;
        ConstructWithFn* constructWith;            // Construct with provided value
        SerializeFn* serialize;                    // Basic serialization
        DeserializeFn* deserialize;                // Basic deserialization
        SerializeVersionedFn* serializeVersioned;  // Versioned serialization
        DeserializeVersionedFn* deserializeVersioned; // Versioned deserialization with migration

        // Reflection integration - linked at registration time if type is reflected
        const TypeMeta* meta = nullptr;

        // Reflection-driven, format-agnostic serialization seam. Populated from
        // TypeMeta at registration; null when the type is not reflected. The
        // binary path (serialize/deserialize above) is unaffected.
        VisitFieldsFn* visitFields = nullptr;

        inline void DefaultConstruct(void* ptr) const
        {
            if (size == 0)
            {
                return;  // empty (tag) component: nothing to construct
            }
            if (is_trivially_default_constructible)
            {
                // Value-initialization of a trivially-default-constructible
                // type is zero-initialization; memset is the fast equivalent.
                // This must run in ALL configs: a chunk slot vacated by
                // swap-and-pop still holds the previous entity's bytes.
                std::memset(ptr, 0, size);
            }
            else
            {
                defaultConstruct(ptr);  // applies NSDMIs / user default ctor
            }
        }
        
        inline void ConstructWith(void* ptr, const void* value) const
        {
            if (size == 0)
            {
                return;  // empty (tag) component: nothing to construct (mirrors DefaultConstruct;
                         // an enableable tag's bit-only column base must never be written)
            }
            if (constructWith)
            {
                constructWith(ptr, value);
            }
            else if (copyConstruct)
            {
                // Fallback to copy construct if no specialized constructWith
                copyConstruct(ptr, value);
            }
            else
            {
                // Should not happen for properly registered components
                defaultConstruct(ptr);
            }
        }
        
        // Constructs into UNINITIALIZED `dst` from a type-erased source: the one
        // construction ladder of the by-id add paths (ArchetypeManager::MoveAndAddByID,
        // Registry's Sparse by-id add). memcpy for a trivially copyable type, else the
        // specialized constructWith, copy, MOVE out of `src` for a move-only type (the
        // CommandBuffer move-constructed the value into its own storage and destructs
        // it after flush), and finally default construction (never-UB floor). A tag
        // (size 0) has nothing to write. Forced inline: on the by-id add the common
        // case is a single memcpy, and a call around it costs more than the ladder.
        ASTRA_FORCEINLINE void ConstructFromErased(void* dst, const void* src) const
        {
            if (size == 0)
                return;
            if (is_trivially_copyable)       std::memcpy(dst, src, size);
            else if (constructWith)          constructWith(dst, src);
            else if (copyConstruct)          copyConstruct(dst, src);
            else if (moveConstruct)          moveConstruct(dst, const_cast<void*>(src));
            else                             DefaultConstruct(dst);
        }

        inline void BatchDefaultConstruct(void* ptr, size_t count) const
        {
            if (size == 0)
            {
                return;
            }
            if (is_trivially_default_constructible)
            {
                std::memset(ptr, 0, count * size);
            }
            else
            {
                std::byte* p = static_cast<std::byte*>(ptr);
                for (size_t i = 0; i < count; ++i)
                {
                    defaultConstruct(p + i * size);
                }
            }
        }
        
        inline void MoveConstruct(void* dst, void* src) const
        {
            if (is_trivially_copyable)
            {
                std::memcpy(dst, src, size);
            }
            else if (size != 0)   // empty (tag) component: nothing to move (an enableable tag's bit-only column has no data)
            {
                moveConstruct(dst, src);
            }
        }
        
        inline void Destruct(void* ptr) const
        {
            if (size == 0) return;  // empty (tag) component: nothing to destruct (mirrors DefaultConstruct)
            if (is_trivially_destructible)
            {
                return;  // trivial destructor is a no-op: skip the indirect call entirely
            }
            destruct(ptr);
        }
    };

    // Stable, non-null pointer used as the "component pointer" for a present zero-size (tag)
    // component: by-hash/name Get returns it and by-ID signals fire with it, so Get(...) !=
    // nullptr agrees with Has(...). It points at a real static byte; callers must NOT read
    // through it (a tag has no data -- desc.size == 0). All tags share this one address; the
    // ComponentID carried alongside identifies the type.
    //
    // Note: a present tag deliberately has more than one distinct non-null "do-not-deref"
    // pointer convention across surfaces -- this sentinel on the by-hash/name Get and by-ID
    // signal paths, versus a per-type &emptyInstance on the typed AddComponent<T>/RemoveComponent<T>
    // signal paths. Both mean "present, no data"; do NOT compare a tag's component pointer for
    // identity across paths. (Registry::InspectEntity still reports nullptr for a tag -- a
    // tracked follow-up to unify on this sentinel.)
    inline void* EmptyComponentSentinel() noexcept
    {
        static std::byte sentinel{};
        return &sentinel;
    }
}