#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "../Archetype/Archetype.hpp"
#include "../Component/Component.hpp"
#include "../Core/Base.hpp"
#include "../Core/Tick.hpp"
#include "../Entity/Entity.hpp"

namespace Astra
{
    /**
     * Lightweight sentinel type for View iteration.
     */
    struct ViewSentinel {};

    /**
     * Storage-policy hooks for range-for (spec 2026-10-01 s6.5). A View naming a Sparse
     * type, or whose registry declares one of its types Universal, hands the iterator
     * these. Per chunk they give the match mask (presence / disabled-mirror / group words);
     * per entity, the element pointers of the yielded components. A pure-Table view
     * passes none, and the iterator walks exactly as before.
     */
    struct ViewIterHooks
    {
        const void* view = nullptr;
        // Fills `words` ((count + 63) / 64, tail cleared) with the chunk's match mask; false = skip the chunk.
        bool (*chunkMask)(const void* view, Archetype* archetype, ArchetypeChunk* chunk, std::vector<uint64_t>& words) = nullptr;
        // Writes each yielded component's element pointer for slot `index` into out[]; false = skip the entity.
        bool (*resolve)(const void* view, Archetype* archetype, ArchetypeChunk* chunk, size_t index, void** out) = nullptr;
        // Step one entity at a time through `resolve` (a yielded component is Sparse or Universal).
        bool perEntity = false;
    };

    /**
     * Iterable wrapper for View iteration.
     * Provides begin()/end() for range-based for loop support.
     *
     * @tparam Components The required component types to iterate over
     */
    template<typename... Components>
    class ViewIterable
    {
    public:
        class Iterator
        {
        public:
            // STL iterator traits
            using iterator_category = std::forward_iterator_tag;
            using value_type = std::tuple<Entity, Components&...>;
            using difference_type = std::ptrdiff_t;
            using pointer = value_type*;
            using reference = value_type&;

            ASTRA_FORCEINLINE Iterator() noexcept {}   // user-provided + inline: an out-of-line (defaulted) constructor call pins the loop state in memory

            // `now` is the registry's current tick, applied as the coarse
            // change-detection stamp to every non-const component column of every
            // chunk this iterator enters (View::begin() supplies it). Deliberately
            // NO default: the stamp is an unconditional store, so a defaulted `1`
            // would REWIND a column already stamped at a later tick -- a silent
            // change-detection false negative (final review). The empty iterator
            // (no archetypes, enters no chunk) is the default constructor.
            // noexcept like the pre-storage iterator (final review M8): Astra builds exception-free
            // (premake: exceptionhandling "off"), so the hook path's allocation of its match words
            // cannot throw; an allocation failure terminates, as everywhere else in Astra. With
            // hooks, the iterator holds a pointer into the View, so the View must outlive and not
            // move during iteration. Force-inlined with the walk machinery below: an out-of-line
            // constructor would take the iterator's address and pin the plain loop's indices in memory.
            ASTRA_FORCEINLINE Iterator(Archetype* const* archetypes, size_t archetypeCount, Tick now, const ViewIterHooks* hooks = nullptr) noexcept
                : m_archetypes(archetypes)
                , m_archetypeCount(archetypeCount)
                , m_now(now)
            {
                if (hooks)
                    m_walk.p = new HookWalk{ hooks };
                ResolveIds(std::index_sequence_for<Components...>{});
                Seek();
            }

            /**
             * Sentinel comparison - simple integer comparison.
             * When done, m_entityIndex >= m_chunkEntityCount (both 0).
             */
            ASTRA_FORCEINLINE bool operator!=(ViewSentinel) const noexcept
            {
                return m_entityIndex < m_chunkEntityCount;
            }

            ASTRA_FORCEINLINE bool operator==(ViewSentinel) const noexcept
            {
                return m_entityIndex >= m_chunkEntityCount;
            }

            /**
             * Pre-increment operator - advances to next entity.
             * Single index increment on hot path, matching ForEach's pattern.
             */
            // Hot path: exactly the pre-storage walk -- one index increment and one compare
            // against m_chunkEntityCount. With hooks, m_chunkEntityCount is the END OF THE
            // CURRENT RUN (the chunk's real count is HookWalk::chunkCount), so a run boundary
            // takes the same cold branch a chunk boundary does.
            ASTRA_FORCEINLINE Iterator& operator++() noexcept
            {
                ++m_entityIndex;
                if (m_entityIndex >= m_chunkEntityCount) [[unlikely]]
                {
                    AdvanceChunk();
                }
                return *this;
            }

            ASTRA_FORCEINLINE Iterator operator++(int) noexcept
            {
                Iterator tmp = *this;
                ++(*this);
                return tmp;
            }

            /**
             * Dereference operator - returns tuple of entity and component references.
             * Uses index-based access matching ForEach's optimized pattern.
             */
            ASTRA_FORCEINLINE value_type operator*() const noexcept
            {
                return MakeEntityTuple(std::index_sequence_for<Components...>{});
            }

        private:
            // Storage-policy run-stepping state, on the heap so the iterator holds one pointer to it.
            struct HookWalk
            {
                const ViewIterHooks* hooks = nullptr;
                Archetype* archetype = nullptr;
                ArchetypeChunk* chunk = nullptr;
                std::vector<uint64_t> words;   // the current chunk's match mask
                size_t chunkCount = 0;         // the chunk's real entity count (m_chunkEntityCount is the run end)
                void* ptrs[sizeof...(Components) == 0 ? 1 : sizeof...(Components)] = {};   // per-entity mode: the resolved element pointers
            };

            // The whole walk, hooked or not, is force-inlined into the loop's function, and the
            // hook work runs in static noinline functions that see only the heap HookWalk. Keep
            // it that way: MSVC keeps a range-for loop's column bases in registers only while it
            // can see that no call made from the loop captures the iterator. Out of line, the
            // walk is a call that takes `this` (an escape to MSVC unless it inlines or analyses
            // the callee), and with any of it out of line MSVC reloaded column bases, the index
            // or the count from memory on every entity.
            ASTRA_FORCEINLINE void Seek() noexcept
            {
                while (m_archetypeIndex < m_archetypeCount)
                {
                    Archetype* archetype = m_archetypes[m_archetypeIndex];
                    const auto& chunks = archetype->GetChunks();

                    while (m_chunkIndex < chunks.size())
                    {
                        if (chunks[m_chunkIndex]->GetCount() > 0 && EnterChunk(archetype, m_chunkIndex))
                            return;
                        ++m_chunkIndex;
                    }

                    ++m_archetypeIndex;
                    m_chunkIndex = 0;
                }

                // End state. A hook walk forgets its last chunk, so ++ on an end iterator
                // stays at the end instead of re-seeking that chunk's runs.
                m_entityIndex = 0;
                m_chunkEntityCount = 0;
                if (m_walk.p)
                    m_walk.p->chunkCount = 0;
            }

            // Past the current run (hooks: the next run of this chunk), else the next chunk.
            ASTRA_FORCEINLINE void AdvanceChunk() noexcept
            {
                if (m_walk.p && TakeRun(HookSeek(*m_walk.p, m_entityIndex)))
                    return;
                ++m_chunkIndex;
                Seek();
            }

            // Enter a non-empty chunk. False when no entity of it is visible (hooks only).
            ASTRA_FORCEINLINE bool EnterChunk(Archetype* archetype, size_t chunkIndex) noexcept
            {
                ArchetypeChunk* chunk = archetype->GetChunks()[chunkIndex].get();
                m_chunkEntityCount = chunk->GetCount();
                m_entities = chunk->GetEntities().data();
                LoadColumnBases(chunk, std::index_sequence_for<Components...>{});
                if (m_walk.p)
                {
                    if (!TakeRun(HookEnter(*m_walk.p, archetype, chunk, m_chunkEntityCount)))
                    {
                        m_chunkEntityCount = 0;
                        return false;
                    }
                }
                else
                    m_entityIndex = 0;
                StampChunk(archetype, chunk);    // with hooks, only a chunk with a visible entity is stamped
                return true;
            }

            // Coarse change-detection stamp (spec s3.3 row 1): every non-const component
            // column present in this chunk. A Sparse or Universal yield has no column here.
            // Its store stamp happens in the view's resolve hook. All-const iteration
            // compiles to nothing.
            ASTRA_FORCEINLINE void StampChunk([[maybe_unused]] Archetype* archetype, [[maybe_unused]] ArchetypeChunk* chunk) noexcept
            {
                if constexpr ((Detail::IsMutableYield<Components> || ...))
                {
                    StampYields(archetype->GetColumnMeta(), chunk, std::index_sequence_for<Components...>{});
                }
            }
            template<size_t... Is>
            ASTRA_FORCEINLINE void StampYields(const ArchetypeColumnMeta& cm, ArchetypeChunk* chunk, std::index_sequence<Is...>) noexcept
            {
                ((Detail::IsMutableYield<Components>
                    ? StampColumnIfPresent(chunk, cm.idToColumn[YieldId<Is>()])
                    : void()), ...);
            }

            // Each yield's component id, for the column bases and the stamp of every chunk the
            // walk enters. TypeID<T>::Value() may be a call (a guarded static), and made at chunk
            // entry it leaves the bases already loaded live across it: gcc then keeps them on the
            // stack for the whole walk, one reload per base per entity. So outside MSVC the
            // constructor copies the ids into s_ids once, and chunk entry reads them with plain
            // loads. A TypeID never changes once assigned, so every walk stores the same values;
            // the slots are atomic only so that walks on several threads may store them at once.
            // MSVC keeps the lookup at chunk entry: every way of moving it out that was measured
            // (ids in the iterator, in the View, or in these slots) made MSVC's range-for loops
            // reload more per entity.
#if defined(_MSC_VER) && !defined(__clang__)
            template<size_t... Is>
            ASTRA_FORCEINLINE static void ResolveIds(std::index_sequence<Is...>) noexcept {}
            template<size_t I>
            ASTRA_FORCEINLINE static ComponentID YieldId() noexcept
            {
                return TypeID<std::remove_const_t<std::tuple_element_t<I, std::tuple<Components...>>>>::Value();
            }
#else
            inline static std::array<std::atomic<ComponentID>, sizeof...(Components)> s_ids{};

            template<size_t... Is>
            ASTRA_FORCEINLINE static void ResolveIds(std::index_sequence<Is...>) noexcept
            {
                (s_ids[Is].store(TypeID<std::remove_const_t<Components>>::Value(), std::memory_order_relaxed), ...);
            }
            template<size_t I>
            ASTRA_FORCEINLINE static ComponentID YieldId() noexcept
            {
                return s_ids[I].load(std::memory_order_relaxed);
            }
#endif

            // Same as chunk->GetComponentArray<C>() per yield, from the resolved ids.
            template<size_t... Is>
            ASTRA_FORCEINLINE void LoadColumnBases(ArchetypeChunk* chunk, std::index_sequence<Is...>) noexcept
            {
                ((std::get<Is>(m_componentArrays) = ColumnBase<Components>(chunk, YieldId<Is>())), ...);
            }
            template<typename C>
            ASTRA_FORCEINLINE static std::remove_const_t<C>* ColumnBase([[maybe_unused]] ArchetypeChunk* chunk, [[maybe_unused]] ComponentID id) noexcept
            {
                if constexpr (std::is_empty_v<std::remove_const_t<C>>)
                    return nullptr;
                else
                    return reinterpret_cast<std::remove_const_t<C>*>(chunk->GetComponentArrayByID(id));
            }
            ASTRA_FORCEINLINE void StampColumnIfPresent(ArchetypeChunk* chunk, int col) noexcept
            {
                if (col >= 0)
                    chunk->StampColumn(col, m_now);
            }

            // A run of visible entities [begin, end) of the current chunk; end == 0 when there is
            // none (a found run is never empty, so its end is at least 1).
            struct Run
            {
                size_t begin = 0;
                size_t end = 0;
            };

            // Position on a run the hook walk found. Run mode: the run over the chunk arrays.
            // Per-entity mode: one entity, with the element pointers the walk resolved.
            // m_chunkEntityCount becomes the run end.
            ASTRA_FORCEINLINE bool TakeRun(Run run) noexcept
            {
                if (run.end == 0)
                    return false;
                m_entityIndex = run.begin;
                m_chunkEntityCount = run.end;
                if (m_walk.p->hooks->perEntity)
                    SetEntityPointers(m_walk.p->ptrs, run.begin, std::index_sequence_for<Components...>{});
                return true;
            }

            static ASTRA_NOINLINE Run HookEnter(HookWalk& walk, Archetype* archetype, ArchetypeChunk* chunk, size_t count) noexcept
            {
                walk.archetype = archetype;
                walk.chunk = chunk;
                walk.chunkCount = count;
                if (!walk.hooks->chunkMask(walk.hooks->view, archetype, chunk, walk.words))
                    return {};
                return HookSeek(walk, 0);
            }

            // The first visible run at or after `from` in the walk's chunk. An entity whose
            // element vanished mid-walk (reported by the Debug guard) is skipped.
            static ASTRA_NOINLINE Run HookSeek(HookWalk& walk, size_t from) noexcept
            {
                const size_t n = walk.chunkCount;
                for (size_t i = NextBit(walk, from, true); i < n; i = NextBit(walk, i + 1, true))
                {
                    if (!walk.hooks->perEntity)
                        return { i, NextBit(walk, i, false) };
                    for (void*& p : walk.ptrs)
                        p = nullptr;
                    if (walk.hooks->resolve(walk.hooks->view, walk.archetype, walk.chunk, i, walk.ptrs))
                        return { i, i + 1 };
                }
                return {};
            }

            // First index >= from (within the walk's chunk) whose match bit equals `set`; the
            // count when there is none. The words are tail-cleared (WriteMatchWords).
            static size_t NextBit(const HookWalk& walk, size_t from, bool set) noexcept
            {
                const size_t n = walk.chunkCount;
                while (from < n)
                {
                    const size_t w = from >> 6;
                    uint64_t word = set ? walk.words[w] : ~walk.words[w];
                    word &= ~uint64_t(0) << (from & 63);
                    if (word)
                    {
                        const size_t idx = (w << 6) + static_cast<size_t>(std::countr_zero(word));
                        return idx < n ? idx : n;
                    }
                    from = (w + 1) << 6;
                }
                return n;
            }

            // Per-entity mode: an element pointer is not a column base, but a dereference is
            // array[m_entityIndex], so each array is re-based by the index (the element is
            // read at exactly ptr, and the shifted pointer is never touched otherwise). The
            // rebased value is formed through uintptr_t and points into no object, so the
            // indexing relies on MSVC's flat pointer model (formally it is outside any object).
            // Kept deliberately (final review M8): storing the element pointer instead
            // (m_entities at the entity's slot, index 0) made MSVC spill a column base of the
            // PURE-TABLE range-for loop, one extra stack load per entity in
            // RangeForTwoComponents and RangeForTwoComponentsHalf (final-fix-report.md, disassembly).
            template<size_t... Is>
            void SetEntityPointers([[maybe_unused]] void** ptrs, [[maybe_unused]] size_t index, std::index_sequence<Is...>) noexcept
            {
                ((std::get<Is>(m_componentArrays) = RebasedArray<std::remove_const_t<Components>>(ptrs[Is], index)), ...);
            }

            template<typename T>
            static T* RebasedArray(void* element, size_t index) noexcept
            {
                return reinterpret_cast<T*>(reinterpret_cast<std::uintptr_t>(element) - index * sizeof(T));
            }

            // Empty components have no storage (array pointer is nullptr);
            // hand out a shared static instance instead — same contract as
            // Archetype::ForEach.
            template<typename T>
            ASTRA_FORCEINLINE T& DerefComponent(std::remove_const_t<T>* array) const noexcept
            {
                if constexpr (std::is_empty_v<std::remove_const_t<T>>)
                {
                    static std::remove_const_t<T> s_emptyInstance{};
                    return s_emptyInstance;
                }
                else
                {
                    return array[m_entityIndex];
                }
            }

            /**
             * Index-based access matching ForEach's optimized pattern:
             * entities[i], array0[i], array1[i], ...
             */
            template<size_t... Is>
            ASTRA_FORCEINLINE value_type MakeEntityTuple(std::index_sequence<Is...>) const noexcept
            {
                return value_type{
                    m_entities[m_entityIndex],
                    DerefComponent<Components>(std::get<Is>(m_componentArrays))...
                };
            }

            // View-level state
            // The view's archetype list and the walk position in it.
            Archetype* const* m_archetypes = nullptr;
            size_t m_archetypeCount = 0;
            size_t m_archetypeIndex = 0;
            Tick m_now = 0;   // change-detection tick stamped on chunk entry; 0 ("never") only in the empty iterator, which enters no chunk

            // Navigation state
            size_t m_chunkIndex = 0;
            size_t m_entityIndex = 0;

            // Cached chunk state
            size_t m_chunkEntityCount = 0;
            const Entity* m_entities = nullptr;
            std::tuple<std::remove_const_t<Components>*...> m_componentArrays{};

            // Owns the HookWalk (hooks mode only; null on the plain walk, which tests it at chunk
            // boundaries and never reads through it). Deep-copied with the iterator.
            struct WalkPtr
            {
                HookWalk* p = nullptr;
                WalkPtr() noexcept = default;
                WalkPtr(const WalkPtr& o) noexcept : p(o.p ? new HookWalk(*o.p) : nullptr) {}
                WalkPtr(WalkPtr&& o) noexcept : p(std::exchange(o.p, nullptr)) {}
                WalkPtr& operator=(const WalkPtr& o) noexcept
                {
                    if (this != &o)
                    {
                        HookWalk* copy = o.p ? new HookWalk(*o.p) : nullptr;
                        delete p;
                        p = copy;
                    }
                    return *this;
                }
                WalkPtr& operator=(WalkPtr&& o) noexcept
                {
                    if (this != &o)
                    {
                        delete p;
                        p = std::exchange(o.p, nullptr);
                    }
                    return *this;
                }
                ~WalkPtr() noexcept { delete p; }
            };
            WalkPtr m_walk;
        };

        // `now`: the registry's current tick for the iterator's chunk-entry stamp
        // (see Iterator's constructor); no default, for the same reason.
        ViewIterable(Archetype* const* archetypes, size_t count, Tick now) noexcept
            : m_archetypes(archetypes)
            , m_archetypeCount(count)
            , m_now(now)
        {
        }

        ASTRA_FORCEINLINE Iterator begin() const noexcept
        {
            return Iterator(m_archetypes, m_archetypeCount, m_now);
        }

        ASTRA_FORCEINLINE ViewSentinel end() const noexcept
        {
            return ViewSentinel{};
        }

    private:
        Archetype* const* m_archetypes;
        size_t m_archetypeCount;
        Tick m_now;
    };

    template<typename Tuple>
    struct ViewIterableFromTuple;

    template<typename... Components>
    struct ViewIterableFromTuple<std::tuple<Components...>>
    {
        using type = ViewIterable<Components...>;
        using Iterator = typename type::Iterator;
    };

    template<typename Tuple>
    using ViewIterableFromTuple_t = typename ViewIterableFromTuple<Tuple>::type;

    template<typename Tuple>
    using ViewIteratorFromTuple_t = typename ViewIterableFromTuple<Tuple>::Iterator;

} // namespace Astra
