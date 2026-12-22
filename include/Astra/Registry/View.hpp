#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <memory>
#include <optional>
#include <tuple>
#include <vector>

#include "../Archetype/Archetype.hpp"
#include "../Archetype/ArchetypeManager.hpp"
#include "../Component/Component.hpp"
#include "../Container/SmallVector.hpp"
#include "../Core/Base.hpp"
#include "../Core/WorkScheduler.hpp"
#include "../Entity/Entity.hpp"
#include "ComponentStorage.hpp"
#include "EnabledRuns.hpp"
#include "ParallelPlan.hpp"
#include "Query.hpp"
#include "ViewIterator.hpp"

#include <bit>
#include <cstdint>

namespace Astra
{
    enum class QueryError { NotMatched, Empty, MultipleMatched };

    template<typename... QueryArgs>
    class View
    {
        static_assert(ValidQuery<QueryArgs...>, "View template arguments must be valid components or query modifiers");

        // Query type extraction - must be declared early for Iterator type
        using RequiredTypes = typename Detail::QueryClassifier<QueryArgs...>::RequiredComponents;
        using OptionalTypes = typename Detail::QueryClassifier<QueryArgs...>::OptionalComponents;
        using QueryBuilder = Astra::QueryBuilder<QueryArgs...>;  // qualified to avoid -Wchanges-meaning

        // ================= Enableable-components query filtering (spec §5) =================
        //
        // EnabledRequiredFilter: bare required enableable components (IncludeDisabled
        // opts out) -- drives run extraction + chunk skipping. EnabledOptionalFilter:
        // enableable Optional<T> -- pointer nulled per entity while disabled.
        //
        // HasEnabledFilter is the load-bearing compile-time gate: when it is false the
        // whole filtered path is never instantiated and ForEach/ParallelForEach/Size
        // compile to the exact pre-existing loops (invariant 1, zero cost when unused).
        using EnabledRequiredFilter = Detail::EnableableRequiredFilter_t<QueryArgs...>;
        using EnabledOptionalFilter = Detail::FilterEnableable_t<OptionalTypes>;

        static constexpr bool HasRequiredFilter = std::tuple_size_v<EnabledRequiredFilter> > 0;
        static constexpr bool HasOptionalFilter = std::tuple_size_v<EnabledOptionalFilter> > 0;
        static constexpr bool HasEnabledFilter  = HasRequiredFilter || HasOptionalFilter;

        // ================= Change-detection filters (spec 2026-09-10 §3.4) =================
        //
        // Changed<T>/Added<T> are match-only terms (T required, never yielded, zero
        // ViewAccess footprint) that reject whole chunks whose T column version is not
        // newer than the querying tick. HasChangeFilter is the compile-time gate, exactly
        // like HasEnabledFilter: a view naming no Changed/Added instantiates none of the
        // reject code. Iteration-only this stage: ForEach(ctx, fn) / Since(tick).ForEach.
        using ChangedTypes = typename Detail::QueryClassifier<QueryArgs...>::ChangedComponents;
        using AddedTypes   = typename Detail::QueryClassifier<QueryArgs...>::AddedComponents;
        static_assert(Detail::ChangeTermsAreRequired<QueryArgs...>,
            "Changed<T>/Added<T>: T must also be listed as a required component of this view "
            "(e.g. CreateView<const T, Changed<T>, ...>) -- filter what you fetch");
    public:
        static constexpr bool HasChangeFilter = (std::tuple_size_v<ChangedTypes> + std::tuple_size_v<AddedTypes>) > 0;
    private:
        // Any Changed<T>/Added<T> term over a change-TRACKED T: inside a chunk that
        // passed the version reject, that term is evaluated per entity from the tick
        // column (spec §3.4 step 3). False for every untracked change filter, which
        // stays chunk-granular and instantiates none of the per-entity mask code.
        template<typename Tuple> struct AnyTracked;
        template<typename... Ts> struct AnyTracked<std::tuple<Ts...>> : std::bool_constant<(IsChangeTrackedV<Ts> || ...)> {};
        static constexpr bool HasTrackedChangeTerm = AnyTracked<ChangedTypes>::value || AnyTracked<AddedTypes>::value;

        // Any yielded, non-const, change-tracked component: routes iteration through
        // the view-owned chunk loops (Archetype::ForEachStamped cannot yield Mut) and
        // switches the required yield to Mut<T>. False for every pre-existing view.
        template<typename Tuple> struct AnyTrackedYield;
        template<typename... Ts> struct AnyTrackedYield<std::tuple<Ts...>>
            : std::bool_constant<((Detail::IsMutableYield<Ts> && IsChangeTrackedV<Ts>) || ...)> {};
        static constexpr bool HasTrackedYield = AnyTrackedYield<RequiredTypes>::value || AnyTrackedYield<OptionalTypes>::value;

        // ================= Storage policies (spec 2026-10-01 s6) =================
        //
        // PlanTypes: every component the query names (through any modifier), const
        // stripped, deduplicated. m_kinds[PlanIndex<T>] is T's effective StorageKind in
        // this view's registry, resolved ONCE at construction: Table/Sparse from the
        // trait, Universal from the registry's Config (fixed for the registry's life).
        using PlanTypes       = Detail::QueryPlanTypes<QueryArgs...>;
        using WithTypes       = typename Detail::QueryClassifier<QueryArgs...>::WithComponents;
        using ExcludedTypes   = typename Detail::QueryClassifier<QueryArgs...>::ExcludedComponents;
        using AnyGroupTypes   = typename Detail::QueryClassifier<QueryArgs...>::AnyGroups;
        using OneOfGroupTypes = typename Detail::QueryClassifier<QueryArgs...>::OneOfGroups;
        static constexpr size_t NPlan      = std::tuple_size_v<PlanTypes>;
        static constexpr size_t NPlanSlots = NPlan == 0 ? 1 : NPlan;
        template<typename T>
        static constexpr size_t PlanIndex = Detail::TupleIndexOf<std::remove_const_t<T>, PlanTypes>::value;
    public:
        // Compile-time half of the plan: a Sparse-trait type anywhere in the query routes
        // every iteration surface through the storage path (spec s6.3, s6.5).
        static constexpr bool HasSparseArg = Detail::AnySparseTrait<PlanTypes>::value;
    private:
        // Any per-chunk filter at all: routes iteration through VisitChunkFiltered. A
        // Sparse argument always filters (presence words), so it joins the gate (s6.3).
        static constexpr bool HasChunkFilter = HasEnabledFilter || HasChangeFilter || HasSparseArg;

        // Sparse-trait members of the required (+ IncludeDisabled) and With<> sets --
        // the presence words a chunk must carry -- and of the Not<> set.
        using SparseRequiredTypes = Detail::FilterSparseTrait_t<decltype(std::tuple_cat(
            std::declval<RequiredTypes>(), std::declval<WithTypes>()))>;
        using SparseExcludedTypes = Detail::FilterSparseTrait_t<ExcludedTypes>;

        // Every required (+ IncludeDisabled) and With<> type, whatever its trait: a type of
        // ANY trait can be declared Universal by the registry's Config, which is known only
        // at run time. A suspended Universal (spec s4.4) must fail these terms.
        using NamedRequiredTypes = decltype(std::tuple_cat(
            std::declval<RequiredTypes>(), std::declval<WithTypes>()));

    public:
        explicit View(std::shared_ptr<ArchetypeManager> manager,
                      std::shared_ptr<IWorkScheduler> scheduler = nullptr) :
            m_archetypeManager(manager),
            m_scheduler(std::move(scheduler)),   // null => sequential fallback
            m_lastRefreshCounter(0),
            m_lastGeneration(0)
        {
            BuildStoragePlan();
            if (manager)
            {
                CollectArchetypes();
                m_lastRefreshCounter = m_archetypeManager->m_structuralChangeCounter.load(std::memory_order_acquire);
                m_lastGeneration = m_archetypeManager->m_generation;
                m_lastRemovalCounter = m_archetypeManager->m_archetypeRemovalCounter.load(std::memory_order_acquire);
            }
            // else: null manager -> empty/invalid view; all m_last* counters keep their
            // default-initialized 0 (View.hpp member initializers).
        }
        
        /**
         * Check if the View is still valid (Registry not destroyed)
         * @return true if the underlying ArchetypeManager is still alive
         */
        ASTRA_NODISCARD bool IsValid() const noexcept
        {
            return m_archetypeManager != nullptr;
        }

        /**
         * Invoke func(Entity, Components&...) -- or func(Components&...) (the
         * leading Entity is optional) -- for every entity matching this View.
         *
         * CONTRACT: structural mutation is NOT supported during this call. Do not
         * create or destroy entities, or add/remove components, from within func --
         * the Archetype/chunk pointers this loop walks are captured up front and are
         * not re-validated mid-iteration, so a direct structural change here is
         * undefined behavior. In-place edits to already-present component VALUES
         * (e.g. `pos.x += 1`) are fine.
         *
         * To change entity structure while iterating, record the changes into a
         * `CommandBuffer` and call `Execute()` AFTER this loop returns. Recording
         * into a CommandBuffer does not itself touch the ArchetypeManager, so a
         * properly deferred CommandBuffer never trips the Debug guard below.
         *
         * In Debug builds this is additionally enforced by an ASTRA_ASSERT that
         * compares the ArchetypeManager's structural-change counter before and
         * after the loop; the check (and the counter read) is compiled out
         * entirely in Release/Dist builds, so this contract carries zero Release
         * cost.
         *
         * Change detection (spec §3.4): a view with a Changed<T>/Added<T> filter
         * needs a "since" tick and refuses this overload at compile time -- call
         * ForEach(ctx, fn) from a SystemContext system, or Since(tick).ForEach(fn).
         */
        template<typename Func>
        ASTRA_FORCEINLINE void ForEach(Func&& func)
        {
            static_assert(!HasChangeFilter,
                "This view has a Changed<T>/Added<T> filter and needs a 'since' tick: call "
                "ForEach(ctx, fn) from a SystemContext system, or Since(tick).ForEach(fn).");
            ForEachSince(Tick{0}, std::forward<Func>(func));
        }

        /**
         * Tick-aware ForEach: `since` is taken from ctx.LastRun() (any TickContext --
         * SystemContext, or a test stand-in), so Changed<T>/Added<T> terms see exactly
         * what changed since this system last ran. Also valid on an unfiltered view.
         */
        template<TickContext Ctx, typename Func>
        ASTRA_FORCEINLINE void ForEach(const Ctx& ctx, Func&& func) { ForEachSince(ctx.LastRun(), std::forward<Func>(func)); }

        template<typename Func>
        ASTRA_FORCEINLINE void ParallelForEach(Func&& func)
        {
            static_assert(!HasChangeFilter,
                "This view has a Changed<T>/Added<T> filter and needs a 'since' tick: call "
                "ParallelForEach(ctx, fn) from a SystemContext system, or Since(tick).ParallelForEach(fn).");
            ParallelForEachSince(Tick{0}, std::forward<Func>(func));
        }

        template<TickContext Ctx, typename Func>
        ASTRA_FORCEINLINE void ParallelForEach(const Ctx& ctx, Func&& func) { ParallelForEachSince(ctx.LastRun(), std::forward<Func>(func)); }

        /**
         * Explicit-tick form for Registry&-only systems and tests:
         * `view.Since(tick).ForEach(fn)` iterates with Changed<T>/Added<T> evaluated
         * against `tick`. A thin non-owning handle over this view; use it immediately.
         */
        class SinceView
        {
        public:
            SinceView(View& v, Tick since) noexcept : m_view(&v), m_since(since) {}
            template<typename Func> void ForEach(Func&& func)         { m_view->ForEachSince(m_since, std::forward<Func>(func)); }
            template<typename Func> void ParallelForEach(Func&& func) { m_view->ParallelForEachSince(m_since, std::forward<Func>(func)); }
        private:
            View* m_view;
            Tick  m_since;
        };
        ASTRA_NODISCARD SinceView Since(Tick since) noexcept { return SinceView(*this, since); }

    private:
        // ForEach with an explicit "since" tick: the one stamped walk behind
        // ForEach(fn), ForEach(ctx, fn) and Since(tick).ForEach(fn).
        template<typename Func>
        ASTRA_FORCEINLINE void ForEachSince(Tick since, Func&& func) { ForEachBody<true>(since, std::forward<Func>(func)); }

        // ParallelForEach with an explicit "since" tick (see ForEachSince). In Debug the whole
        // walk, dispatch included, is checked for a structural change made by the body.
        template<typename Func>
        ASTRA_FORCEINLINE void ParallelForEachSince(Tick since, Func&& func)
        {
            if (!m_archetypeManager) ASTRA_UNLIKELY
                return;  // Registry destroyed

            EnsureArchetypes();
            if (UsesStoragePath())
                ResolveStores();     // on this thread, before any worker reads m_stores

#ifdef ASTRA_BUILD_DEBUG
            // Captured after EnsureArchetypes() so its own refresh is not mistaken for a change.
            const uint32_t debugStartStructural = m_archetypeManager->m_structuralChangeCounter.load(std::memory_order_acquire);
            const uint32_t debugStartSparse = m_archetypeManager->GetSparseStructuralCounter();
#endif
            ParallelForEachSinceImpl(since, func);
#ifdef ASTRA_BUILD_DEBUG
            AssertNoStructuralChangeInParallelWalk(debugStartStructural, debugStartSparse);
#endif
        }

        // The archetypes are refreshed and the stores resolved by the caller.
        template<typename Func>
        ASTRA_FORCEINLINE void ParallelForEachSinceImpl(Tick since, Func& func)
        {
            if (m_archetypes.empty()) ASTRA_UNLIKELY
                return;

            auto adapted = MakeEntityOptionalAdapter(func);
            if constexpr (HasSparseArg)
            {
                // s6.2/s6.5: no Table-kind required argument and a required Sparse one =>
                // the smallest required set drives; an empty required set matches nothing.
                const SparseDriver d = PickSparseDriver();
                if (d.empty)
                    return;
                if (d.set)
                {
                    ParallelSparseDriven(d.set, adapted, since);
                    return;
                }
            }

            // Quick check: if we have very few matching entities, don't even try parallel
            size_t quickCount = 0;
            for (Archetype* archetype : m_archetypes)
            {
                quickCount += archetype->GetEntityCount();
            }

            // One view shape must run serially: see RunsSeriallyOnly.
            if (RunsSeriallyOnly())
                return ForEachSince(since, adapted);

            // Entity ranges. Serial (the stamped ForEach walk, before any planning, so no chunk
            // is stamped twice) without a scheduler, with one worker, or below kParallelMinEntities.
            const uint32_t workers = m_scheduler ? m_scheduler->WorkerCount() : 0;
            if (workers <= 1 || quickCount < Detail::kParallelMinEntities)
                return ForEachSince(since, adapted);

            const Tick now = m_archetypeManager->CurrentTick();
            ParallelWork work;
            PlanParallelWork(now, since, workers, work);
            const size_t items = work.plan.ItemCount();
            if (items < 2)
            {
                for (size_t w = 0; w < items; ++w)
                    RunParallelItem<false>(work, w, adapted, now, since);
                return;
            }
            // Items are already sized: minBatch 1, so the scheduler does not group them again.
            m_scheduler->ParallelFor(items, 1,
                [&](size_t begin, size_t end, uint32_t /*worker*/)
                {
                    for (size_t w = begin; w < end; ++w)
                        RunParallelItem<true>(work, w, adapted, now, since);
                });
        }

    public:
        /**
         * Like ParallelForEach, but threads a per-work-item sub-context to the body
         * (the machinery behind SystemContext::ParallelForEach). For each work item
         * at FLAT index `w`, builds `auto sub = factory(w);` and invokes
         * `body(entity, components..., sub)` for every entity of that item. The
         * factory runs ON the worker executing the item, so a sub-context whose
         * recorder is a per-thread CommandBuffer records into THAT worker's own
         * buffer.
         *
         * WORK ITEMS. Phase 1, on the calling thread: every chunk is decided with
         * the serial walk's own tests (change version reject, whole-chunk enabled
         * reject, Sparse/Universal per-chunk constraints) and every visited chunk
         * gets the serial walk's chunk-level stamp, before any body runs. The
         * visited chunks are cut into 64-aligned entity ranges and grouped, in
         * walk order, into items of at most Detail::ParallelGrain(visited slots,
         * WorkerCount()) entities (ParallelPlan.hpp); an item may span chunks and
         * archetypes, and two items may share a chunk. Phase 2, on the workers:
         * each item walks its ranges with per-entity work only (Mut<T> marks,
         * Universal page stamps through their relaxed-atomic arm, the per-entity
         * change and enabled filters over the item's own slots). A Sparse-driven
         * view keeps fixed items of Detail::SparseParallelItemEntries() entries of
         * the driving set. One shape runs serially as one item: an untracked
         * Universal U in a Changed<U>/Added<U> term yielded non-const
         * (RunsSeriallyOnly).
         *
         * The item boundaries, and so `w` and the returned count, depend on
         * WorkerCount(): do not store `w` or compare it across machines. The order
         * deferred commands are applied in does not depend on it.
         *
         * Because phase 1 runs first, an owner-thread Modified<T> made by a body
         * cannot make a later chunk pass a Changed<T> term in the same call, also
         * when the items then run inline.
         *
         * DETERMINISM (critical): the factory argument is the FLAT work-item
         * index `w`, NOT a per-archetype chunk index. Two items of different
         * archetypes (or of the same chunk) must never share an index: each
         * sub-context restarts its recordSequence at 0, so equal indices would give
         * their commands equal {insertionOrder, iterationIndex, ...} keys and the
         * flush's stable-sort tiebreak would be non-deterministic. Items are
         * numbered along the walk (archetypes in view order, chunks ascending,
         * ranges ascending), so `w` is unique across the view and increases with
         * the walk order.
         *
         * Unlike ParallelForEach, the no-scheduler / below-threshold case does NOT
         * delegate to ForEach (which has no per-item sub-context): it builds the
         * same plan (with one worker when there is no scheduler) and walks its
         * items INLINE IN FLAT ORDER. Both paths run every item through one
         * `runItem(w)` local, so they cannot drift.
         *
         * RETURNS the number of work items processed -- i.e. the count of
         * distinct flat indices `w` in [0, items)
         * the factory could have been called with, IDENTICAL on the scheduler-
         * dispatch and inline paths (both process every item). Every
         * early-return path returns 0; the serial-only shape runs one item and
         * returns 1. SystemContext::ParallelForEach uses this
         * to advance its per-scope iterationIndex band by exactly the number of
         * distinct iterationIndex values this call could have stamped, keeping
         * deferred-command SortKeys globally unique across sequential calls.
         * Callers that ignore the return value are unaffected (additive).
         *
         * Change detection (spec §3.4): a change-filtered view needs a "since"
         * tick -- SystemContext::ParallelForEach calls the Tick-taking overload
         * below; this one is compile-time refused on such a view.
         */
        template<typename Factory, typename Body>
        ASTRA_FORCEINLINE size_t ParallelForEachWithContext(Factory&& factory, Body&& body)
        {
            static_assert(!HasChangeFilter,
                "This view has a Changed<T>/Added<T> filter and needs a 'since' tick: call "
                "ParallelForEachWithContext(since, factory, body) (SystemContext::ParallelForEach does).");
            return ParallelForEachWithContext(Tick{0}, std::forward<Factory>(factory), std::forward<Body>(body));
        }

        /**
         * ParallelForEachWithContext with an explicit "since" tick for the view's
         * Changed<T>/Added<T> terms (ignored by an unfiltered view). Same contract
         * and return value as the two-argument form above.
         */
        template<typename Factory, typename Body>
        ASTRA_FORCEINLINE size_t ParallelForEachWithContext(Tick since, Factory&& factory, Body&& body)
        {
            if (!m_archetypeManager) ASTRA_UNLIKELY
                return 0;  // Registry destroyed

            EnsureArchetypes();
            if (UsesStoragePath())
                ResolveStores();     // on this thread, before any worker reads m_stores

#ifdef ASTRA_BUILD_DEBUG
            const uint32_t debugStartStructural = m_archetypeManager->m_structuralChangeCounter.load(std::memory_order_acquire);
            const uint32_t debugStartSparse = m_archetypeManager->GetSparseStructuralCounter();
#endif
            const size_t items = ParallelForEachWithContextImpl(since, factory, body);
#ifdef ASTRA_BUILD_DEBUG
            AssertNoStructuralChangeInParallelWalk(debugStartStructural, debugStartSparse);
#endif
            return items;
        }

    private:
        // The archetypes are refreshed and the stores resolved by the caller.
        template<typename Factory, typename Body>
        ASTRA_FORCEINLINE size_t ParallelForEachWithContextImpl(Tick since, Factory& factory, Body& body)
        {
            if (m_archetypes.empty()) ASTRA_UNLIKELY
                return 0;

            if constexpr (HasSparseArg)
            {
                const SparseDriver d = PickSparseDriver();
                if (d.empty)
                    return 0;
                if (d.set)
                    return ParallelSparseDrivenWithContext(d.set, since, factory, body);
            }

            size_t quickCount = 0;
            for (Archetype* archetype : m_archetypes)
            {
                quickCount += archetype->GetEntityCount();
            }

            // The serial-only shape (see RunsSeriallyOnly): one sub-context, the serial walk.
            if (RunsSeriallyOnly())
            {
                auto sub = factory(0u);
                auto wrapped = [&body, &sub](Astra::Entity e, auto&&... comps)
                {
                    body(e, std::forward<decltype(comps)>(comps)..., sub);
                };
                ForEachSince(since, wrapped);
                return 1;
            }

            // Entity ranges. The plan is always built (one worker without a scheduler), so the
            // inline path and the dispatch path walk the same items.
            const uint32_t schedulerWorkers = m_scheduler ? m_scheduler->WorkerCount() : 1;
            const uint32_t workers = schedulerWorkers == 0 ? 1 : schedulerWorkers;
            const Tick now = m_archetypeManager->CurrentTick();
            ParallelWork work;
            PlanParallelWork(now, since, workers, work);
            const size_t items = work.plan.ItemCount();

            // `par`: the item runs on a worker beside others (shared locations take their
            // relaxed-atomic arm), or inline on the calling thread.
            auto runItem = [&](size_t w, auto par)
            {
                auto sub = factory(static_cast<uint32_t>(w));
                auto wrapped = [&body, &sub](Astra::Entity e, auto&&... comps)
                {
                    body(e, std::forward<decltype(comps)>(comps)..., sub);
                };
                RunParallelItem<decltype(par)::value>(work, w, wrapped, now, since);
            };

            if (workers <= 1 || quickCount < Detail::kParallelMinEntities || items < 2)
            {
                for (size_t w = 0; w < items; ++w)
                    runItem(w, std::false_type{});
                return items;
            }
            m_scheduler->ParallelFor(items, 1,
                [&](size_t begin, size_t end, uint32_t /*worker*/)
                {
                    for (size_t w = begin; w < end; ++w)
                        runItem(w, std::true_type{});
                });
            return items;
        }

    public:
        ASTRA_NODISCARD size_t Size() noexcept
        {
            static_assert(!HasChangeFilter, "Changed<T>/Added<T> views are iteration-only this stage: Size/Empty/Contains/Get/Single/range-for need a tick; use ForEach(ctx, fn) or Since(tick).ForEach(fn)");
            if (!m_archetypeManager) ASTRA_UNLIKELY
                return 0;  // Registry destroyed

            EnsureArchetypes();

            size_t total = 0;
            if (!HasRequiredFilter && !UsesStoragePath())
            {
                // No required enableable filter: entity count is unaffected by
                // disabled bits (optional filtering never removes entities), so
                // this is the pre-existing sum (invariant 1). A view naming a Universal
                // type is on the storage path: a suspended Universal (spec s4.4) holds
                // for no entity, so the plain entity count would overcount.
                for (Archetype* archetype : m_archetypes)
                {
                    total += archetype->GetEntityCount();
                }
            }
            else
            {
                if (UsesStoragePath())
                    ResolveStores();
                for (Archetype* archetype : m_archetypes)
                {
                    total += SizeFiltered(archetype);
                }
            }
            return total;
        }

        ASTRA_NODISCARD bool Empty() noexcept
        {
            static_assert(!HasChangeFilter, "Changed<T>/Added<T> views are iteration-only this stage: Size/Empty/Contains/Get/Single/range-for need a tick; use ForEach(ctx, fn) or Since(tick).ForEach(fn)");
            return Size() == 0;
        }

        ASTRA_NODISCARD bool Contains(Entity e) const
        {
            static_assert(!HasChangeFilter, "Changed<T>/Added<T> views are iteration-only this stage: Size/Empty/Contains/Get/Single/range-for need a tick; use ForEach(ctx, fn) or Since(tick).ForEach(fn)");
            return VisibleRecord(e) != nullptr;
        }

        // ============= Range-based for loop support =============

        /**
         * Iterator type for range-based for loops.
         * Uses the required components from the query.
         */
        using Iterator = ViewIteratorFromTuple_t<RequiredTypes>;

        /**
         * Begin iterator for range-based for loop.
         * Ensures archetypes are up-to-date before returning iterator.
         */
        ASTRA_FORCEINLINE Iterator begin()
        {
            static_assert(!HasChangeFilter, "Changed<T>/Added<T> views are iteration-only this stage: Size/Empty/Contains/Get/Single/range-for need a tick; use ForEach(ctx, fn) or Since(tick).ForEach(fn)");
            // Ruling I: ViewIterator yields plain T&, which cannot mark a change-
            // tracked entity's `changed` tick -- every write through range-for would
            // be an exact-tier false negative. Refuse at compile time (same precedent
            // as the enableable filter below); teaching the iterator to yield Mut<T>
            // is a recorded follow-up.
            static_assert(!HasTrackedYield,
                "range-for over a change-tracked component requested non-const is not supported: the iterator yields T& "
                "and cannot mark the entity's changed tick. Use ForEach(fn) (yields Mut<T>), or request `const T` for a read-only walk.");
            // Range-based for cannot honor the enableable disabled-bit filter:
            // ViewIterator has no access to the per-chunk disabled words, so
            // `for (auto x : view)` would visit disabled entities that
            // ForEach()/Size() skip -- the two surfaces would silently disagree
            // (IM-7). Refuse at compile time when a REQUIRED enableable filter is
            // active; the body of this non-template member is only instantiated
            // when begin() is actually used, so ForEach()/Size()-only usage of
            // such a View still compiles. Optional-only enableable filters are
            // NOT gated: range-for never yields optional components and the
            // visited entity set is identical to ForEach()'s, so they do not
            // diverge.
            static_assert(!HasRequiredFilter,
                "Range-based for over a View with a required enableable-component filter is not "
                "supported: it would bypass disabled-bit filtering and disagree with ForEach()/Size(). "
                "Use ForEach() or ParallelForEach() instead.");

            if (!m_archetypeManager) ASTRA_UNLIKELY
                return Iterator{};   // empty iterator: no archetypes, enters (and stamps) no chunk

            EnsureArchetypes();
            // The iterator carries the current tick so it can apply the coarse
            // change-detection stamp on every chunk it enters (non-const yields only).
            // A Sparse argument (or a Universal member here) is walked in matching runs through
            // the view's hooks; the required-enableable refusal above is unchanged and a required
            // Sparse argument does not trigger it. One construction site, with the hook setup out
            // of line: with two inlined constructions MSVC stopped keeping the column bases of a
            // 3+ component range-for in registers and reloaded them on every entity.
            const ViewIterHooks* hooks = UsesStoragePath() ? PrepareIterHooks() : nullptr;
            return Iterator(m_archetypes.data(), m_archetypes.size(), m_archetypeManager->CurrentTick(), hooks);
        }

        /**
         * End sentinel for range-based for loop.
         */
        ASTRA_FORCEINLINE ViewSentinel end() const noexcept
        {
            static_assert(!HasChangeFilter, "Changed<T>/Added<T> views are iteration-only this stage: Size/Empty/Contains/Get/Single/range-for need a tick; use ForEach(ctx, fn) or Since(tick).ForEach(fn)");
            // See begin() (Ruling I): the iterator cannot mark a tracked entity.
            static_assert(!HasTrackedYield,
                "range-for over a change-tracked component requested non-const is not supported: the iterator yields T& "
                "and cannot mark the entity's changed tick. Use ForEach(fn) (yields Mut<T>), or request `const T` for a read-only walk.");
            // See begin(): range-for is compile-time refused on required
            // enableable-filtered views so it cannot silently diverge from
            // ForEach()/Size() (IM-7).
            static_assert(!HasRequiredFilter,
                "Range-based for over a View with a required enableable-component filter is not "
                "supported: it would bypass disabled-bit filtering and disagree with ForEach()/Size(). "
                "Use ForEach() or ParallelForEach() instead.");
            return ViewSentinel{};
        }

    private:
        // Random-access yield shape: each required -> a pointer (const preserved),
        // or a by-value Mut<R> for a non-const change-tracked R; each optional -> a
        // pointer. Mirrors ForEach's yielded arguments.
        template<typename R>
        using AccessElement = std::conditional_t<Detail::IsMutableYield<R> && IsChangeTrackedV<R>, Mut<R>, R*>;

        template<typename ReqTuple, typename OptTuple> struct AccessTupleImpl;
        template<typename... R, typename... O>
        struct AccessTupleImpl<std::tuple<R...>, std::tuple<O...>>
        {
            using type = std::tuple<AccessElement<R>..., O*...>;
        };

        template<typename R>
        ASTRA_FORCEINLINE AccessElement<R> BindRequired(const EntityRecord* rec) const
        {
            using Bare = std::remove_const_t<R>;
            if constexpr (Detail::IsMutableYield<R> && IsChangeTrackedV<R>)
            {
                // Handing out the Mut does not mark; its first mutable use does, with
                // the tick current at this call.
                const int col = rec->archetype->GetColumnMeta().idToColumn[TypeID<Bare>::Value()];
                return Mut<R>(rec->archetype->template GetComponent<Bare>(rec->location),
                              rec->chunk->GetTicks(col) + rec->location.GetEntityIndex(),
                              m_archetypeManager->CurrentTick());
            }
            else
            {
                return rec->archetype->template GetComponent<Bare>(rec->location);   // Bare* -> R* (adds const if any)
            }
        }
        template<typename O>
        ASTRA_FORCEINLINE O* BindOptional(const EntityRecord* rec) const
        {
            using Bare = std::remove_const_t<O>;
            if (!rec->archetype->template HasComponent<Bare>())
                return nullptr;
            if constexpr (IsEnableableV<Bare>)
            {
                const ArchetypeColumnMeta& cm = rec->archetype->GetColumnMeta();
                if (rec->chunk->IsDisabled(cm.idToColumn[TypeID<Bare>::Value()], rec->location.GetEntityIndex()))
                    return nullptr;
            }
            if constexpr (Detail::IsMutableYield<O> && IsChangeTrackedV<O>)
            {
                // Plan deviation 5: a present non-const tracked optional is a raw O*,
                // so it marks the entity unconditionally (see MarkTrackedOptional).
                const int col = rec->archetype->GetColumnMeta().idToColumn[TypeID<Bare>::Value()];
                rec->chunk->GetTicks(col)[rec->location.GetEntityIndex()].changed = m_archetypeManager->CurrentTick();
            }
            return rec->archetype->template GetComponent<Bare>(rec->location);
        }

        template<typename... R, typename... O, size_t... Ri, size_t... Oi>
        ASTRA_FORCEINLINE auto MakeAccessTuple(const EntityRecord* rec,
                                               std::tuple<R...>, std::tuple<O...>,
                                               std::index_sequence<Ri...>, std::index_sequence<Oi...>) const
        {
            return typename AccessTupleImpl<RequiredTypes, OptionalTypes>::type{
                BindRequired<std::tuple_element_t<Ri, RequiredTypes>>(rec)...,
                BindOptional<std::tuple_element_t<Oi, OptionalTypes>>(rec)...
            };
        }

        // Get()'s stamp: the optional-presence array is built from the entity's own
        // archetype, then the shared per-chunk stamp is applied to its chunk.
        template<size_t... Oi>
        ASTRA_FORCEINLINE void StampForGet(const EntityRecord* rec, std::index_sequence<Oi...> optSeq) const
        {
            std::array<bool, sizeof...(Oi)> hasOptional =
            {
                rec->archetype->template HasComponent<std::tuple_element_t<Oi, OptionalTypes>>()...
            };
            StampChunkForYields(rec->chunk, rec->archetype->GetColumnMeta(), hasOptional, m_archetypeManager->CurrentTick(),
                                std::make_index_sequence<std::tuple_size_v<RequiredTypes>>{}, optSeq);
        }

    public:
        using AccessTuple = typename AccessTupleImpl<RequiredTypes, OptionalTypes>::type;

        /**
         * Filter-aware random access: returns pointers to the yielded components for
         * `e` (required -> T*, or Mut<T> for a non-const change-tracked T; Optional ->
         * T*), or Err(NotMatched) if `e` is absent, dead, filtered out, or disabled
         * under this view's enabled filter. The pointers point INTO live chunk storage
         * and are invalidated by any structural change (create/destroy/add/remove/
         * defragment) — do not retain them across one. In-place value edits through
         * the pointers are fine.
         *
         * Change detection: a NON-CONST requested component stamps the entity's chunk
         * (that column's coarse version) on the way out, even on a `const View` -- and
         * a change-tracked one is handed out as Mut<T>, which marks the entity on use.
         * The Mut<T> carries the tick current when Get() ran: a handle retained across
         * AdvanceTick() marks with that older tick, so do not keep one across frames
         * (mark later writes with Registry::Modified<T>). All-const requests stamp
         * nothing.
         */
        ASTRA_NODISCARD Result<AccessTuple, QueryError> Get(Entity e) const
        {
            static_assert(!HasChangeFilter, "Changed<T>/Added<T> views are iteration-only this stage: Size/Empty/Contains/Get/Single/range-for need a tick; use ForEach(ctx, fn) or Since(tick).ForEach(fn)");
            if (UsesStoragePath())
                return GetStorageImpl(e, std::make_index_sequence<std::tuple_size_v<RequiredTypes>>{},
                                      std::make_index_sequence<std::tuple_size_v<OptionalTypes>>{});
            const EntityRecord* rec = VisibleRecord(e);
            if (!rec) ASTRA_UNLIKELY
                return Result<AccessTuple, QueryError>::Err(QueryError::NotMatched);
            // Coarse change-detection stamp (spec §3.3): a non-const request is a
            // write, so stamp the entity's chunk for every non-const yielded column
            // that is present. All-const request: compiles to nothing.
            StampForGet(rec, std::make_index_sequence<std::tuple_size_v<OptionalTypes>>{});
            return Result<AccessTuple, QueryError>::Ok(
                MakeAccessTuple(rec, RequiredTypes{}, OptionalTypes{},
                                std::make_index_sequence<std::tuple_size_v<RequiredTypes>>{},
                                std::make_index_sequence<std::tuple_size_v<OptionalTypes>>{}));
        }

        /**
         * Filter-aware exactly-one-match accessor: Err(Empty) if no entity
         * matches this view, Err(MultipleMatched) if more than one does,
         * otherwise Ok(Get(the one match)). Non-const because it reuses the
         * ForEach walk (which calls EnsureArchetypes()).
         *
         * Change detection (spec §3.3 row 2, Ruling E): a non-const requested
         * component stamps the returned entity's chunk (and a change-tracked one
         * comes back as Mut<T>, marking on use) -- exactly Get()'s behaviour, because
         * the one match is materialised through Get(). Only the RETURNED entity's
         * chunk is stamped; the count/locate walk below runs UNSTAMPED
         * (ForEachBody<false>) because counting is not a write -- so nothing is
         * marked on the Empty / MultipleMatched paths, and no chunk other than
         * the returned entity's is marked on success.
         */
        ASTRA_NODISCARD Result<AccessTuple, QueryError> Single()
        {
            static_assert(!HasChangeFilter, "Changed<T>/Added<T> views are iteration-only this stage: Size/Empty/Contains/Get/Single/range-for need a tick; use ForEach(ctx, fn) or Since(tick).ForEach(fn)");
            Entity found{};
            size_t count = 0;
            // Tick{0} is inert: Single() is refused above on change-filtered views.
            ForEachBody<false>(Tick{0}, [&](Entity e, auto&&...) { if (count == 0) found = e; ++count; });
            if (count == 0) ASTRA_UNLIKELY
                return Result<AccessTuple, QueryError>::Err(QueryError::Empty);
            if (count > 1) ASTRA_UNLIKELY
                return Result<AccessTuple, QueryError>::Err(QueryError::MultipleMatched);
            return Get(found);   // exactly one visible match; Get re-validates, materializes AND stamps its chunk
        }

    private:
        // The record iff `e` is alive AND structurally matches this view AND is
        // enabled-visible; else nullptr. No EnsureArchetypes needed — matching is
        // tested against the entity's OWN archetype mask.
        ASTRA_NODISCARD const EntityRecord* VisibleRecord(Entity e) const
        {
            if (UsesStoragePath())
            {
                StoreArray st{};
                return VisibleRecordWith(e, st);
            }
            if (!m_archetypeManager) ASTRA_UNLIKELY return nullptr;
            const EntityRecord* rec = m_archetypeManager->GetEntityRecord(e);
            if (!rec) return nullptr;   // dead/absent (GetEntityRecord checks version + archetype)
            if (!MatchesArchetype(rec->archetype->GetMask())) return nullptr;
            if constexpr (HasRequiredFilter)
            {
                if (!EnabledVisible(rec)) return nullptr;
            }
            return rec;
        }

        // False iff any required enableable component is DISABLED for this entity.
        // Only instantiated when HasRequiredFilter (guarded at the call site).
        ASTRA_NODISCARD bool EnabledVisible(const EntityRecord* rec) const
        {
            return EnabledVisibleImpl(rec, EnabledRequiredFilter{});
        }
        template<typename... Fs>
        ASTRA_NODISCARD bool EnabledVisibleImpl(const EntityRecord* rec, std::tuple<Fs...>) const
        {
            const ArchetypeColumnMeta& cm = rec->archetype->GetColumnMeta();
            const size_t idx = rec->location.GetEntityIndex();
            bool disabled = false;
            ((disabled = disabled || rec->chunk->IsDisabled(cm.idToColumn[TypeID<Fs>::Value()], idx)), ...);
            return !disabled;
        }

        // Effective kind of one named type, from masks only: Universal iff the registry
        // declared it so (ComponentStorage::IsDeclaredUniversal tests the declaration mask
        // and reads no descriptor, so it is valid before T is registered); otherwise the
        // trait decides.
        template<typename T>
        StorageKind ResolveKind(ComponentStorage* storage) const
        {
            if (storage && storage->HasUniversals() && storage->IsDeclaredUniversal(TypeID<T>::Value()))
                return StorageKind::Universal;
            return Detail::IsSparseArgV<T> ? StorageKind::Sparse : StorageKind::Table;
        }

        void BuildStoragePlan()
        {
            m_kinds.fill(StorageKind::Table);
            m_matchRequired = QueryBuilder::GetTableRequiredMask();
            m_matchExcluded = QueryBuilder::GetTableExcludedMask();
            m_anyUniversal = false;

            ComponentStorage* storage = m_archetypeManager ? m_archetypeManager->GetComponentStorage() : nullptr;
            [&]<typename... Ts>(std::tuple<Ts...>*)
            {
                ((m_kinds[PlanIndex<Ts>] = ResolveKind<Ts>(storage)), ...);
            }(static_cast<PlanTypes*>(nullptr));

            // A Universal member is in no archetype mask: it leaves both masks.
            [&]<typename... Ts>(std::tuple<Ts...>*)
            {
                ((m_kinds[PlanIndex<Ts>] == StorageKind::Universal
                    ? (m_anyUniversal = true,
                       m_matchRequired.Reset(TypeID<Ts>::Value()),
                       m_matchExcluded.Reset(TypeID<Ts>::Value()))
                    : void()), ...);
            }(static_cast<PlanTypes*>(nullptr));

            m_matchCount = m_matchRequired.Count();
        }

        // Archetype-level match against the plan's runtime masks: QueryBuilder::Matches
        // with the Sparse/Universal members taken out (spec s6.1).
        ASTRA_NODISCARD bool MatchesArchetype(const ComponentMask& mask) const
        {
            if (!mask.HasAll(m_matchRequired))
                return false;
            if ((mask & m_matchExcluded).Any())
                return false;
            return GroupsPass(mask);
        }

        // One resolved store per plan type (the storage path, below, resolves them). Refreshed
        // on the walking thread before any chunk is visited and before any parallel dispatch:
        // slots are acquired lazily (s3.2), so a sparse set may appear after the view was
        // built. Workers only read.
        struct StoreRef
        {
            int              slot = -1;            // sparse slot (Sparse; enableable Universal's mirror); -1 = none
            SparseSet*       sparse = nullptr;     // Sparse kind with a slot
            UniversalColumn* universal = nullptr;  // Universal kind
        };
        using StoreArray = std::array<StoreRef, NPlanSlots>;

        // Verdict of one Any/OneOf group (spec s6.3): how many members are KNOWN to be held --
        // Table members in the archetype mask, plus, at chunk level, every Universal member
        // whose column is live (a live column holds every entity; a suspended one, after a
        // module unload, none: spec s4.4) -- and whether Sparse members leave the rest to a
        // per-entity test. For a pure-Table group this is exactly QueryBuilder's mask test.
        // At archetype level (`st == nullptr`) the Universal members are only COUNTED as
        // undecided (`universal`): the cached archetype list must not depend on a column's
        // state, which a module unload or a refill changes without an archetype event, so it
        // keeps every archetype that could match and the chunk filter decides (final review M3).
        struct GroupVerdict { uint32_t known = 0; uint32_t universal = 0; bool hasSparse = false; };

        template<typename T>
        void CountGroupMember(const ComponentMask& mask, const StoreArray* st, GroupVerdict& v) const
        {
            switch (m_kinds[PlanIndex<T>])
            {
            case StorageKind::Table:     v.known += mask.Test(TypeID<std::remove_const_t<T>>::Value()) ? 1u : 0u; break;
            case StorageKind::Universal:
                if (!st)
                    ++v.universal;
                else if ((*st)[PlanIndex<T>].universal)
                    ++v.known;
                break;
            case StorageKind::Sparse:    v.hasSparse = true; break;
            }
        }

        template<typename Group>
        GroupVerdict GroupVerdictOf([[maybe_unused]] const ComponentMask& mask, [[maybe_unused]] const StoreArray* st) const
        {
            GroupVerdict v;
            [&]<typename... Ts>(std::tuple<Ts...>*) { (CountGroupMember<Ts>(mask, st, v), ...); }(static_cast<Group*>(nullptr));
            return v;
        }

        // Any: a member is known, or a Universal / Sparse member may supply it.
        template<typename G>
        bool AnyGroupPasses(const ComponentMask& mask) const
        {
            const GroupVerdict v = GroupVerdictOf<G>(mask, nullptr);
            return v.known > 0 || v.universal > 0 || v.hasSparse;
        }
        // OneOf: exactly one could be held -- at most one known, and some member left to be
        // the one when none is (a Universal member counts once its column state is known).
        template<typename G>
        bool OneOfGroupPasses(const ComponentMask& mask) const
        {
            const GroupVerdict v = GroupVerdictOf<G>(mask, nullptr);
            return v.known == 1 || (v.known == 0 && (v.universal > 0 || v.hasSparse));
        }
        template<typename... Gs>
        bool AnyGroupsPass([[maybe_unused]] const ComponentMask& mask, std::tuple<Gs...>*) const { return (AnyGroupPasses<Gs>(mask) && ...); }
        template<typename... Gs>
        bool OneOfGroupsPass([[maybe_unused]] const ComponentMask& mask, std::tuple<Gs...>*) const { return (OneOfGroupPasses<Gs>(mask) && ...); }

        ASTRA_NODISCARD bool GroupsPass(const ComponentMask& mask) const
        {
            return AnyGroupsPass(mask, static_cast<AnyGroupTypes*>(nullptr))
                && OneOfGroupsPass(mask, static_cast<OneOfGroupTypes*>(nullptr));
        }

        struct ArchetypeEntityCountComparator
        {
            bool operator()(Archetype* a, Archetype* b) const
            {
                return a->GetEntityCount() > b->GetEntityCount();
            }
        };

        void EnsureArchetypes()
        {
            if (!m_archetypeManager) ASTRA_UNLIKELY
                return;  // Registry destroyed

            uint32_t currentCounter = m_archetypeManager->m_structuralChangeCounter.load(std::memory_order_acquire);
            if (m_lastRefreshCounter == currentCounter)
            {
                return;
            }

            uint32_t removalCounter = m_archetypeManager->m_archetypeRemovalCounter.load(std::memory_order_acquire);
            if (m_lastGeneration == 0 || removalCounter != m_lastRemovalCounter)
            {
                // Archetypes were removed (or first refresh): cached pointers
                // may be stale — rebuild the whole list.
                CollectArchetypes();
                m_lastRemovalCounter = removalCounter;
            }
            else
            {
                auto newArchetypes = m_archetypeManager->GetArchetypesSince(m_lastGeneration);
                for (Archetype* arch : newArchetypes)
                {
                    if (MatchesArchetype(arch->GetMask()))
                    {
                        m_archetypes.push_back(arch);
                    }
                }
                std::sort(m_archetypes.begin(), m_archetypes.end(), ArchetypeEntityCountComparator{});
            }

            m_lastRefreshCounter = currentCounter;
            m_lastGeneration = m_archetypeManager->m_generation;
        }

        void CollectArchetypes()
        {
            m_archetypes.clear();
            if (!m_archetypeManager) ASTRA_UNLIKELY
            {
                return;  // Registry destroyed
            }

            auto archetypes = m_archetypeManager->GetArchetypes();

            m_archetypes.reserve(archetypes.size());

            for (Archetype* archetype : archetypes)
            {
                // NOTE: empty archetypes are deliberately KEPT — they may gain
                // entities later without any archetype-creation event, and
                // iterating an empty archetype is free (zero-count chunks).
                if (archetype->GetComponentCount() < m_matchCount) ASTRA_UNLIKELY
                {
                    continue;
                }
                if (MatchesArchetype(archetype->GetMask()))
                {
                    m_archetypes.push_back(archetype);
                }
            }

            std::sort(m_archetypes.begin(), m_archetypes.end(), ArchetypeEntityCountComparator{});
        }

        // Wrap a user callback so it can be invoked as (Entity, Comps&...): if the
        // callback also accepts the leading Entity, forward it; otherwise drop it.
        // Additive: an existing (Entity, Comps...) body hits the first branch and is
        // called identically. Resolves once per fixed component pack (per view type).
        template<typename Func>
        ASTRA_FORCEINLINE static auto MakeEntityOptionalAdapter(Func&& func)
        {
            return [&func](Astra::Entity e, auto&&... comps)
            {
                if constexpr (std::is_invocable_v<Func&, Astra::Entity, decltype(comps)...>)
                    func(e, std::forward<decltype(comps)>(comps)...);
                else if constexpr (std::is_invocable_v<Func&, decltype(comps)...>)
                    func(std::forward<decltype(comps)>(comps)...);
                else
                    static_assert(sizeof(Func) == 0,
                        "View callback must be invocable as (Entity, Comps&...) or (Comps&...). "
                        "Component params must be 'T&' (write) or 'const T&' (read); "
                        "Optional<T> supplies a 'T*' argument. "
                        "A change-tracked non-const component is yielded as Mut<T> (converts to T&; use .Read()/.Write()/.SetIfNeq()).");
            };
        }

        // Coarse change-detection stamp for a chunk this view is about to iterate:
        // every non-const required column, plus every non-const optional column that
        // is PRESENT on this archetype. Compiles to nothing for an all-const view:
        // the if constexpr gate below is the structural guarantee (no stamp code is
        // instantiated), same shape as the Archetype fast path's Stamp && AnyMutable.
        template<size_t... ReqIs, size_t... OptIs>
        ASTRA_FORCEINLINE void StampChunkForYields(ArchetypeChunk* chunk, const ArchetypeColumnMeta& cm,
                                                   const std::array<bool, sizeof...(OptIs)>& hasOptional, Tick now,
                                                   std::index_sequence<ReqIs...>, std::index_sequence<OptIs...>) const
        {
            constexpr bool AnyMutable = (Detail::IsMutableYield<std::tuple_element_t<ReqIs, RequiredTypes>> || ...)
                                     || (Detail::IsMutableYield<std::tuple_element_t<OptIs, OptionalTypes>> || ...);
            if constexpr (AnyMutable)
            {
                ((Detail::IsMutableYield<std::tuple_element_t<ReqIs, RequiredTypes>>
                    ? chunk->StampColumn(cm.idToColumn[TypeID<std::remove_const_t<std::tuple_element_t<ReqIs, RequiredTypes>>>::Value()], now)
                    : void()), ...);
                (((Detail::IsMutableYield<std::tuple_element_t<OptIs, OptionalTypes>> && hasOptional[OptIs])
                    ? chunk->StampColumn(cm.idToColumn[TypeID<std::remove_const_t<std::tuple_element_t<OptIs, OptionalTypes>>>::Value()], now)
                    : void()), ...);
            }
        }

        // The one archetype walk behind ForEach (Stamp=true) and the internal
        // unstamped pass (Stamp=false: Single()'s count/locate, which is not a
        // write -- Ruling E / spec §3.3 row 2). Mirrors Archetype::ForEachBody so the
        // stamped and unstamped walks cannot drift; with Stamp=false no stamp code
        // is instantiated anywhere below. `since` is the change-filter tick
        // (Changed<T>/Added<T> chunk reject); ignored by a view without one.
        template<bool Stamp, typename Func>
        ASTRA_FORCEINLINE void ForEachBody(Tick since, Func&& func)
        {
            if (!m_archetypeManager) ASTRA_UNLIKELY
                return;  // Registry destroyed

            EnsureArchetypes();
            if (UsesStoragePath())
                ResolveStores();     // before the Debug counter capture and before any chunk

#ifdef ASTRA_BUILD_DEBUG
            // Captured AFTER EnsureArchetypes() so its own (legitimate) refresh
            // of the counter is never mistaken for an in-loop structural change.
            const uint32_t debugStartStructuralChangeCounter =
                m_archetypeManager->m_structuralChangeCounter.load(std::memory_order_acquire);
            // Sparse adds/removes never touch the archetype set, so they have their own
            // counter (Task 16); a sparse change inside the walk is reported like a table one.
            const uint32_t debugStartSparseCounter = m_archetypeManager->GetSparseStructuralCounter();
#endif

            if (m_archetypes.empty()) ASTRA_UNLIKELY
                return;

            auto adapted = MakeEntityOptionalAdapter(func);
            bool walked = false;
            if constexpr (HasSparseArg)
            {
                // s6.2: no Table-kind required argument and a required Sparse one => the
                // smallest required set drives; an empty required set matches nothing.
                const SparseDriver d = PickSparseDriver();
                if (d.empty)
                    walked = true;
                else if (d.set)
                {
                    VisitSparseRange<Stamp>(d.set, 0, (std::numeric_limits<size_t>::max)(), adapted, m_archetypeManager->CurrentTick(), since);
                    walked = true;
                }
            }
            if (!walked)
            {
                for (Archetype* archetype : m_archetypes)
                {
                    ForEachImpl<Stamp>(archetype, adapted, since, RequiredTypes{}, OptionalTypes{});
                }
            }

#ifdef ASTRA_BUILD_DEBUG
            ASTRA_ASSERT(m_archetypeManager->m_structuralChangeCounter.load(std::memory_order_acquire) == debugStartStructuralChangeCounter &&
                         m_archetypeManager->GetSparseStructuralCounter() == debugStartSparseCounter,
                "Structural mutation (create/destroy entity, add/remove component) detected during View::ForEach. "
                "Defer structural changes into a CommandBuffer and call Execute() after the loop.");
#endif
        }

        template<bool Stamp, typename Func, typename... Required, typename... Optional>
        ASTRA_FORCEINLINE void ForEachImpl(Archetype* archetype, Func&& func, Tick since, std::tuple<Required...>, std::tuple<Optional...>)
        {
            if constexpr (!HasChunkFilter)
            {
                // No enableable (non-IncludeDisabled) type and no Changed/Added term
                // in the query: the filtered path below is not instantiated at all,
                // so this is the pre-existing loop (invariant 1) plus, when Stamp,
                // the coarse change-detection stamp of every non-const yielded
                // column per visited chunk (all-const: no stamp code). A tracked
                // non-const yield (Mut<T>) needs the view-owned loop below, which
                // already handles zero optionals.
                if (m_anyUniversal) ASTRA_UNLIKELY
                {
                    // A Table-trait argument declared Universal in this registry: no
                    // chunk column exists for it, so the archetype fast loops cannot run.
                    const Tick now = m_archetypeManager->CurrentTick();
                    for (auto& chunk : archetype->GetChunks())
                        VisitChunkStorage<Stamp>(archetype, chunk.get(), func, now, since,
                                                 std::make_index_sequence<sizeof...(Required)>{},
                                                 std::make_index_sequence<sizeof...(Optional)>{});
                    return;
                }
                (void)since;
                if constexpr (sizeof...(Optional) == 0 && !HasTrackedYield)
                {
                    if constexpr (Stamp)
                        archetype->ForEachStamped<Required...>(std::forward<Func>(func));
                    else
                        archetype->ForEach<Required...>(std::forward<Func>(func));
                }
                else
                {
                    ForEachWithOptional<Stamp, Required..., Optional...>(archetype, std::forward<Func>(func), std::make_index_sequence<sizeof...(Required)>{}, std::make_index_sequence<sizeof...(Optional)>{});
                }
            }
            else
            {
                const Tick now = m_archetypeManager->CurrentTick();
                const auto& chunks = archetype->GetChunks();
                for (auto& chunk : chunks)
                {
                    VisitChunkFiltered<Stamp>(archetype, chunk.get(), func, now, since,
                                              std::make_index_sequence<sizeof...(Required)>{},
                                              std::make_index_sequence<sizeof...(Optional)>{});
                }
            }
        }
        
        template<bool Stamp, typename... Components, typename Func, size_t... RequiredTs, size_t... OptionalTs>
        ASTRA_FORCEINLINE void ForEachWithOptional(Archetype* archetype, Func&& func, std::index_sequence<RequiredTs...>, std::index_sequence<OptionalTs...>)
        {
            constexpr size_t OptionalCount = sizeof...(OptionalTs);
            std::array<bool, OptionalCount> hasOptional =
            {
                archetype->HasComponent<std::tuple_element_t<OptionalTs, OptionalTypes>>()...
            };

            [[maybe_unused]] const Tick now = m_archetypeManager->CurrentTick();
            [[maybe_unused]] const auto& cm = archetype->GetColumnMeta();
            const auto& chunks = archetype->GetChunks();

            for (auto& chunk : chunks)
            {
                size_t count = chunk->GetCount();
                if (count == 0) ASTRA_UNLIKELY
                {
                    continue;
                }

                if constexpr (Stamp)
                    StampChunkForYields(chunk.get(), cm, hasOptional, now,
                                        std::index_sequence<RequiredTs...>{}, std::index_sequence<OptionalTs...>{});

                std::tuple<std::tuple_element_t<RequiredTs, RequiredTypes>*...> requiredPtrs =
                {
                    chunk->GetComponentArray<std::tuple_element_t<RequiredTs, RequiredTypes>>()...
                };
                std::tuple<std::tuple_element_t<OptionalTs, OptionalTypes>*...> optionalPtrs =
                {
                    (hasOptional[OptionalTs] ? chunk->GetComponentArray<std::tuple_element_t<OptionalTs, OptionalTypes>>() : nullptr)...
                };

                // Tick columns for Mut<T> / optional marks (tracked yields only).
                [[maybe_unused]] EntityTicks* reqTicks[sizeof...(RequiredTs) == 0 ? 1 : sizeof...(RequiredTs)] = {};
                [[maybe_unused]] EntityTicks* optTicks[sizeof...(OptionalTs) == 0 ? 1 : sizeof...(OptionalTs)] = {};
                if constexpr (HasTrackedYield)
                    ResolveTrackedTicks(chunk.get(), cm, hasOptional, reqTicks, optTicks,
                                        std::index_sequence<RequiredTs...>{}, std::index_sequence<OptionalTs...>{});

                const auto& entities = chunk->GetEntities();

                InvokeEntityCallback<Stamp>(entities, requiredPtrs, optionalPtrs, count, std::forward<Func>(func), std::make_index_sequence<sizeof...(RequiredTs)>{}, std::make_index_sequence<sizeof...(OptionalTs)>{},
                                            reqTicks, optTicks, now);
            }
        }

        // Empty (tag) required components have no storage, so
        // chunk->GetComponentArray<T>() returns nullptr for them. Indexing that
        // raw pointer (`ptr[i]`) would bind a reference to a null-derived address
        // (UB; UBSan traps). Mirror the plain path's Archetype::GetComponentValue
        // and hand out a shared static instance instead. For non-empty components
        // this force-inlines to the identical `array[index]`, so the hot path is
        // unchanged.
        template<typename T>
        ASTRA_FORCEINLINE static auto& RequiredElement(T* array, size_t index) noexcept
        {
            if constexpr (std::is_empty_v<T>)
            {
                static T s_emptyInstance{};
                return s_emptyInstance;
            }
            else
            {
                return array[index];
            }
        }

        // ============ Change-tracked yield (spec §3.3, instantiated only when HasTrackedYield) ============
        // Everything below the untracked branch of the two invoke helpers exists ONLY
        // for a view that yields a non-const change-tracked component; every other
        // view instantiates the pre-existing loop body byte for byte.

        // Yield shape of one required component: Mut<R> for a non-const change-
        // tracked R, otherwise the plain reference the pre-existing loops hand out.
        template<typename R> struct YieldType { using type = R&; };
        template<typename R> requires (Detail::IsMutableYield<R> && IsChangeTrackedV<R>)
        struct YieldType<R> { using type = Mut<R>; };

        // reqTicks[k] is the tick column for required k (nullptr unless tracked).
        template<size_t K, typename ReqTuple>
        ASTRA_FORCEINLINE typename YieldType<std::tuple_element_t<K, RequiredTypes>>::type
        YieldRequired(const ReqTuple& reqPtrs, [[maybe_unused]] EntityTicks* const* reqTicks, size_t i, [[maybe_unused]] Tick now) const noexcept
        {
            using R = std::tuple_element_t<K, RequiredTypes>;
            if constexpr (Detail::IsMutableYield<R> && IsChangeTrackedV<R>)
                return Mut<R>(&std::get<K>(reqPtrs)[i], reqTicks[K] + i, now);
            else
                return RequiredElement(std::get<K>(reqPtrs), i);
        }

        // Plan deviation 5: a PRESENT non-const change-tracked optional is yielded as
        // a raw O* (no conversion hook to mark through), so it marks the entity
        // unconditionally. `opt` holds the pointers about to be handed out for entity
        // i -- the chunk base pointers on the unfiltered path, the per-entity pointers
        // on the enabled-filtered path (a disabled entity's pointer is nulled there
        // and is not "present", so it must not mark).
        template<size_t K, typename OptTuple>
        ASTRA_FORCEINLINE static void MarkTrackedOptional([[maybe_unused]] const OptTuple& opt, [[maybe_unused]] EntityTicks* const* optTicks,
                                                          [[maybe_unused]] size_t i, [[maybe_unused]] Tick now) noexcept
        {
            using O = std::tuple_element_t<K, OptionalTypes>;
            if constexpr (Detail::IsMutableYield<O> && IsChangeTrackedV<O>)
            {
                if (std::get<K>(opt)) optTicks[K][i].changed = now;
            }
        }
        template<typename OptTuple, size_t... OptIs>
        ASTRA_FORCEINLINE static void MarkTrackedOptionals([[maybe_unused]] const OptTuple& opt, [[maybe_unused]] EntityTicks* const* optTicks,
                                                           [[maybe_unused]] size_t i, [[maybe_unused]] Tick now, std::index_sequence<OptIs...>) noexcept
        {
            (MarkTrackedOptional<OptIs>(opt, optTicks, i, now), ...);
        }

        // Tick columns for the tracked yields of one chunk: reqTicks[k] / optTicks[k]
        // is the EntityTicks column for required / optional k, nullptr unless that
        // yield is non-const AND change-tracked (AND, for an optional, present on this
        // archetype). Same fold shape as StampChunkForYields; called only under
        // `if constexpr (HasTrackedYield)`.
        template<size_t... ReqIs, size_t... OptIs>
        ASTRA_FORCEINLINE static void ResolveTrackedTicks([[maybe_unused]] ArchetypeChunk* chunk, [[maybe_unused]] const ArchetypeColumnMeta& cm,
                                                          [[maybe_unused]] const std::array<bool, sizeof...(OptIs)>& hasOptional,
                                                          [[maybe_unused]] EntityTicks** reqTicks, [[maybe_unused]] EntityTicks** optTicks,
                                                          std::index_sequence<ReqIs...>, std::index_sequence<OptIs...>) noexcept
        {
            ((reqTicks[ReqIs] = (Detail::IsMutableYield<std::tuple_element_t<ReqIs, RequiredTypes>> && IsChangeTrackedV<std::tuple_element_t<ReqIs, RequiredTypes>>)
                ? chunk->GetTicks(cm.idToColumn[TypeID<std::remove_const_t<std::tuple_element_t<ReqIs, RequiredTypes>>>::Value()]) : nullptr), ...);
            ((optTicks[OptIs] = (hasOptional[OptIs] && Detail::IsMutableYield<std::tuple_element_t<OptIs, OptionalTypes>> && IsChangeTrackedV<std::tuple_element_t<OptIs, OptionalTypes>>)
                ? chunk->GetTicks(cm.idToColumn[TypeID<std::remove_const_t<std::tuple_element_t<OptIs, OptionalTypes>>>::Value()]) : nullptr), ...);
        }

        // `Stamp` mirrors the chunk loops' parameter: with Stamp=false (Single()'s
        // count/locate pass -- Ruling E, extended to the exact tier) the deviation-5
        // optional mark is not instantiated either; a Mut<T> handed to the counting
        // lambda is never touched, so required yields need no gate.
        template<bool Stamp, typename EntitiesVec, typename ReqTuple, typename OptTuple, typename Func, size_t... ReqIs, size_t... OptIs>
        ASTRA_FORCEINLINE void InvokeEntityCallback(const EntitiesVec& entities, const ReqTuple& reqPtrs, const OptTuple& optPtrs,
                                                    size_t count, Func&& func, std::index_sequence<ReqIs...>, [[maybe_unused]] std::index_sequence<OptIs...> os,
                                                    [[maybe_unused]] EntityTicks* const* reqTicks = nullptr, [[maybe_unused]] EntityTicks* const* optTicks = nullptr,
                                                    [[maybe_unused]] Tick now = 0)
        {
            if constexpr (!HasTrackedYield)
            {
                // Pre-existing body, byte-identical: every untracked view lands here.
                for (size_t i = 0; i < count; ++i)
                {
                    func(entities[i], RequiredElement(std::get<ReqIs>(reqPtrs), i)..., (std::get<OptIs>(optPtrs) ? &std::get<OptIs>(optPtrs)[i] : nullptr)...);
                }
            }
            else
            {
                for (size_t i = 0; i < count; ++i)
                {
                    if constexpr (Stamp)
                        MarkTrackedOptionals(optPtrs, optTicks, i, now, os);
                    // Materialise the yields as lvalues (a tuple of T&... / Mut<T>...) so
                    // `auto&`, `T&` (Mut's implicit conversion) and by-value `Mut<T>`
                    // parameters all bind; std::apply hands them over as T& / Mut<T>&.
                    std::tuple<typename YieldType<std::tuple_element_t<ReqIs, RequiredTypes>>::type...> req{ YieldRequired<ReqIs>(reqPtrs, reqTicks, i, now)... };
                    std::apply([&](auto&... r) { func(entities[i], r..., (std::get<OptIs>(optPtrs) ? &std::get<OptIs>(optPtrs)[i] : nullptr)...); }, req);
                }
            }
        }

        // ============ Enableable-components filtered iteration (spec §5) ============
        // Everything below is instantiated ONLY when HasEnabledFilter is true (the
        // callers gate it with `if constexpr`); an unfiltered view never sees it.

        // Resolve one required enableable-filtered column: record its disabled-word
        // pointer and fold its all-enabled / all-disabled state into the flags.
        template<size_t F>
        ASTRA_FORCEINLINE void ResolveOneRequired(ArchetypeChunk* chunk, const ArchetypeColumnMeta& cm, size_t count,
                                                  const uint64_t** reqWords, bool& allZero, bool& anyFull)
        {
            using T = std::tuple_element_t<F, EnabledRequiredFilter>;
            const int col = cm.idToColumn[TypeID<T>::Value()];  // required => present, enableable => has words
            reqWords[F] = chunk->GetDisabledWords(col);
            const uint32_t dc = chunk->GetDisabledCount(col);
            if (dc == static_cast<uint32_t>(count)) anyFull = true;   // fully disabled => empty intersection
            if (dc != 0) allZero = false;
        }

        // The three pack-fed parameters are [[maybe_unused]]: with an empty Fs
        // pack the fold is a no-op and gcc's -Wunused-but-set-parameter fires.
        template<size_t... Fs>
        ASTRA_FORCEINLINE bool ResolveRequiredFilter([[maybe_unused]] ArchetypeChunk* chunk, const ArchetypeColumnMeta& cm,
                                                     [[maybe_unused]] size_t count, [[maybe_unused]] const uint64_t** reqWords,
                                                     bool& allZero, std::index_sequence<Fs...>)
        {
            bool anyFull = false;
            allZero = true;
            (ResolveOneRequired<Fs>(chunk, cm, count, reqWords, allZero, anyFull), ...);
            return anyFull;
        }

        // A present, enableable optional with any disabled entity forces the mixed
        // path so its per-entity pointer can be nulled.
        template<size_t K, typename OptTuple>
        ASTRA_FORCEINLINE void CheckOptionalAllEnabled(const OptTuple& optPtrs, ArchetypeChunk* chunk, const ArchetypeColumnMeta& cm, bool& allZero)
        {
            using OptT = std::tuple_element_t<K, OptionalTypes>;
            if constexpr (IsEnableableV<OptT>)
            {
                if (std::get<K>(optPtrs) && chunk->GetDisabledCount(cm.idToColumn[TypeID<OptT>::Value()]) != 0)
                    allZero = false;
            }
        }

        // Per-entity optional pointer for the mixed path: null while the entity is
        // disabled in an enableable optional column; otherwise the usual present/
        // absent pointer. The bit test exists ONLY for enableable optionals (the
        // "second if constexpr"), so required-only / non-enableable-optional views
        // pay nothing.
        template<size_t K, typename OptTuple>
        ASTRA_FORCEINLINE auto FilteredOptionalArg(const OptTuple& optPtrs, size_t i, ArchetypeChunk* chunk, const ArchetypeColumnMeta& cm)
        {
            using OptT = std::tuple_element_t<K, OptionalTypes>;
            OptT* base = std::get<K>(optPtrs);
            if constexpr (IsEnableableV<OptT>)
            {
                if (base && chunk->IsDisabled(cm.idToColumn[TypeID<OptT>::Value()], i))
                    return static_cast<OptT*>(nullptr);
            }
            return base ? &base[i] : static_cast<OptT*>(nullptr);
        }

        // Same `Stamp` gate as InvokeEntityCallback (Ruling E, extended).
        template<bool Stamp, typename EntitiesVec, typename ReqTuple, typename OptTuple, typename Func, size_t... ReqIs, size_t... OptIs>
        ASTRA_FORCEINLINE void InvokeEntityCallbackFiltered(const EntitiesVec& entities, const ReqTuple& reqPtrs, const OptTuple& optPtrs,
                                                            size_t begin, size_t end, ArchetypeChunk* chunk, const ArchetypeColumnMeta& cm,
                                                            Func&& func, std::index_sequence<ReqIs...>, [[maybe_unused]] std::index_sequence<OptIs...> os,
                                                            [[maybe_unused]] EntityTicks* const* reqTicks = nullptr, [[maybe_unused]] EntityTicks* const* optTicks = nullptr,
                                                            [[maybe_unused]] Tick now = 0)
        {
            if constexpr (!HasTrackedYield)
            {
                // Pre-existing body, byte-identical: every untracked view lands here.
                for (size_t i = begin; i < end; ++i)
                {
                    func(entities[i], RequiredElement(std::get<ReqIs>(reqPtrs), i)..., FilteredOptionalArg<OptIs>(optPtrs, i, chunk, cm)...);
                }
            }
            else
            {
                for (size_t i = begin; i < end; ++i)
                {
                    // Per-entity optional pointers first: an enableable tracked optional
                    // that is disabled for this entity is nulled here and must not mark.
                    std::tuple<std::tuple_element_t<OptIs, OptionalTypes>*...> opt{ FilteredOptionalArg<OptIs>(optPtrs, i, chunk, cm)... };
                    if constexpr (Stamp)
                        MarkTrackedOptionals(opt, optTicks, i, now, os);
                    std::tuple<typename YieldType<std::tuple_element_t<ReqIs, RequiredTypes>>::type...> req{ YieldRequired<ReqIs>(reqPtrs, reqTicks, i, now)... };
                    std::apply([&](auto&... r) { func(entities[i], r..., std::get<OptIs>(opt)...); }, req);
                }
            }
        }

        // ============ Change-detection chunk reject (spec §3.4, instantiated only when HasChangeFilter) ============

        // True iff every T in the tuple has a column version newer than `since` in
        // this chunk. Empty tuple => true (the fold's identity), which is why the
        // pack-fed parameters are [[maybe_unused]] (gcc -Wunused-but-set-parameter).
        template<typename... Ts>
        ASTRA_FORCEINLINE static bool AllNewer([[maybe_unused]] ArchetypeChunk* chunk, [[maybe_unused]] const ArchetypeColumnMeta& cm,
                                               [[maybe_unused]] Tick since, std::tuple<Ts...>*) noexcept
        {
            return (IsNewer(chunk->GetColumnVersion(cm.idToColumn[TypeID<std::remove_const_t<Ts>>::Value()]), since) && ...);
        }
        ASTRA_FORCEINLINE static bool ChangeChunkPasses(ArchetypeChunk* chunk, const ArchetypeColumnMeta& cm, Tick since) noexcept
        {
            return AllNewer(chunk, cm, since, static_cast<ChangedTypes*>(nullptr))
                && AllNewer(chunk, cm, since, static_cast<AddedTypes*>(nullptr));
        }

        // ============ Change-detection per-entity tier (spec §3.4 step 3, instantiated only when HasTrackedChangeTerm) ============

        // Per-entity tier (spec §3.4 step 3): for one tracked term, set the bit of
        // every entity whose tick is NOT newer than `since`. Branchless per slot; the
        // resulting word set is unioned with the enabled-filter sets so the callback
        // is invoked in maximal runs of (enabled AND changed) entities.
        template<bool UseAdded>
        ASTRA_FORCEINLINE static void ExcludeNotNewer(const EntityTicks* ticks, size_t count, Tick since, uint64_t* excluded, bool& anyExcluded) noexcept
        {
            for (size_t i = 0; i < count; ++i)
            {
                const Tick t = UseAdded ? ticks[i].added : ticks[i].changed;
                const uint64_t bit = static_cast<uint64_t>(!IsNewer(t, since));
                excluded[i >> 6] |= bit << (i & 63);
                anyExcluded |= (bit != 0);
            }
        }

        // One excluded-mask pass per change-TRACKED term of the tuple; untracked
        // terms contribute nothing here (the chunk reject already decided them).
        // An empty tuple makes the fold a no-op, hence the [[maybe_unused]]s.
        template<bool UseAdded, typename... Ts>
        ASTRA_FORCEINLINE static void BuildExcluded([[maybe_unused]] ArchetypeChunk* chunk, [[maybe_unused]] const ArchetypeColumnMeta& cm,
                                                    [[maybe_unused]] size_t count, [[maybe_unused]] Tick since,
                                                    [[maybe_unused]] uint64_t* excluded, [[maybe_unused]] bool& anyExcluded, std::tuple<Ts...>*) noexcept
        {
            ((IsChangeTrackedV<Ts>
                ? ExcludeNotNewer<UseAdded>(chunk->GetTicks(cm.idToColumn[TypeID<std::remove_const_t<Ts>>::Value()]), count, since, excluded, anyExcluded)
                : void()), ...);
        }

        // Per-chunk filtered visit. A view with a Sparse argument takes the inline storage
        // visit (VisitChunkStorageInline: it is that view's hot path, and such a view never
        // instantiates the Table loop); a Table-only view with a Universal member in this
        // registry takes the split VisitChunkStorage as its cold branch; every other view
        // keeps the pre-existing loop (VisitChunkTable).
        template<bool Stamp, bool Par = false, typename Func, size_t... ReqIs, size_t... OptIs>
        ASTRA_FORCEINLINE void VisitChunkFiltered(Archetype* archetype, ArchetypeChunk* chunk, Func&& func, Tick now, Tick since,
                                                  std::index_sequence<ReqIs...> reqSeq, std::index_sequence<OptIs...> optSeq)
        {
            if constexpr (HasSparseArg)
                VisitChunkStorageInline<Stamp, Par>(archetype, chunk, func, now, since, reqSeq, optSeq);
            else if (m_anyUniversal) ASTRA_UNLIKELY
                VisitChunkStorage<Stamp, Par>(archetype, chunk, func, now, since, reqSeq, optSeq);
            else
                VisitChunkTable<Stamp>(archetype, chunk, func, now, since, reqSeq, optSeq);
        }

        // Pure-Table per-chunk filter for one chunk (shared by the serial and parallel paths):
        // the Changed/Added version reject, then the three-tier enabled-only filter.
        // count==0 chunks are no-ops. `now` is the caller's hoisted CurrentTick()
        // for the coarse change-detection stamp; Stamp=false (the internal count/
        // locate pass) instantiates no stamp at all. `since` is the change-filter
        // tick; a view without Changed/Added terms instantiates no reject code.
        template<bool Stamp, typename Func, size_t... ReqIs, size_t... OptIs>
        ASTRA_FORCEINLINE void VisitChunkTable(Archetype* archetype, ArchetypeChunk* chunk, Func&& func, Tick now, Tick since,
                                                  std::index_sequence<ReqIs...> reqSeq, std::index_sequence<OptIs...> optSeq)
        {
            const size_t count = chunk->GetCount();
            if (count == 0) ASTRA_UNLIKELY
                return;

            const ArchetypeColumnMeta& cm = archetype->GetColumnMeta();

            if constexpr (HasChangeFilter)
            {
                // Chunk reject first, always (spec §2.2): a chunk whose T column is not
                // newer than `since` for ANY Changed/Added term has nothing for us.
                // Sits BEFORE the enabled whole-chunk reject and BEFORE the coarse
                // stamp: a rejected chunk is not "visited" and must not be stamped.
                // Unhinted on purpose: in the steady state most chunks are unchanged
                // per frame, so the reject is the common outcome, not the rare one.
                if (!ChangeChunkPasses(chunk, cm, since))
                    return;
            }
            else
                (void)since;

            std::array<bool, sizeof...(OptIs)> hasOptional =
            {
                archetype->HasComponent<std::tuple_element_t<OptIs, OptionalTypes>>()...
            };
            std::tuple<std::tuple_element_t<ReqIs, RequiredTypes>*...> reqPtrs =
            {
                chunk->GetComponentArray<std::tuple_element_t<ReqIs, RequiredTypes>>()...
            };
            std::tuple<std::tuple_element_t<OptIs, OptionalTypes>*...> optPtrs =
            {
                (hasOptional[OptIs] ? chunk->GetComponentArray<std::tuple_element_t<OptIs, OptionalTypes>>() : nullptr)...
            };
            const auto& entities = chunk->GetEntities();

            constexpr size_t NReq = std::tuple_size_v<EnabledRequiredFilter>;
            const uint64_t* wordSets[NReq + 1];               // enabled sets + (optional) excluded set
            bool allZero = true;
            const bool anyReqFull = ResolveRequiredFilter(chunk, cm, count, wordSets, allZero, std::make_index_sequence<NReq>{});
            if (anyReqFull) ASTRA_UNLIKELY
                return;   // Tier 2: a required column is fully disabled -> skip whole chunk
            size_t setCount = NReq;

            // Per-entity change tier (spec §3.4 step 3): for every change-TRACKED
            // Changed<T>/Added<T> term, scan the tick column of this (version-passing)
            // chunk into an "excluded" word set (SET bit == entity fails the term) and
            // union it with the enabled sets below. Untracked terms were fully decided
            // by the chunk reject above. Deliberately AFTER the whole-chunk enabled
            // reject (an all-disabled chunk never pays the tick scan) and BEFORE the
            // Tier-1/Tier-3 split. Not a reject: the chunk is still "visited" (Ruling B).
            [[maybe_unused]] SmallVector<uint64_t, 64> excluded;   // 64 inline words = 4096 slots before a heap step
            if constexpr (HasTrackedChangeTerm)
            {
                excluded.assign((count + 63) >> 6, 0ull);
                bool anyExcluded = false;
                BuildExcluded<false>(chunk, cm, count, since, excluded.data(), anyExcluded, static_cast<ChangedTypes*>(nullptr));
                BuildExcluded<true >(chunk, cm, count, since, excluded.data(), anyExcluded, static_cast<AddedTypes*>(nullptr));
                if (anyExcluded)
                {
                    wordSets[setCount++] = excluded.data();
                    allZero = false;                       // a per-entity constraint exists: no Tier-1 whole-chunk call
                }
            }

            // Tick columns for Mut<T> / optional marks (tracked yields only); after
            // both whole-chunk rejects, like the stamp below (Ruling B).
            [[maybe_unused]] EntityTicks* reqTicks[sizeof...(ReqIs) == 0 ? 1 : sizeof...(ReqIs)] = {};
            [[maybe_unused]] EntityTicks* optTicks[sizeof...(OptIs) == 0 ? 1 : sizeof...(OptIs)] = {};
            if constexpr (HasTrackedYield)
                ResolveTrackedTicks(chunk, cm, hasOptional, reqTicks, optTicks, reqSeq, optSeq);

            // Coarse change-detection stamp, deliberately AFTER both whole-chunk
            // rejects above (change version, enabled): a chunk this view skips
            // wholesale is not "visited" and must not be stamped (it would
            // manufacture downstream false positives).
            if constexpr (Stamp)
                StampChunkForYields(chunk, cm, hasOptional, now, reqSeq, optSeq);

            if constexpr (HasOptionalFilter)
            {
                (CheckOptionalAllEnabled<OptIs>(optPtrs, chunk, cm, allZero), ...);
            }

            if (allZero)
            {
                // Tier 1: all relevant columns fully enabled -> pre-existing body, no bit tests.
                InvokeEntityCallback<Stamp>(entities, reqPtrs, optPtrs, count, func, reqSeq, optSeq, reqTicks, optTicks, now);
                return;
            }

            // Tier 3: mixed -> runs of the required-enabled intersection (AND the
            // per-entity change mask when one was appended), per-entity optional
            // nulling inside the runs.
            Detail::ForEachEnabledRun(wordSets, setCount, count,
                [&](size_t begin, size_t end)
                {
                    InvokeEntityCallbackFiltered<Stamp>(entities, reqPtrs, optPtrs, begin, end, chunk, cm, func, reqSeq, optSeq, reqTicks, optTicks, now);
                });
        }

        // ================= Storage path (spec 2026-10-01 s6.3, s6.4) =================
        // Taken by every view naming a Sparse type, and by any view whose registry
        // declares one of its types Universal (UsesStoragePath). A pure-Table view in a
        // Universal-free registry instantiates it (the dispatcher names it) but never
        // runs it: it pays one m_anyUniversal test per archetype walk.

        ASTRA_NODISCARD bool UsesStoragePath() const noexcept
        {
            if constexpr (HasSparseArg)
                return true;
            else
                return m_anyUniversal;
        }

        // The range-for hooks, refreshed for this walk (see begin()).
        ASTRA_NOINLINE const ViewIterHooks* PrepareIterHooks() noexcept
        {
            ResolveStores();
            m_iterHooks = ViewIterHooks{ this, &View::IterChunkMask, &View::IterResolve, IterPerEntity() };
            return &m_iterHooks;
        }

        template<typename T>
        void ResolveStore(ComponentStorage* storage, StoreRef& s) const
        {
            s = StoreRef{};
            if (!storage)
                return;
            const ComponentID id = TypeID<T>::Value();
            switch (m_kinds[PlanIndex<T>])
            {
            // Reads never create a store (RULINGS G2): a set or column that does not exist
            // yet means no entity holds / has been given the component.
            case StorageKind::Sparse:
                s.slot = storage->SparseSlotOf(id);
                s.sparse = storage->FindSparse(id);       // no slot => no member anywhere
                break;
            case StorageKind::Universal:
                s.universal = storage->FindUniversal(id);
                s.slot = storage->SparseSlotOf(id);       // enableable Universal: its disabled-mirror slot
                break;
            case StorageKind::Table:
                break;
            }
        }

        void ResolveStoresInto(StoreArray& out) const
        {
            ComponentStorage* storage = m_archetypeManager ? m_archetypeManager->GetComponentStorage() : nullptr;
            [&]<typename... Ts>(std::tuple<Ts...>*)
            {
                (ResolveStore<Ts>(storage, out[PlanIndex<Ts>]), ...);
            }(static_cast<PlanTypes*>(nullptr));
        }

        void ResolveStores() { ResolveStoresInto(m_stores); }

        // ---- Per-chunk word sets, fed to Detail::MatchingRunCursor (the storage walk) and, via
        // ForEachMatchingRun, the pure-Table enableable Tier-3 walk ----
        // Holds word POINTERS into the chunk's blocks, copied before any callback runs, plus
        // the filter's OWN scratch words (Any/OneOf group words, the per-entity change tier),
        // which the pointers may name. No SparseBlock* is kept across a callback: a SetEnabled
        // or sparse add made inside one may insert a block into the chunk's block list (Task
        // 15's lifetime rule).
        static constexpr size_t NGroups     = std::tuple_size_v<AnyGroupTypes> + std::tuple_size_v<OneOfGroupTypes>;
        // Sum of the Any/OneOf group arities: a OneOf group whose archetype already holds one
        // member appends one exclude word set per Sparse member, so several groups sharing
        // Sparse members need arity-many slots each, not one.
        template<typename... Gs>
        static constexpr size_t GroupArity(std::tuple<Gs...>*) { return (std::tuple_size_v<Gs> + ... + size_t(0)); }
        static constexpr size_t GroupMemberTotal =
            GroupArity(static_cast<AnyGroupTypes*>(nullptr)) + GroupArity(static_cast<OneOfGroupTypes*>(nullptr));
        static constexpr size_t MaxWordSets = 3 * NPlanSlots + GroupMemberTotal + NGroups + 2;
        struct ChunkFilter
        {
            const uint64_t* exclude[MaxWordSets];
            const uint64_t* require[MaxWordSets];
            size_t nExclude = 0;
            size_t nRequire = 0;
            // Owned words for Any/OneOf groups whose verdict is per entity (Task 26).
            struct GroupScratch
            {
                std::array<SmallVector<uint64_t, 16>, NGroups == 0 ? 1 : NGroups> words;
                SmallVector<uint64_t, 16> twos;    // OneOf "seen twice" scratch
            };
            struct NoGroupScratch {};
            [[no_unique_address]] std::conditional_t<(NGroups > 0), GroupScratch, NoGroupScratch> groups;
            // Per-entity change tier (Task 27): SET bit == the entity fails a Changed/Added term.
            struct NoChangeScratch {};
            [[no_unique_address]] std::conditional_t<HasChangeFilter, SmallVector<uint64_t, 64>, NoChangeScratch> changeExcluded;
        };

        // Required (or With<>) Sparse T: its block's present words. Returns false when no
        // entity of the chunk holds T (missing block / no slot): the whole-chunk skip.
        template<typename T>
        bool RequirePresent(ArchetypeChunk* chunk, size_t count, ChunkFilter& f) const
        {
            if (m_kinds[PlanIndex<T>] == StorageKind::Universal)
                return m_stores[PlanIndex<T>].universal != nullptr;   // no column == suspended (spec s4.4): no entity holds it
            const StoreRef& s = m_stores[PlanIndex<T>];
            if (s.slot < 0)
                return false;
            const auto* b = chunk->FindSparseBlock(static_cast<uint16_t>(s.slot));
            if (!b || b->presentCount == 0)
                return false;
            if (b->presentCount != static_cast<uint32_t>(count))
            {
                ASTRA_ASSERT(f.nRequire < MaxWordSets, "View::ChunkFilter: require word-set capacity exceeded");
                f.require[f.nRequire++] = b->present;          // all-present needs no words
            }
            return true;
        }

        // Not<Sparse T>: its present words are excluded. False when every entity holds T.
        template<typename T>
        bool ExcludePresent(ArchetypeChunk* chunk, size_t count, ChunkFilter& f) const
        {
            if (m_kinds[PlanIndex<T>] != StorageKind::Sparse)
                return true;                                   // Not<Universal>: ExcludedUniversalHeld, per walk
            const StoreRef& s = m_stores[PlanIndex<T>];
            if (s.slot < 0)
                return true;
            const auto* b = chunk->FindSparseBlock(static_cast<uint16_t>(s.slot));
            if (!b || b->presentCount == 0)
                return true;
            if (b->presentCount == static_cast<uint32_t>(count))
                return false;
            ASTRA_ASSERT(f.nExclude < MaxWordSets, "View::ChunkFilter: exclude word-set capacity exceeded");
            f.exclude[f.nExclude++] = b->present;
            return true;
        }

        // The chunk's presence block of Sparse member T, or null when T is not Sparse here
        // or no entity of the chunk holds it.
        template<typename T>
        auto SparsePresenceBlock(ArchetypeChunk* chunk) const
        {
            using BlockPtr = decltype(chunk->FindSparseBlock(uint16_t{}));
            if (m_kinds[PlanIndex<T>] != StorageKind::Sparse)
                return BlockPtr{};
            const StoreRef& s = m_stores[PlanIndex<T>];
            if (s.slot < 0)
                return BlockPtr{};
            BlockPtr b = chunk->FindSparseBlock(static_cast<uint16_t>(s.slot));
            return (b && b->presentCount != 0) ? b : BlockPtr{};
        }

        // OR of a group's Sparse members' presence words into `out`.
        template<typename T>
        void OrSparsePresence(ArchetypeChunk* chunk, size_t nw, uint64_t* out, bool& any) const
        {
            const auto* b = SparsePresenceBlock<T>(chunk);
            if (!b)
                return;
            for (size_t w = 0; w < nw; ++w)
                out[w] |= b->present[w];
            any = true;
        }

        // "Exactly one" accumulation over a group's Sparse members: twos |= ones & m; ones |= m.
        template<typename T>
        void CountSparsePresence(ArchetypeChunk* chunk, size_t nw, uint64_t* ones, uint64_t* twos, bool& any) const
        {
            const auto* b = SparsePresenceBlock<T>(chunk);
            if (!b)
                return;
            for (size_t w = 0; w < nw; ++w)
            {
                const uint64_t m = b->present[w];
                twos[w] |= ones[w] & m;
                ones[w] |= m;
            }
            any = true;
        }

        // Any group: nothing to add when a Table member or a live Universal one is known here;
        // else the OR of the Sparse members' presence (false when no member has a block here).
        template<typename Group>
        bool BuildAnyGroupWords(ArchetypeChunk* chunk, const ComponentMask& mask, size_t count, ChunkFilter& f, size_t g) const
        {
            if (GroupVerdictOf<Group>(mask, &m_stores).known > 0)
                return true;
            auto& words = f.groups.words[g];
            const size_t nw = (count + 63) >> 6;
            words.assign(nw, 0ull);
            bool any = false;
            [&]<typename... Ts>(std::tuple<Ts...>*) { (OrSparsePresence<Ts>(chunk, nw, words.data(), any), ...); }(static_cast<Group*>(nullptr));
            if (!any)
                return false;
            ASTRA_ASSERT(f.nRequire < MaxWordSets, "View::ChunkFilter: require word-set capacity exceeded");
            f.require[f.nRequire++] = words.data();
            return true;
        }

        // OneOf group: one member known here (a live Universal counts) => every Sparse member
        // must be absent (exclude their presence); none known => exactly one Sparse member
        // per entity.
        template<typename Group>
        bool BuildOneOfGroupWords(ArchetypeChunk* chunk, const ComponentMask& mask, size_t count, ChunkFilter& f, size_t g) const
        {
            const GroupVerdict v = GroupVerdictOf<Group>(mask, &m_stores);
            if (!v.hasSparse)
                return v.known == 1;
            if (v.known > 1)
                return false;
            if (v.known == 1)
            {
                bool pass = true;
                [&]<typename... Ts>(std::tuple<Ts...>*) { ((pass = pass && ExcludePresent<std::remove_const_t<Ts>>(chunk, count, f)), ...); }(static_cast<Group*>(nullptr));
                return pass;
            }
            const size_t nw = (count + 63) >> 6;
            auto& ones = f.groups.words[g];
            ones.assign(nw, 0ull);
            f.groups.twos.assign(nw, 0ull);
            bool any = false;
            [&]<typename... Ts>(std::tuple<Ts...>*) { (CountSparsePresence<Ts>(chunk, nw, ones.data(), f.groups.twos.data(), any), ...); }(static_cast<Group*>(nullptr));
            if (!any)
                return false;
            for (size_t w = 0; w < nw; ++w)
                ones[w] &= ~f.groups.twos[w];
            ASTRA_ASSERT(f.nRequire < MaxWordSets, "View::ChunkFilter: require word-set capacity exceeded");
            f.require[f.nRequire++] = ones.data();
            return true;
        }

        // Per-entity membership of one named type, any kind: the archetype mask (Table),
        // the live column slot (Universal: always present until its module unloads), the set (Sparse).
        template<typename T>
        ASTRA_NODISCARD bool EntityHolds(const EntityRecord* rec, Entity e, const StoreArray& st) const
        {
            switch (m_kinds[PlanIndex<T>])
            {
            case StorageKind::Table:     return rec->archetype->GetMask().Test(TypeID<std::remove_const_t<T>>::Value());
            case StorageKind::Universal: return st[PlanIndex<T>].universal && st[PlanIndex<T>].universal->Get(e);   // live slot (suspended after a module unload, spec s4.4)
            case StorageKind::Sparse:
            {
                const StoreRef& s = st[PlanIndex<T>];
                return s.sparse && s.sparse->Contains(e);
            }
            }
            return false;
        }

        template<typename G>
        ASTRA_NODISCARD uint32_t EntityGroupCount(const EntityRecord* rec, Entity e, const StoreArray& st) const
        {
            uint32_t n = 0;
            [&]<typename... Ts>(std::tuple<Ts...>*) { ((n += EntityHolds<Ts>(rec, e, st) ? 1u : 0u), ...); }(static_cast<G*>(nullptr));
            return n;
        }
        template<typename... Gs>
        ASTRA_NODISCARD bool EntityAnyGroups([[maybe_unused]] const EntityRecord* rec, [[maybe_unused]] Entity e,
                                             [[maybe_unused]] const StoreArray& st, std::tuple<Gs...>*) const
        {
            return ((EntityGroupCount<Gs>(rec, e, st) > 0) && ...);
        }
        template<typename... Gs>
        ASTRA_NODISCARD bool EntityOneOfGroups([[maybe_unused]] const EntityRecord* rec, [[maybe_unused]] Entity e,
                                               [[maybe_unused]] const StoreArray& st, std::tuple<Gs...>*) const
        {
            return ((EntityGroupCount<Gs>(rec, e, st) == 1) && ...);
        }

        // Every Any/OneOf group, decided for one entity.
        ASTRA_NODISCARD bool EntityGroupsPass(const EntityRecord* rec, Entity e, const StoreArray& st) const
        {
            return EntityAnyGroups(rec, e, st, static_cast<AnyGroupTypes*>(nullptr))
                && EntityOneOfGroups(rec, e, st, static_cast<OneOfGroupTypes*>(nullptr));
        }

        // Enabled-only filter of one required enableable T, for one entity.
        template<typename T>
        ASTRA_NODISCARD bool EntityEnabled(const EntityRecord* rec, Entity e, const StoreArray& st) const
        {
            using Bare = std::remove_const_t<T>;
            const StoreRef& s = st[PlanIndex<Bare>];
            switch (m_kinds[PlanIndex<Bare>])
            {
            case StorageKind::Table:
                return !rec->chunk->IsDisabled(rec->archetype->GetColumnMeta().idToColumn[TypeID<Bare>::Value()],
                                               rec->location.GetEntityIndex());
            case StorageKind::Sparse:    return !(s.sparse && s.sparse->IsDisabled(e));
            case StorageKind::Universal: return !(s.universal && s.universal->IsDisabled(e));
            }
            return true;
        }

        // One Changed/Added term for one entity: the chunk tier and the per-entity tier
        // of VisitChunkStorage folded together (Task 27's table of sources). `Par`: the
        // shared version locations are read with relaxed atomic loads (RULINGS Task 28).
        template<bool UseAdded, bool Par, typename T>
        ASTRA_NODISCARD bool EntityChangeTermPasses(const EntityRecord* rec, Entity e, const StoreArray& st, Tick since) const
        {
            using Bare = std::remove_const_t<T>;
            const StoreRef& s = st[PlanIndex<Bare>];
            switch (m_kinds[PlanIndex<Bare>])
            {
            case StorageKind::Table:
            {
                const int col = rec->archetype->GetColumnMeta().idToColumn[TypeID<Bare>::Value()];
                if (!IsNewer(rec->chunk->template GetColumnVersion<Par>(col), since))
                    return false;
                if constexpr (IsChangeTrackedV<Bare>)
                {
                    const EntityTicks& t = rec->chunk->GetTicks(col)[rec->location.GetEntityIndex()];
                    return IsNewer(UseAdded ? t.added : t.changed, since);
                }
                else
                    return true;
            }
            case StorageKind::Sparse:
                if constexpr (IsChangeTrackedV<Bare>)
                {
                    const EntityTicks* t = s.sparse ? std::as_const(*s.sparse).Ticks(e) : nullptr;
                    return t && IsNewer(UseAdded ? t->added : t->changed, since);
                }
                else
                {
                    ComponentStorage* storage = m_archetypeManager->GetComponentStorage();
                    return storage && IsNewer(storage->template CoarseVersion<Par>(TypeID<Bare>::Value()), since);
                }
            case StorageKind::Universal:
                return s.universal && IsNewer(UseAdded ? s.universal->template AddedTick<Par>(e) : s.universal->template ChangedTick<Par>(e), since);
            }
            return true;
        }

        // Every per-entity constraint (spec s6.2). The caller has already checked the
        // record's archetype with MatchesArchetype. Used by the sparse-driven walk and by
        // Get()/Contains() (Task 29).
        template<bool Par = false>
        ASTRA_NODISCARD bool EntityPasses(const EntityRecord* rec, Entity e, const StoreArray& st, [[maybe_unused]] Tick since) const
        {
            bool ok = true;
            if (m_anyUniversal) ASTRA_UNLIKELY
            {
                // A Universal term holds only for an entity whose column slot is live
                // (a suspended Universal after a module unload holds for none, spec s4.4).
                [&]<typename... Ts>(std::tuple<Ts...>*)
                {
                    ((ok = ok && (m_kinds[PlanIndex<std::remove_const_t<Ts>>] != StorageKind::Universal
                                  || EntityHolds<std::remove_const_t<Ts>>(rec, e, st))), ...);
                }(static_cast<NamedRequiredTypes*>(nullptr));
                ok = ok && !ExcludedUniversalHeld(st);
            }
            [&]<typename... Ts>(std::tuple<Ts...>*)
            {
                ((ok = ok && EntityHolds<std::remove_const_t<Ts>>(rec, e, st)), ...);
            }(static_cast<SparseRequiredTypes*>(nullptr));
            [&]<typename... Ts>(std::tuple<Ts...>*)
            {
                ((ok = ok && !(m_kinds[PlanIndex<std::remove_const_t<Ts>>] == StorageKind::Sparse
                               && EntityHolds<std::remove_const_t<Ts>>(rec, e, st))), ...);
            }(static_cast<SparseExcludedTypes*>(nullptr));
            [&]<typename... Ts>(std::tuple<Ts...>*)
            {
                ((ok = ok && EntityEnabled<Ts>(rec, e, st)), ...);
            }(static_cast<EnabledRequiredFilter*>(nullptr));
            ok = ok && EntityGroupsPass(rec, e, st);
            if constexpr (HasChangeFilter)
            {
                [&]<typename... Ts>(std::tuple<Ts...>*)
                {
                    ((ok = ok && EntityChangeTermPasses<false, Par, Ts>(rec, e, st, since)), ...);
                }(static_cast<ChangedTypes*>(nullptr));
                [&]<typename... Ts>(std::tuple<Ts...>*)
                {
                    ((ok = ok && EntityChangeTermPasses<true, Par, Ts>(rec, e, st, since)), ...);
                }(static_cast<AddedTypes*>(nullptr));
            }
            return ok;
        }

        // ---- Sparse-driven walk (spec s6.2) ----
        static constexpr size_t SPARSE_WORK_ITEM = Detail::SparseParallelItemEntries();   // dense entries per parallel work item

        // The required Sparse set with the fewest members, when no Table-kind argument is
        // required. `empty`: a required Sparse type has no member at all (nothing matches).
        struct SparseDriver { SparseSet* set = nullptr; bool empty = false; };

        template<typename T>
        void ConsiderDriver(SparseDriver& d) const
        {
            if (m_kinds[PlanIndex<T>] != StorageKind::Sparse)
                return;                                       // declared Universal here: never a driver
            SparseSet* s = m_stores[PlanIndex<T>].sparse;
            if (!s || s->Size() == 0)
            {
                d.empty = true;
                return;
            }
            if (!d.set || s->Size() < d.set->Size())
                d.set = s;
        }

        ASTRA_NODISCARD SparseDriver PickSparseDriver() const
        {
            SparseDriver d;
            if constexpr (std::tuple_size_v<SparseRequiredTypes> > 0)
            {
                if (m_matchRequired.None())                  // no Table-kind required/With/Changed/Added
                {
                    [&]<typename... Ts>(std::tuple<Ts...>*)
                    {
                        (ConsiderDriver<std::remove_const_t<Ts>>(d), ...);
                    }(static_cast<SparseRequiredTypes*>(nullptr));
                }
            }
            if (d.empty)
                d.set = nullptr;
            return d;
        }

        // One candidate entity: archetype match, per-entity constraints, stamp, fetch, call.
        // Par: this runs on a parallel worker (shared stamp locations go through atomic_ref).
        template<bool Stamp, bool Par, typename Func, size_t... ReqIs, size_t... OptIs>
        void VisitEntityStorageImpl(Entity e, Func& func, Tick now, Tick since,
                                    std::index_sequence<ReqIs...> reqSeq, std::index_sequence<OptIs...> optSeq)
        {
            const EntityRecord* rec = m_archetypeManager->GetEntityRecord(e);
            if (!rec || !rec->chunk) ASTRA_UNLIKELY
                return;
            if (!MatchesArchetype(rec->archetype->GetMask()) || !EntityPasses<Par>(rec, e, m_stores, since))
                return;
            ArchetypeChunk* chunk = rec->chunk;
            const ArchetypeColumnMeta& cm = rec->archetype->GetColumnMeta();
            const size_t i = rec->location.GetEntityIndex();
            if constexpr (Stamp)
                StampVisit<Par>(chunk, cm, now, reqSeq, optSeq);
            std::tuple<Fetch<std::tuple_element_t<ReqIs, RequiredTypes>>...> req{
                MakeFetch<std::tuple_element_t<ReqIs, RequiredTypes>>(chunk, cm, m_stores)... };
            std::tuple<Fetch<std::tuple_element_t<OptIs, OptionalTypes>>...> opt{
                MakeFetch<std::tuple_element_t<OptIs, OptionalTypes>>(chunk, cm, m_stores)... };
            InvokeStorageEntity<Stamp, Par>(e, i, req, opt, func, now, reqSeq, optSeq);
        }

        // Dense range [lo, hi) of the driving set. Index-based, re-reading Size() and
        // Entities() every step: a sparse add/remove made inside the callback (refused by
        // the Debug guard, s4.3) may swap-and-pop or reallocate the dense arrays, and this
        // walk never holds a pointer across a call.
        template<bool Stamp, bool Par = false, typename Func>
        void VisitSparseRange(SparseSet* set, size_t lo, size_t hi, Func& func, Tick now, Tick since)
        {
            for (size_t d = lo; d < hi && d < set->Size(); ++d)
                VisitEntityStorageImpl<Stamp, Par>(set->Entities()[d], func, now, since,
                                                   std::make_index_sequence<std::tuple_size_v<RequiredTypes>>{},
                                                   std::make_index_sequence<std::tuple_size_v<OptionalTypes>>{});
        }

        // Sparse-driven ParallelForEach: fixed SPARSE_WORK_ITEM dense ranges. Each entity
        // owns its own slot in every store, so workers write disjoint elements; the
        // locations several workers share (chunk column versions, the coarse version slot,
        // Universal page versions) use relaxed atomic_ref stores (Par, RULINGS Task 28).
        template<typename Func>
        void ParallelSparseDriven(SparseSet* set, Func& adapted, Tick since)
        {
            const size_t n = set->Size();
            if (!m_scheduler || n < Detail::kParallelMinEntities)
            {
                ForEachSince(since, adapted);
                return;
            }
            const Tick now = m_archetypeManager->CurrentTick();
            const size_t items = (n + SPARSE_WORK_ITEM - 1) / SPARSE_WORK_ITEM;
            m_scheduler->ParallelFor(items, 1, [&](size_t begin, size_t end, uint32_t /*worker*/)
            {
                for (size_t w = begin; w < end; ++w)
                    VisitSparseRange<true, true>(set, w * SPARSE_WORK_ITEM, (std::min)(n, (w + 1) * SPARSE_WORK_ITEM), adapted, now, since);
            });
        }

        // Sparse-driven ParallelForEachWithContext: the FLAT work-item index `w` is the
        // sub-context's iteration index (deterministic: the dense order is). Returns the
        // number of work items, identical on the inline and the dispatch paths.
        template<typename Factory, typename Body>
        size_t ParallelSparseDrivenWithContext(SparseSet* set, Tick since, Factory& factory, Body& body)
        {
            const size_t n = set->Size();
            if (n == 0)
                return 0;
            const size_t items = (n + SPARSE_WORK_ITEM - 1) / SPARSE_WORK_ITEM;
            const Tick now = m_archetypeManager->CurrentTick();
            const bool dispatch = m_scheduler && n >= Detail::kParallelMinEntities && items >= 2;
            auto runItem = [&](size_t w)
            {
                auto sub = factory(static_cast<uint32_t>(w));
                auto wrapped = [&body, &sub](Astra::Entity e, auto&&... comps)
                {
                    body(e, std::forward<decltype(comps)>(comps)..., sub);
                };
                const size_t hi = (std::min)(n, (w + 1) * SPARSE_WORK_ITEM);
                if (dispatch)
                    VisitSparseRange<true, true>(set, w * SPARSE_WORK_ITEM, hi, wrapped, now, since);
                else
                    VisitSparseRange<true, false>(set, w * SPARSE_WORK_ITEM, hi, wrapped, now, since);
            };
            if (!dispatch)
            {
                for (size_t w = 0; w < items; ++w)
                    runItem(w);
                return items;
            }
            m_scheduler->ParallelFor(items, 1, [&](size_t begin, size_t end, uint32_t /*worker*/)
            {
                for (size_t w = begin; w < end; ++w)
                    runItem(w);
            });
            return items;
        }

        // ---- Entity-range parallel walk ----
        // Phase 1 runs on the calling thread before any worker starts: it decides which chunks
        // are visited, applies every chunk-level stamp the serial walk would apply (plain
        // stores: no worker runs yet), and cuts the visited chunks into 64-aligned ranges
        // grouped into items of at most one grain (ParallelPlan.hpp). Phase 2 runs on the
        // workers: each walks its item's ranges and applies only per-entity marks, so two
        // workers sharing a chunk never write the same location, and no chunk's verdict can
        // read a stamp another worker made during the walk.

        struct ParallelChunkRef
        {
            Archetype* archetype;
            uint32_t chunkIndex;
        };

        struct ParallelWork
        {
            std::vector<ParallelChunkRef> chunks;   // visited chunks in walk order; ParallelRange::chunkSlot indexes this
            std::vector<uint32_t> counts;           // visited slots of each entry of `chunks`
            Detail::ParallelRangePlan plan;
        };

#ifdef ASTRA_BUILD_DEBUG
        // Best effort, like the executor's check: a structural change made from a worker is a
        // data race whether or not this fires.
        void AssertNoStructuralChangeInParallelWalk(uint32_t startStructural, uint32_t startSparse) const
        {
            ASTRA_ASSERT(m_archetypeManager->m_structuralChangeCounter.load(std::memory_order_acquire) == startStructural &&
                         m_archetypeManager->GetSparseStructuralCounter() == startSparse,
                "Structural mutation (create/destroy entity, add/remove component) detected during View::ParallelForEach. "
                "A parallel body must not change structure: record the change into sub.Commands() or a CommandBuffer "
                "and apply it after the walk.");
        }
#endif

        template<size_t... OptIs>
        ASTRA_FORCEINLINE static std::array<bool, sizeof...(OptIs)> OptionalPresence([[maybe_unused]] Archetype* archetype, std::index_sequence<OptIs...>)
        {
            return { archetype->HasComponent<std::tuple_element_t<OptIs, OptionalTypes>>()... };
        }

        // The one per-chunk visit decision of a parallel walk: false for a chunk the serial
        // walk would not visit; for a visited chunk, applies the chunk-level stamp the serial
        // walk applies and returns true. Calling thread only. `scratch` holds the storage
        // path's word sets.
        template<size_t NOpt>
        bool ChunkVerdictAndStamp([[maybe_unused]] Archetype* archetype, ArchetypeChunk* chunk,
                                  [[maybe_unused]] const std::array<bool, NOpt>& hasOptional, [[maybe_unused]] Tick now,
                                  [[maybe_unused]] Tick since, [[maybe_unused]] ChunkFilter& scratch)
        {
            const size_t count = chunk->GetCount();
            if (count == 0)
                return false;
            const ArchetypeColumnMeta& cm = archetype->GetColumnMeta();
            if (UsesStoragePath())
            {
                // The order BeginStorageChunk uses: the change reject before the stamp, then
                // every per-chunk constraint, then the visit stamp.
                if constexpr (HasChangeFilter)
                {
                    if (!ChangeChunkPassesStorage<false>(chunk, cm, since))
                        return false;
                }
                scratch.nExclude = 0;   // BuildChunkFilter appends
                scratch.nRequire = 0;
                if (!BuildChunkFilter(archetype, chunk, count, scratch))
                    return false;
                StampVisit<false>(chunk, cm, now,
                                  std::make_index_sequence<std::tuple_size_v<RequiredTypes>>{},
                                  std::make_index_sequence<NOpt>{});
                return true;
            }
            if constexpr (HasSparseArg)
            {
                return false;   // UsesStoragePath() is always true here
            }
            else
            {
                if constexpr (HasChunkFilter)
                {
                    // The order VisitChunkTable uses: the change reject reads the column version
                    // before this chunk is stamped, then the whole-chunk enabled reject.
                    if constexpr (HasChangeFilter)
                    {
                        if (!ChangeChunkPasses(chunk, cm, since))
                            return false;
                    }
                    if (AnyRequiredFullyDisabled(chunk, cm, count, std::make_index_sequence<std::tuple_size_v<EnabledRequiredFilter>>{}))
                        return false;
                }
                StampChunkForYields(chunk, cm, hasOptional, now,
                                    std::make_index_sequence<std::tuple_size_v<RequiredTypes>>{},
                                    std::make_index_sequence<NOpt>{});
                return true;
            }
        }

        // True when some required enableable column (IncludeDisabled excluded) is disabled for
        // every entity of the chunk: the Table path's whole-chunk enabled reject, the same test
        // ResolveOneRequired folds into its `anyFull` flag.
        template<size_t... Fs>
        ASTRA_FORCEINLINE static bool AnyRequiredFullyDisabled([[maybe_unused]] ArchetypeChunk* chunk, [[maybe_unused]] const ArchetypeColumnMeta& cm,
                                                               [[maybe_unused]] size_t count, std::index_sequence<Fs...>) noexcept
        {
            return ((chunk->GetDisabledCount(cm.idToColumn[TypeID<std::tuple_element_t<Fs, EnabledRequiredFilter>>::Value()])
                        == static_cast<uint32_t>(count)) || ...);
        }

        // Phase 1: archetypes in m_archetypes order, chunks ascending, then the range plan.
        void PlanParallelWork(Tick now, Tick since, uint32_t workers, ParallelWork& out)
        {
            out.chunks.clear();
            out.counts.clear();
            ChunkFilter scratch;
            for (Archetype* archetype : m_archetypes)
            {
                const auto hasOptional = OptionalPresence(archetype, std::make_index_sequence<std::tuple_size_v<OptionalTypes>>{});
                const auto& chunks = archetype->GetChunks();
                for (size_t i = 0; i < chunks.size(); ++i)
                {
                    ArchetypeChunk* chunk = chunks[i].get();
                    if (!ChunkVerdictAndStamp(archetype, chunk, hasOptional, now, since, scratch))
                        continue;
                    out.chunks.push_back({archetype, static_cast<uint32_t>(i)});
                    out.counts.push_back(static_cast<uint32_t>(chunk->GetCount()));
                }
            }
            Detail::BuildParallelRangePlan(out.counts, workers, out.plan);
        }

        // Phase 2: the ranges of one item, in order. `Par`: the item runs on a worker while
        // others run, so a location several ranges share (a Universal page version) is
        // written through its relaxed-atomic arm; false only when the items run inline on
        // the calling thread. Every access to such a location during a walk uses one arm.
        template<bool Par, typename Func>
        ASTRA_FORCEINLINE void RunParallelItem(const ParallelWork& work, size_t item, Func& func, Tick now, Tick since)
        {
            const Detail::ParallelRangePlan& plan = work.plan;
            for (uint32_t r = plan.itemStarts[item]; r < plan.itemStarts[item + 1]; ++r)
            {
                const Detail::ParallelRange& range = plan.ranges[r];
                const ParallelChunkRef& ref = work.chunks[range.chunkSlot];
                RunParallelRange<Par>(ref.archetype, ref.chunkIndex, range.begin, range.end, func, now, since,
                                      RequiredTypes{}, OptionalTypes{});
            }
        }

        // One range [begin, end) of one visited chunk: per-entity work only. The chunk is
        // re-read and `end` clamped to its count, so a body that changed structure (a misuse,
        // refused by the Debug guard) cannot make a Release build walk past the chunk.
        template<bool Par, typename Func, typename... Required, typename... Optional>
        ASTRA_FORCEINLINE void RunParallelRange(Archetype* archetype, size_t chunkIndex, size_t begin, size_t end, Func& func,
                                                [[maybe_unused]] Tick now, [[maybe_unused]] Tick since,
                                                std::tuple<Required...>, std::tuple<Optional...>)
        {
            // The dispatch of VisitChunkFiltered: a Sparse argument takes the inline storage walk
            // (its hot path), a Universal member the split one, every other view a Table walk.
            constexpr auto reqSeq = std::make_index_sequence<sizeof...(Required)>{};
            constexpr auto optSeq = std::make_index_sequence<sizeof...(Optional)>{};
            if constexpr (HasSparseArg)
            {
                const auto& chunks = archetype->GetChunks();
                if (chunkIndex >= chunks.size()) ASTRA_UNLIKELY
                    return;
                VisitRangeStorageInline<Par>(archetype, chunks[chunkIndex].get(), begin, end, func, now, since, reqSeq, optSeq);
            }
            else
            {
                if (m_anyUniversal) ASTRA_UNLIKELY
                {
                    const auto& chunks = archetype->GetChunks();
                    if (chunkIndex >= chunks.size()) ASTRA_UNLIKELY
                        return;
                    VisitRangeStorage<Par>(archetype, chunks[chunkIndex].get(), begin, end, func, now, since, reqSeq, optSeq);
                    return;
                }
                if constexpr (!HasChunkFilter)
                {
                    if constexpr (sizeof...(Optional) == 0 && !HasTrackedYield)
                        archetype->template ForEachRange<Required...>(chunkIndex, begin, end, func);
                    else
                        RangeWithOptional(archetype, chunkIndex, begin, end, func, now, reqSeq, optSeq);
                }
                else
                {
                    const auto& chunks = archetype->GetChunks();
                    if (chunkIndex >= chunks.size()) ASTRA_UNLIKELY
                        return;
                    VisitRangeTable(archetype, chunks[chunkIndex].get(), begin, end, func, now, since, reqSeq, optSeq);
                }
            }
        }

        // The per-entity change tier of BuildExcluded over the slots [lo, lo + n) only: local
        // bit i of `excluded` is slot lo + i. Each worker scans only its own range, so it never
        // reads a tick another worker's Mut<T> is writing.
        template<bool UseAdded, typename... Ts>
        ASTRA_FORCEINLINE static void BuildExcludedRange([[maybe_unused]] ArchetypeChunk* chunk, [[maybe_unused]] const ArchetypeColumnMeta& cm,
                                                         [[maybe_unused]] size_t lo, [[maybe_unused]] size_t n, [[maybe_unused]] Tick since,
                                                         [[maybe_unused]] uint64_t* excluded, [[maybe_unused]] bool& anyExcluded, std::tuple<Ts...>*) noexcept
        {
            ((IsChangeTrackedV<Ts>
                ? ExcludeNotNewer<UseAdded>(chunk->GetTicks(cm.idToColumn[TypeID<std::remove_const_t<Ts>>::Value()]) + lo, n, since, excluded, anyExcluded)
                : void()), ...);
        }

        // Phase-2 filtered walk of the slots [lo, hi) of one visited chunk (VisitChunkTable
        // without its whole-chunk rejects and its chunk stamp, which phase 1 applied). `lo` is
        // a multiple of 64, so every chunk word set is offset by lo / 64 whole words and local
        // run index i is slot lo + i. The change-exclude words are this range's own scratch,
        // indexed from 0.
        template<typename Func, size_t... ReqIs, size_t... OptIs>
        ASTRA_FORCEINLINE void VisitRangeTable(Archetype* archetype, ArchetypeChunk* chunk, size_t lo, size_t hi, Func& func,
                                               [[maybe_unused]] Tick now, [[maybe_unused]] Tick since,
                                               std::index_sequence<ReqIs...> reqSeq, std::index_sequence<OptIs...> optSeq)
        {
            const size_t count = chunk->GetCount();
            if (hi > count)
                hi = count;
            if (lo >= hi)
                return;
            ASTRA_ASSERT(lo % Detail::kParallelAlign == 0, "View: a range inside a chunk must start on a 64-slot boundary");

            const ArchetypeColumnMeta& cm = archetype->GetColumnMeta();
            std::array<bool, sizeof...(OptIs)> hasOptional =
            {
                archetype->HasComponent<std::tuple_element_t<OptIs, OptionalTypes>>()...
            };
            std::tuple<std::tuple_element_t<ReqIs, RequiredTypes>*...> reqPtrs =
            {
                chunk->GetComponentArray<std::tuple_element_t<ReqIs, RequiredTypes>>()...
            };
            std::tuple<std::tuple_element_t<OptIs, OptionalTypes>*...> optPtrs =
            {
                (hasOptional[OptIs] ? chunk->GetComponentArray<std::tuple_element_t<OptIs, OptionalTypes>>() : nullptr)...
            };
            const auto& entities = chunk->GetEntities();

            constexpr size_t NReq = std::tuple_size_v<EnabledRequiredFilter>;
            const uint64_t* wordSets[NReq + 1];               // enabled sets + (optional) excluded set
            bool allZero = true;
            // The whole-chunk reject was decided in phase 1; a fully disabled set only yields no run here.
            (void)ResolveRequiredFilter(chunk, cm, count, wordSets, allZero, std::make_index_sequence<NReq>{});
            [&]<size_t... Fs>(std::index_sequence<Fs...>)
            {
                ((wordSets[Fs] = wordSets[Fs] ? wordSets[Fs] + (lo >> 6) : nullptr), ...);
            }(std::make_index_sequence<NReq>{});
            size_t setCount = NReq;

            [[maybe_unused]] SmallVector<uint64_t, 64> excluded;   // 64 inline words = 4096 slots before a heap step
            if constexpr (HasTrackedChangeTerm)
            {
                excluded.assign((hi - lo + 63) >> 6, 0ull);
                bool anyExcluded = false;
                BuildExcludedRange<false>(chunk, cm, lo, hi - lo, since, excluded.data(), anyExcluded, static_cast<ChangedTypes*>(nullptr));
                BuildExcludedRange<true >(chunk, cm, lo, hi - lo, since, excluded.data(), anyExcluded, static_cast<AddedTypes*>(nullptr));
                if (anyExcluded)
                {
                    wordSets[setCount++] = excluded.data();
                    allZero = false;
                }
            }

            [[maybe_unused]] EntityTicks* reqTicks[sizeof...(ReqIs) == 0 ? 1 : sizeof...(ReqIs)] = {};
            [[maybe_unused]] EntityTicks* optTicks[sizeof...(OptIs) == 0 ? 1 : sizeof...(OptIs)] = {};
            if constexpr (HasTrackedYield)
                ResolveTrackedTicks(chunk, cm, hasOptional, reqTicks, optTicks, reqSeq, optSeq);

            if constexpr (HasOptionalFilter)
            {
                (CheckOptionalAllEnabled<OptIs>(optPtrs, chunk, cm, allZero), ...);
            }

            if (allZero)
            {
                InvokeEntityCallbackFiltered<true>(entities, reqPtrs, optPtrs, lo, hi, chunk, cm, func, reqSeq, optSeq, reqTicks, optTicks, now);
                return;
            }
            Detail::ForEachEnabledRun(wordSets, setCount, hi - lo,
                [&](size_t begin, size_t end)
                {
                    InvokeEntityCallbackFiltered<true>(entities, reqPtrs, optPtrs, lo + begin, lo + end, chunk, cm, func, reqSeq, optSeq, reqTicks, optTicks, now);
                });
        }

        // The unfiltered range body with optionals or tracked yields: the setup of the
        // serial ForEachWithOptional without its chunk stamp, over [begin, end).
        template<typename Func, size_t... RequiredTs, size_t... OptionalTs>
        ASTRA_FORCEINLINE void RangeWithOptional(Archetype* archetype, size_t chunkIndex, size_t begin, size_t end, Func& func,
                                                 [[maybe_unused]] Tick now,
                                                 std::index_sequence<RequiredTs...>, std::index_sequence<OptionalTs...>)
        {
            const auto& chunks = archetype->GetChunks();
            if (chunkIndex >= chunks.size()) ASTRA_UNLIKELY
                return;
            ArchetypeChunk* chunk = chunks[chunkIndex].get();
            const size_t count = chunk->GetCount();
            if (end > count)
                end = count;
            if (begin >= end)
                return;

            const std::array<bool, sizeof...(OptionalTs)> hasOptional = OptionalPresence(archetype, std::index_sequence<OptionalTs...>{});
            const auto& cm = archetype->GetColumnMeta();

            std::tuple<std::tuple_element_t<RequiredTs, RequiredTypes>*...> requiredPtrs =
            {
                chunk->GetComponentArray<std::tuple_element_t<RequiredTs, RequiredTypes>>()...
            };
            std::tuple<std::tuple_element_t<OptionalTs, OptionalTypes>*...> optionalPtrs =
            {
                (hasOptional[OptionalTs] ? chunk->GetComponentArray<std::tuple_element_t<OptionalTs, OptionalTypes>>() : nullptr)...
            };

            // Tick columns for Mut<T> / optional marks (tracked yields only). Per entity, so
            // workers on other ranges of this chunk write other slots.
            [[maybe_unused]] EntityTicks* reqTicks[sizeof...(RequiredTs) == 0 ? 1 : sizeof...(RequiredTs)] = {};
            [[maybe_unused]] EntityTicks* optTicks[sizeof...(OptionalTs) == 0 ? 1 : sizeof...(OptionalTs)] = {};
            if constexpr (HasTrackedYield)
                ResolveTrackedTicks(chunk, cm, hasOptional, reqTicks, optTicks,
                                    std::index_sequence<RequiredTs...>{}, std::index_sequence<OptionalTs...>{});

            InvokeEntityCallbackFiltered<true>(chunk->GetEntities(), requiredPtrs, optionalPtrs, begin, end, chunk, cm, func,
                                               std::index_sequence<RequiredTs...>{}, std::index_sequence<OptionalTs...>{},
                                               reqTicks, optTicks, now);
        }

        // Enabled-only filter of one required enableable T (IncludeDisabled opts out
        // upstream): the column's disabled words for Table, the chunk's disabled MIRROR
        // (P3) for Sparse/Universal. False when every entity of the chunk is disabled.
        template<typename T>
        bool ExcludeDisabled(ArchetypeChunk* chunk, const ArchetypeColumnMeta& cm, size_t count, ChunkFilter& f) const
        {
            using Bare = std::remove_const_t<T>;
            const uint64_t* words = nullptr;
            uint32_t dc = 0;
            if (m_kinds[PlanIndex<Bare>] == StorageKind::Table)
            {
                const int col = cm.idToColumn[TypeID<Bare>::Value()];   // required => present
                dc = chunk->GetDisabledCount(col);
                words = chunk->GetDisabledWords(col);
            }
            else
            {
                const StoreRef& s = m_stores[PlanIndex<Bare>];
                if (s.slot < 0)
                    return true;
                const auto* b = chunk->FindSparseBlock(static_cast<uint16_t>(s.slot));
                if (!b || !b->disabled)
                    return true;
                dc = b->disabledCount;
                words = b->disabled;
            }
            if (dc == 0)
                return true;
            if (dc == static_cast<uint32_t>(count))
                return false;
            ASTRA_ASSERT(f.nExclude < MaxWordSets, "View::ChunkFilter: exclude word-set capacity exceeded");
            f.exclude[f.nExclude++] = words;
            return true;
        }

        // Not<U> on a Universal U: while U's column exists every live entity holds it (the
        // column is always filled for all of them, s4.4), so nothing matches. With no column
        // (U suspended after a module unload) no entity holds U, so Not<U> matches all,
        // consistent with HasComponent == false. Decided per walk from the resolved stores,
        // never cached with the archetype list.
        ASTRA_NODISCARD bool ExcludedUniversalHeld(const StoreArray& st) const noexcept
        {
            bool held = false;
            [&]<typename... Ts>(std::tuple<Ts...>*)
            {
                ((held = held || (m_kinds[PlanIndex<Ts>] == StorageKind::Universal && st[PlanIndex<Ts>].universal != nullptr)), ...);
            }(static_cast<ExcludedTypes*>(nullptr));
            return held;
        }

        // Every per-chunk constraint. Returns false when nothing in the chunk can match.
        bool BuildChunkFilter(Archetype* archetype, [[maybe_unused]] ArchetypeChunk* chunk,
                              [[maybe_unused]] size_t count, [[maybe_unused]] ChunkFilter& f) const
        {
            [[maybe_unused]] const ArchetypeColumnMeta& cm = archetype->GetColumnMeta();
            bool pass = true;
            if (m_anyUniversal) ASTRA_UNLIKELY
            {
                // A declared Universal with no column (suspended after a module unload):
                // no entity of any chunk holds it.
                [&]<typename... Ts>(std::tuple<Ts...>*)
                {
                    ((pass = pass && (m_kinds[PlanIndex<std::remove_const_t<Ts>>] != StorageKind::Universal
                                      || m_stores[PlanIndex<std::remove_const_t<Ts>>].universal != nullptr)), ...);
                }(static_cast<NamedRequiredTypes*>(nullptr));
                pass = pass && !ExcludedUniversalHeld(m_stores);
            }
            [&]<typename... Ts>(std::tuple<Ts...>*)
            {
                ((pass = pass && RequirePresent<std::remove_const_t<Ts>>(chunk, count, f)), ...);
            }(static_cast<SparseRequiredTypes*>(nullptr));
            [&]<typename... Ts>(std::tuple<Ts...>*)
            {
                ((pass = pass && ExcludeDisabled<Ts>(chunk, cm, count, f)), ...);
            }(static_cast<EnabledRequiredFilter*>(nullptr));
            [&]<typename... Ts>(std::tuple<Ts...>*)
            {
                ((pass = pass && ExcludePresent<std::remove_const_t<Ts>>(chunk, count, f)), ...);
            }(static_cast<SparseExcludedTypes*>(nullptr));
            if constexpr (NGroups > 0)
            {
                if (!pass)
                    return false;
                const ComponentMask& mask = archetype->GetMask();
                [&]<typename... Gs>(std::tuple<Gs...>*)
                {
                    size_t g = 0;   // a failed group short-circuits the rest, so the index never matters after it
                    ((pass = pass && BuildAnyGroupWords<Gs>(chunk, mask, count, f, g++)), ...);
                }(static_cast<AnyGroupTypes*>(nullptr));
                [&]<typename... Gs>(std::tuple<Gs...>*)
                {
                    size_t g = std::tuple_size_v<AnyGroupTypes>;
                    ((pass = pass && BuildOneOfGroupWords<Gs>(chunk, mask, count, f, g++)), ...);
                }(static_cast<OneOfGroupTypes*>(nullptr));
            }
            return pass;
        }

        // ---- Changed<T> / Added<T> on the storage path (spec s6.3) ----
        // Chunk tier of one term: a Table term rejects on its column version, an
        // untracked Sparse term on the per-component coarse version (the source
        // Registry::IsChanged reads). Tracked Sparse and Universal terms are decided per
        // entity.
        template<typename T, bool Par = false>
        bool ChangeTermChunkPasses(ArchetypeChunk* chunk, const ArchetypeColumnMeta& cm, Tick since) const
        {
            using Bare = std::remove_const_t<T>;
            switch (m_kinds[PlanIndex<Bare>])
            {
            case StorageKind::Table:
                return IsNewer(chunk->template GetColumnVersion<Par>(cm.idToColumn[TypeID<Bare>::Value()]), since);
            case StorageKind::Sparse:
                if constexpr (IsChangeTrackedV<Bare>)
                    return true;
                else
                {
                    ComponentStorage* storage = m_archetypeManager->GetComponentStorage();
                    return storage && IsNewer(storage->template CoarseVersion<Par>(TypeID<Bare>::Value()), since);
                }
            case StorageKind::Universal:
                return true;
            }
            return true;
        }
        template<bool Par, typename... Ts>
        bool AllChangeTermsPass([[maybe_unused]] ArchetypeChunk* chunk, [[maybe_unused]] const ArchetypeColumnMeta& cm,
                                [[maybe_unused]] Tick since, std::tuple<Ts...>*) const
        {
            return (ChangeTermChunkPasses<Ts, Par>(chunk, cm, since) && ...);
        }
        template<bool Par = false>
        bool ChangeChunkPassesStorage(ArchetypeChunk* chunk, const ArchetypeColumnMeta& cm, Tick since) const
        {
            return AllChangeTermsPass<Par>(chunk, cm, since, static_cast<ChangedTypes*>(nullptr))
                && AllChangeTermsPass<Par>(chunk, cm, since, static_cast<AddedTypes*>(nullptr));
        }

        // Per-entity tier of one term: set the bit of every entity whose tick is NOT newer
        // than `since` (an absent element fails; the presence words exclude it anyway).
        template<bool UseAdded, bool Par, typename T>
        void ExcludeNotNewerStorage([[maybe_unused]] ArchetypeChunk* chunk, [[maybe_unused]] const ArchetypeColumnMeta& cm,
                                    [[maybe_unused]] size_t count, [[maybe_unused]] Tick since,
                                    [[maybe_unused]] uint64_t* excluded, [[maybe_unused]] bool& anyExcluded) const
        {
            using Bare = std::remove_const_t<T>;
            const Entity* es = chunk->GetEntities().data();
            switch (m_kinds[PlanIndex<Bare>])
            {
            case StorageKind::Table:
                if constexpr (IsChangeTrackedV<Bare>)
                    ExcludeNotNewer<UseAdded>(chunk->GetTicks(cm.idToColumn[TypeID<Bare>::Value()]), count, since, excluded, anyExcluded);
                break;
            case StorageKind::Sparse:
                if constexpr (IsChangeTrackedV<Bare>)
                {
                    const SparseSet* set = m_stores[PlanIndex<Bare>].sparse;
                    for (size_t i = 0; i < count; ++i)
                    {
                        const EntityTicks* t = set ? set->Ticks(es[i]) : nullptr;
                        const bool fails = !t || !IsNewer(UseAdded ? t->added : t->changed, since);
                        excluded[i >> 6] |= static_cast<uint64_t>(fails) << (i & 63);
                        anyExcluded |= fails;
                    }
                }
                break;
            case StorageKind::Universal:
            {
                const UniversalColumn* col = m_stores[PlanIndex<Bare>].universal;
                for (size_t i = 0; i < count; ++i)
                {
                    const Tick t = col ? (UseAdded ? col->template AddedTick<Par>(es[i]) : col->template ChangedTick<Par>(es[i])) : Tick{0};
                    const bool fails = !IsNewer(t, since);
                    excluded[i >> 6] |= static_cast<uint64_t>(fails) << (i & 63);
                    anyExcluded |= fails;
                }
                break;
            }
            }
        }
        template<bool UseAdded, bool Par, typename... Ts>
        void BuildChangeExcludedStorage([[maybe_unused]] ArchetypeChunk* chunk, [[maybe_unused]] const ArchetypeColumnMeta& cm,
                                        [[maybe_unused]] size_t count, [[maybe_unused]] Tick since,
                                        [[maybe_unused]] uint64_t* excluded, [[maybe_unused]] bool& anyExcluded, std::tuple<Ts...>*) const
        {
            (ExcludeNotNewerStorage<UseAdded, Par, Ts>(chunk, cm, count, since, excluded, anyExcluded), ...);
        }

        // ---- Fetching (spec s6.4) ----
        // Per-chunk element source of one yielded type; At() is the per-entity fetch.
        // The Table-vs-Sparse choice is made at COMPILE TIME from the trait (a Table
        // type reads base[i], a Sparse type the set's dense element by entity), so
        // neither pays a per-entity kind test. Universal is a per-chunk flag: a type
        // declared Universal in this registry reads its slot-indexed page element
        // through a page cursor (RULINGS Task 24: one loop-invariant branch accepted).
        template<typename T>
        struct Fetch
        {
            using Bare = std::remove_const_t<T>;
            static constexpr bool SparseTrait = StorageOfV<Bare> == Storage::Sparse;

            Bare*            base = nullptr;          // Table: column base in this chunk
            ArchetypeChunk*  chunk = nullptr;         // Table: for the disabled-bit test
            int              col = -1;                // Table: column ordinal, -1 = absent here
            EntityTicks*     ticks = nullptr;         // Table: tick column (tracked only)
            SparseSet*       sparse = nullptr;        // Sparse trait; null while no set exists
            UniversalColumn* universal = nullptr;     // declared Universal here; null while no column exists
            bool             isUniversal = false;     // the type is Universal in this registry
            UniversalColumn::Cursor cursor{};         // Universal page cursor

            ASTRA_FORCEINLINE Bare* At([[maybe_unused]] Entity e, [[maybe_unused]] size_t i) noexcept
            {
                if constexpr (std::is_empty_v<Bare>)
                {
                    static Bare s_emptyInstance{};    // a present tag (RequiredElement's contract)
                    return &s_emptyInstance;
                }
                else
                {
                    if (isUniversal) ASTRA_UNLIKELY
                        return universal ? static_cast<Bare*>(universal->GetCached(e, cursor)) : nullptr;
                    if constexpr (SparseTrait)
                        return sparse ? static_cast<Bare*>(sparse->Get(e)) : nullptr;
                    else
                        return base ? base + i : nullptr;
                }
            }

            // Optional yield: null when absent, or disabled under an enableable T. An
            // Optional TAG yields null, the pre-existing ForEach behaviour for Table tags
            // (their column base is null), kept for parity (D2).
            ASTRA_FORCEINLINE Bare* OptionalAt([[maybe_unused]] Entity e, [[maybe_unused]] size_t i) noexcept
            {
                if constexpr (std::is_empty_v<Bare>)
                {
                    return nullptr;
                }
                else
                {
                    Bare* p = At(e, i);
                    if constexpr (IsEnableableV<Bare>)
                    {
                        if (p)
                        {
                            bool disabled;
                            if (isUniversal)
                                disabled = universal->IsDisabled(e);
                            else if constexpr (SparseTrait)
                                disabled = sparse->IsDisabled(e);
                            else
                                disabled = chunk->IsDisabled(col, i);
                            if (disabled)
                                return nullptr;
                        }
                    }
                    return p;
                }
            }
        };

        template<typename T>
        ASTRA_FORCEINLINE Fetch<T> MakeFetch(ArchetypeChunk* chunk, const ArchetypeColumnMeta& cm, const StoreArray& st) const noexcept
        {
            using Bare = std::remove_const_t<T>;
            Fetch<T> f;
            const StoreRef& s = st[PlanIndex<Bare>];
            if (m_kinds[PlanIndex<Bare>] == StorageKind::Universal)
            {
                f.isUniversal = true;
                f.universal = s.universal;
            }
            else if constexpr (Fetch<T>::SparseTrait)
            {
                f.sparse = s.sparse;
            }
            else
            {
                f.chunk = chunk;
                f.col = cm.idToColumn[TypeID<Bare>::Value()];
                if constexpr (!std::is_empty_v<Bare>)
                {
                    if (f.col >= 0)
                    {
                        f.base = static_cast<Bare*>(chunk->GetComponentArrayByID(TypeID<Bare>::Value()));
                        if constexpr (IsChangeTrackedV<Bare>)
                            f.ticks = chunk->GetTicks(f.col);
                    }
                }
            }
            return f;
        }

        // Coarse stamp of the non-const TABLE-kind yields present on this archetype.
        // Sparse/Universal elements have no chunk column; Task 25 stamps their stores.
        template<typename T, bool Par>
        ASTRA_FORCEINLINE void StampTableYield([[maybe_unused]] ArchetypeChunk* chunk, [[maybe_unused]] const ArchetypeColumnMeta& cm,
                                               [[maybe_unused]] Tick now) const
        {
            if constexpr (Detail::IsMutableYield<T>)
            {
                using Bare = std::remove_const_t<T>;
                if (m_kinds[PlanIndex<Bare>] != StorageKind::Table)
                    return;
                const int col = cm.idToColumn[TypeID<Bare>::Value()];
                if (col >= 0)                                   // an Optional absent here has none
                    chunk->template StampColumn<Par>(col, now);
            }
        }
        template<bool Par, size_t... ReqIs, size_t... OptIs>
        ASTRA_FORCEINLINE void StampChunkStorage([[maybe_unused]] ArchetypeChunk* chunk, [[maybe_unused]] const ArchetypeColumnMeta& cm,
                                                 [[maybe_unused]] Tick now, std::index_sequence<ReqIs...>, std::index_sequence<OptIs...>) const
        {
            (StampTableYield<std::tuple_element_t<ReqIs, RequiredTypes>, Par>(chunk, cm, now), ...);
            (StampTableYield<std::tuple_element_t<OptIs, OptionalTypes>, Par>(chunk, cm, now), ...);
        }

        // ---- Write stamps for Sparse/Universal yields (spec s6.4) ----
        // Mut<T> marks the element's own ticks (TicksFor). The helpers below stamp the
        // sources Registry::IsChanged reads for the NON-tracked and raw-pointer yields.

        // Coarse write stamp of a non-const UNTRACKED Sparse yield: the per-component
        // version IsChanged reads for untracked Sparse (Task 20), once per visited chunk
        // -- the Table column stamp's twin. SHARED LOCATION (Task 28 atomic_ref pass):
        // ComponentStorage's coarse slot for this component.
        // `Gated` (Optional yields): stamp only when this chunk holds the type -- Table
        // parity, where an Optional absent from the archetype has no column to stamp.
        // Required args are already guaranteed present by RequirePresent. A Sparse-trait
        // type declared Universal in this registry is skipped: its coarse version is
        // never read (StoreTickNewer reads the page version).
        template<typename T, bool Gated, bool Par>
        ASTRA_FORCEINLINE void StampSparseCoarse([[maybe_unused]] ArchetypeChunk* chunk, [[maybe_unused]] ComponentStorage* storage,
                                                 [[maybe_unused]] Tick now) const
        {
            using Bare = std::remove_const_t<T>;
            if constexpr (Detail::IsMutableYield<T> && !IsChangeTrackedV<Bare> && StorageOfV<Bare> == Storage::Sparse)
            {
                if (!storage || m_kinds[PlanIndex<Bare>] != StorageKind::Sparse)
                    return;
                if constexpr (Gated)
                {
                    const StoreRef& s = m_stores[PlanIndex<Bare>];
                    if (s.slot < 0)
                        return;
                    const auto* b = chunk->FindSparseBlock(static_cast<uint16_t>(s.slot));
                    if (!b || b->presentCount == 0)
                        return;
                }
                storage->template StampCoarse<Par>(TypeID<Bare>::Value(), now);
            }
        }

        // The "stamp a visit" helper: everything a visited (not whole-chunk-rejected)
        // chunk stamps once -- the Table column versions and the untracked-Sparse coarse
        // versions. Tasks 28 and 29 call this instead of repeating the folds.
        template<bool Par = false, size_t... ReqIs, size_t... OptIs>
        ASTRA_FORCEINLINE void StampVisit(ArchetypeChunk* chunk, const ArchetypeColumnMeta& cm, Tick now,
                                          std::index_sequence<ReqIs...> reqSeq, std::index_sequence<OptIs...> optSeq) const
        {
            StampChunkStorage<Par>(chunk, cm, now, reqSeq, optSeq);
            [[maybe_unused]] ComponentStorage* storage = m_archetypeManager->GetComponentStorage();
            (StampSparseCoarse<std::tuple_element_t<ReqIs, RequiredTypes>, false, Par>(chunk, storage, now), ...);
            (StampSparseCoarse<std::tuple_element_t<OptIs, OptionalTypes>, true, Par>(chunk, storage, now), ...);
        }

        // Per-entity write stamp of a non-const UNTRACKED Universal required yield: its
        // page version, the per-entity twin of the column stamp. A tracked one is handed
        // out as Mut<T>, which marks on use. SHARED LOCATION (Task 28 atomic_ref pass):
        // the Universal page version.
        template<typename T, bool Par, typename F>
        ASTRA_FORCEINLINE void StampRequiredStore([[maybe_unused]] F& f, [[maybe_unused]] Entity e, [[maybe_unused]] Tick now) const noexcept
        {
            if constexpr (Detail::IsMutableYield<T> && !IsChangeTrackedV<std::remove_const_t<T>>)
            {
                if (f.isUniversal && f.universal)
                    f.universal->template MarkWritten<Par>(e, now);
            }
        }

        // A PRESENT non-const Optional (plan deviation 5: a tracked one is yielded as a
        // raw pointer, so it marks unconditionally, for every kind); an untracked
        // Universal one bumps its page (SHARED LOCATION, Task 28). Untracked Sparse:
        // StampSparseCoarse; untracked Table: the chunk column stamp. `present` is the
        // pointer about to be handed out (null when absent or disabled).
        template<typename T, bool Par, typename F>
        ASTRA_FORCEINLINE void StampOptionalStore([[maybe_unused]] F& f, [[maybe_unused]] const void* present,
                                                  [[maybe_unused]] Entity e, [[maybe_unused]] size_t i,
                                                  [[maybe_unused]] Tick now) const noexcept
        {
            if constexpr (Detail::IsMutableYield<T>)
            {
                using Bare = std::remove_const_t<T>;
                if (!present)
                    return;
                if (f.isUniversal)
                {
                    if (f.universal)
                        f.universal->template MarkWritten<Par>(e, now);
                }
                else if constexpr (IsChangeTrackedV<Bare>)
                {
                    if constexpr (F::SparseTrait)
                    {
                        if (EntityTicks* t = f.sparse->Ticks(e))
                            t->changed = now;
                    }
                    else if (f.ticks)
                        f.ticks[i].changed = now;
                }
            }
        }

        // Tick slot for a Mut<T> yield, from the element's OWN store: the chunk's tick
        // column for Table, SparseSet::Ticks / UniversalColumn::Ticks otherwise. A tracked
        // type always has one; the scratch slot is only a Release-mode backstop so a
        // broken invariant cannot write through null.
        template<typename T>
        ASTRA_FORCEINLINE EntityTicks* TicksFor(Fetch<T>& f, Entity e, size_t i) const noexcept
        {
            EntityTicks* t = nullptr;
            if (f.isUniversal)
                t = f.universal ? f.universal->Ticks(e) : nullptr;
            else if constexpr (Fetch<T>::SparseTrait)
                t = f.sparse ? f.sparse->Ticks(e) : nullptr;
            else
                t = f.ticks ? f.ticks + i : nullptr;
            ASTRA_ASSERT(t != nullptr, "View: a change-tracked Mut<T> yield has no tick slot in its store");
            if (!t) ASTRA_UNLIKELY
            {
                thread_local EntityTicks s_backstop{};
                return &s_backstop;
            }
            return t;
        }

        template<size_t K, typename F>
        ASTRA_FORCEINLINE typename YieldType<std::tuple_element_t<K, RequiredTypes>>::type
        MakeStorageYield([[maybe_unused]] F& f, std::remove_const_t<std::tuple_element_t<K, RequiredTypes>>* p,
                         [[maybe_unused]] Entity e, [[maybe_unused]] size_t i, [[maybe_unused]] Tick now) const noexcept
        {
            using R = std::tuple_element_t<K, RequiredTypes>;
            if constexpr (Detail::IsMutableYield<R> && IsChangeTrackedV<R>)
                return Mut<R>(p, TicksFor(f, e, i), now);
            else
                return *p;
        }

        template<typename Tup> struct FetchTupleOf;
        template<typename... Ts> struct FetchTupleOf<std::tuple<Ts...>> { using type = std::tuple<Fetch<Ts>...>; };
        template<typename Tup> struct ElementPtrsOf;
        template<typename... Ts> struct ElementPtrsOf<std::tuple<Ts...>> { using type = std::tuple<std::remove_const_t<Ts>*...>; };

        // The per-entity fetch + stamp sequence, written ONCE (G3): At -> removed-element skip
        // -> OptionalAt -> required stamps -> optional stamps. A required element missing HERE
        // was removed by a structural change made inside this walk (the Debug guard reports it,
        // s4.3, Task 25): the entity is skipped, never dereferenced, and false is returned. The
        // order is load-bearing (Ruling B stamps, Task 25 skip, Task 28 Par stamps). It takes no
        // functor on purpose: force-inlining a helper that receives the user's lambda is what
        // blew MSVC's inlining budget (Task 42 fix 2), so each caller keeps its own yield + call.
        template<bool Stamp, bool Par, typename ReqTuple, typename OptTuple, typename ReqPtrs, typename OptPtrs, size_t... ReqIs, size_t... OptIs>
        ASTRA_FORCEINLINE bool FetchAndStampEntity(Entity e, size_t i, ReqTuple& req, OptTuple& opt, [[maybe_unused]] Tick now,
                                                   ReqPtrs& rp, OptPtrs& op,
                                                   std::index_sequence<ReqIs...>, std::index_sequence<OptIs...>)
        {
            rp = ReqPtrs{ std::get<ReqIs>(req).At(e, i)... };
            if ((... || !std::get<ReqIs>(rp))) ASTRA_UNLIKELY
                return false;
            op = OptPtrs{ std::get<OptIs>(opt).OptionalAt(e, i)... };
            if constexpr (Stamp)
            {
                (StampRequiredStore<std::tuple_element_t<ReqIs, RequiredTypes>, Par>(std::get<ReqIs>(req), e, now), ...);
                (StampOptionalStore<std::tuple_element_t<OptIs, OptionalTypes>, Par>(std::get<OptIs>(opt), std::get<OptIs>(op), e, i, now), ...);
            }
            return true;
        }

        // One matching entity: fetch + stamp (FetchAndStampEntity), yield, call.
        template<bool Stamp, bool Par, typename ReqTuple, typename OptTuple, typename Func, size_t... ReqIs, size_t... OptIs>
        ASTRA_FORCEINLINE void InvokeStorageEntity(Entity e, size_t i, ReqTuple& req, OptTuple& opt, Func& func,
                                                   [[maybe_unused]] Tick now,
                                                   std::index_sequence<ReqIs...> reqSeq, std::index_sequence<OptIs...> optSeq)
        {
            typename ElementPtrsOf<RequiredTypes>::type rp{};
            typename ElementPtrsOf<OptionalTypes>::type op{};
            if (!FetchAndStampEntity<Stamp, Par>(e, i, req, opt, now, rp, op, reqSeq, optSeq))
                return;
            std::tuple<typename YieldType<std::tuple_element_t<ReqIs, RequiredTypes>>::type...> y{
                MakeStorageYield<ReqIs>(std::get<ReqIs>(req), std::get<ReqIs>(rp), e, i, now)... };
            // Called directly, not through std::apply (an out-of-line apply helper would receive
            // the user's functor; see VisitChunkStorage).
            func(e, std::get<ReqIs>(y)..., static_cast<std::tuple_element_t<OptIs, OptionalTypes>*>(std::get<OptIs>(op))...);
        }

        // ---- The storage-path chunk visit (shared by the serial and parallel walks) ----
        //
        // Split so that NO out-of-line function ever receives the user's functor. A pure-Table
        // view instantiates this as its cold `m_anyUniversal` branch; if a callee took the
        // user's lambda, the lambda's by-reference captures would escape for the WHOLE caller
        // and stay in memory in the hot Table loop too (Task 42 fix 2: a `[&counter]` ForEach
        // lambda paid +13..17 % for exactly that, BM_IterateTwoComponentsHalf). So the
        // per-chunk setup and the per-entity fetch + stamp are out of line and see only the
        // walk state, and the inlined part is just the loop that yields and calls `func` --
        // small, so it does not crowd the caller's inlining budget either (force-inlining the
        // whole visit made MSVC stop inlining the hot loop of a five-type view).

        // Per-chunk walk state: the match words, the per-type fetchers, the run cursor and the
        // unvisited rest [next, end) of the current run. Filled in place by BeginStorageChunk
        // (the cursor points into `f`, so the state never moves).
        struct StorageChunkWalk
        {
            ChunkFilter f;
            typename FetchTupleOf<RequiredTypes>::type req;
            typename FetchTupleOf<OptionalTypes>::type opt;
            const Entity* entities = nullptr;
            Detail::MatchingRunCursor runs;
            size_t next = 0;
            size_t end = 0;
        };

        // One visible entity, fetched and stamped, handed to the inlined loop.
        struct StorageEntitySlot
        {
            Entity e{};
            size_t i = 0;
            typename ElementPtrsOf<RequiredTypes>::type rp{};
            typename ElementPtrsOf<OptionalTypes>::type op{};
        };

        // Out of line, before the first entity: the whole-chunk rejects, the match words, the
        // visit stamp and the fetchers. False when the chunk is not visited.
        template<bool Stamp, bool Par, size_t... ReqIs, size_t... OptIs>
        ASTRA_NOINLINE bool BeginStorageChunk(Archetype* archetype, ArchetypeChunk* chunk, [[maybe_unused]] Tick now,
                                              [[maybe_unused]] Tick since, StorageChunkWalk& w,
                                              std::index_sequence<ReqIs...> reqSeq, std::index_sequence<OptIs...> optSeq)
        {
            const size_t count = chunk->GetCount();
            if (count == 0) ASTRA_UNLIKELY
                return false;
            const ArchetypeColumnMeta& cm = archetype->GetColumnMeta();
            if constexpr (HasChangeFilter)
            {
                // Chunk reject first: before the enabled reject and before the stamp -- a
                // rejected chunk is not "visited".
                if (!ChangeChunkPassesStorage<Par>(chunk, cm, since))
                    return false;
            }

            ChunkFilter& f = w.f;
            if (!BuildChunkFilter(archetype, chunk, count, f))
                return false;                             // Tier 2: nothing in this chunk can match
            if constexpr (HasChangeFilter)
            {
                // Per-entity change tier, unioned into the exclude sets (not a reject: the
                // chunk is still visited, Ruling B).
                f.changeExcluded.assign((count + 63) >> 6, 0ull);
                bool anyExcluded = false;
                BuildChangeExcludedStorage<false, Par>(chunk, cm, count, since, f.changeExcluded.data(), anyExcluded, static_cast<ChangedTypes*>(nullptr));
                BuildChangeExcludedStorage<true , Par>(chunk, cm, count, since, f.changeExcluded.data(), anyExcluded, static_cast<AddedTypes*>(nullptr));
                if (anyExcluded)
                {
                    ASTRA_ASSERT(f.nExclude < MaxWordSets, "View::ChunkFilter: exclude word-set capacity exceeded");
                    f.exclude[f.nExclude++] = f.changeExcluded.data();
                }
            }

            // Coarse stamp after every whole-chunk reject (Ruling B: a skipped chunk is
            // not "visited" and must not be stamped).
            if constexpr (Stamp)
                StampVisit<Par>(chunk, cm, now, reqSeq, optSeq);

            w.req = { MakeFetch<std::tuple_element_t<ReqIs, RequiredTypes>>(chunk, cm, m_stores)... };
            w.opt = { MakeFetch<std::tuple_element_t<OptIs, OptionalTypes>>(chunk, cm, m_stores)... };
            w.entities = chunk->GetEntities().data();
            w.runs = Detail::MatchingRunCursor(f.exclude, f.nExclude, f.require, f.nRequire, count);
            w.next = 0;
            w.end = 0;
            return true;
        }

        // Out of line, per entity: the next visible entity of the walk, fetched and stamped by
        // FetchAndStampEntity (the same sequence InvokeStorageEntity runs; a removed element is
        // skipped there). False when the chunk is exhausted.
        template<bool Stamp, bool Par, size_t... ReqIs, size_t... OptIs>
        ASTRA_NOINLINE bool NextStorageEntity(StorageChunkWalk& w, StorageEntitySlot& s, [[maybe_unused]] Tick now,
                                              std::index_sequence<ReqIs...> reqSeq, std::index_sequence<OptIs...> optSeq)
        {
            for (;;)
            {
                if (w.next >= w.end)
                {
                    if (!w.runs.Next(w.next, w.end))
                        return false;
                    continue;
                }
                const size_t i = w.next++;
                const Entity e = w.entities[i];
                if (!FetchAndStampEntity<Stamp, Par>(e, i, w.req, w.opt, now, s.rp, s.op, reqSeq, optSeq))
                    continue;
                s.e = e;
                s.i = i;
                return true;
            }
        }

        // The inlined part: yield and call, nothing else.
        template<bool Stamp, bool Par = false, typename Func, size_t... ReqIs, size_t... OptIs>
        ASTRA_FORCEINLINE void VisitChunkStorage(Archetype* archetype, ArchetypeChunk* chunk, Func& func, Tick now, Tick since,
                                                 std::index_sequence<ReqIs...> reqSeq, std::index_sequence<OptIs...> optSeq)
        {
            StorageChunkWalk w;
            if (!BeginStorageChunk<Stamp, Par>(archetype, chunk, now, since, w, reqSeq, optSeq))
                return;
            StorageEntitySlot s;
            while (NextStorageEntity<Stamp, Par>(w, s, now, reqSeq, optSeq))
            {
                std::tuple<typename YieldType<std::tuple_element_t<ReqIs, RequiredTypes>>::type...> y{
                    MakeStorageYield<ReqIs>(std::get<ReqIs>(w.req), std::get<ReqIs>(s.rp), s.e, s.i, now)... };
                func(s.e, std::get<ReqIs>(y)..., static_cast<std::tuple_element_t<OptIs, OptionalTypes>*>(std::get<OptIs>(s.op))...);
            }
        }

        // The storage-path chunk visit of a view with a Sparse argument (Task 42 fix 4). Such a
        // view never instantiates the Table loop, so there is no hot Table loop for an escaping
        // capture to poison, and this visit IS its hot path: the per-entity fetch + stamp runs
        // inline (InvokeStorageEntity -> FetchAndStampEntity, the sequence the split visit's
        // NextStorageEntity also runs) instead of one out-of-line NextStorageEntity call per
        // yielded entity. Only the per-chunk setup stays out of line (BeginStorageChunk).
        // Table-only views with a Universal member keep the split visit above.
        template<bool Stamp, bool Par = false, typename Func, size_t... ReqIs, size_t... OptIs>
        ASTRA_FORCEINLINE void VisitChunkStorageInline(Archetype* archetype, ArchetypeChunk* chunk, Func& func, Tick now, Tick since,
                                                       std::index_sequence<ReqIs...> reqSeq, std::index_sequence<OptIs...> optSeq)
        {
            static_assert(HasSparseArg, "View: the inline storage visit is for Sparse-argument views only (see VisitChunkStorage)");
            StorageChunkWalk w;
            if (!BeginStorageChunk<Stamp, Par>(archetype, chunk, now, since, w, reqSeq, optSeq))
                return;
            size_t begin = 0;
            size_t end = 0;
            while (w.runs.Next(begin, end))
            {
                for (size_t i = begin; i < end; ++i)
                    InvokeStorageEntity<Stamp, Par>(w.entities[i], i, w.req, w.opt, func, now, reqSeq, optSeq);
            }
        }

        // ---- The storage-path range walk (phase 2 of a parallel walk) ----
        // BeginStorageChunk / NextStorageEntity / VisitChunkStorage(Inline) over the slots
        // [lo, hi) of a chunk phase 1 already decided and stamped: no change reject, no
        // StampVisit. Split the same way, so no out-of-line function receives the user's functor.

        // Per-entity change tier of one term over the slots [lo, lo + n): local bit i of
        // `excluded` is slot lo + i. Reads only the range's own entities.
        template<bool UseAdded, bool Par, typename T>
        void ExcludeNotNewerStorageRange([[maybe_unused]] ArchetypeChunk* chunk, [[maybe_unused]] const ArchetypeColumnMeta& cm,
                                         [[maybe_unused]] size_t lo, [[maybe_unused]] size_t n, [[maybe_unused]] Tick since,
                                         [[maybe_unused]] uint64_t* excluded, [[maybe_unused]] bool& anyExcluded) const
        {
            using Bare = std::remove_const_t<T>;
            const Entity* es = chunk->GetEntities().data() + lo;
            switch (m_kinds[PlanIndex<Bare>])
            {
            case StorageKind::Table:
                if constexpr (IsChangeTrackedV<Bare>)
                    ExcludeNotNewer<UseAdded>(chunk->GetTicks(cm.idToColumn[TypeID<Bare>::Value()]) + lo, n, since, excluded, anyExcluded);
                break;
            case StorageKind::Sparse:
                if constexpr (IsChangeTrackedV<Bare>)
                {
                    const SparseSet* set = m_stores[PlanIndex<Bare>].sparse;
                    for (size_t i = 0; i < n; ++i)
                    {
                        const EntityTicks* t = set ? set->Ticks(es[i]) : nullptr;
                        const bool fails = !t || !IsNewer(UseAdded ? t->added : t->changed, since);
                        excluded[i >> 6] |= static_cast<uint64_t>(fails) << (i & 63);
                        anyExcluded |= fails;
                    }
                }
                break;
            case StorageKind::Universal:
            {
                const UniversalColumn* col = m_stores[PlanIndex<Bare>].universal;
                for (size_t i = 0; i < n; ++i)
                {
                    const Tick t = col ? (UseAdded ? col->template AddedTick<Par>(es[i]) : col->template ChangedTick<Par>(es[i])) : Tick{0};
                    const bool fails = !IsNewer(t, since);
                    excluded[i >> 6] |= static_cast<uint64_t>(fails) << (i & 63);
                    anyExcluded |= fails;
                }
                break;
            }
            }
        }
        template<bool UseAdded, bool Par, typename... Ts>
        void BuildChangeExcludedStorageRange([[maybe_unused]] ArchetypeChunk* chunk, [[maybe_unused]] const ArchetypeColumnMeta& cm,
                                             [[maybe_unused]] size_t lo, [[maybe_unused]] size_t n, [[maybe_unused]] Tick since,
                                             [[maybe_unused]] uint64_t* excluded, [[maybe_unused]] bool& anyExcluded, std::tuple<Ts...>*) const
        {
            (ExcludeNotNewerStorageRange<UseAdded, Par, Ts>(chunk, cm, lo, n, since, excluded, anyExcluded), ...);
        }

        // StorageChunkWalk over a range: the cursor yields indices local to [lo, hi), and the
        // walk adds `lo` back. f.changeExcluded holds this range's own change-exclude words,
        // indexed from 0. The cursor points into `f`, so the walk never moves once begun.
        struct StorageRangeWalk : StorageChunkWalk
        {
            size_t lo = 0;
        };

        // Out of line, before the first entity of the range: the chunk's match words (rebuilt
        // with the phase-1 code, then every word pointer offset by lo / 64 whole words, exact
        // because lo is a multiple of 64), the range's change-exclude words and the fetchers.
        // False when the range is empty.
        template<bool Par, size_t... ReqIs, size_t... OptIs>
        ASTRA_NOINLINE bool BeginStorageRange(Archetype* archetype, ArchetypeChunk* chunk, size_t lo, size_t hi,
                                              [[maybe_unused]] Tick now, [[maybe_unused]] Tick since, StorageRangeWalk& w,
                                              std::index_sequence<ReqIs...>, std::index_sequence<OptIs...>)
        {
            const size_t count = chunk->GetCount();
            if (hi > count)
                hi = count;
            if (lo >= hi)
                return false;
            ASTRA_ASSERT(lo % Detail::kParallelAlign == 0, "View: a range inside a chunk must start on a 64-slot boundary");
            const ArchetypeColumnMeta& cm = archetype->GetColumnMeta();

            ChunkFilter& f = w.f;
            const bool pass = BuildChunkFilter(archetype, chunk, count, f);
            ASTRA_ASSERT(pass,
                "View::ParallelForEach: a chunk chosen before the walk no longer passes the view's filter. A parallel body "
                "must not change enabled state or structure: record SetEnabled and structural changes into "
                "sub.Commands() or a CommandBuffer and apply them after the walk.");
            if (!pass) ASTRA_UNLIKELY
                return false;
            const size_t wordOffset = lo >> 6;
            for (size_t k = 0; k < f.nExclude; ++k)
                f.exclude[k] += wordOffset;
            for (size_t k = 0; k < f.nRequire; ++k)
                f.require[k] += wordOffset;

            const size_t n = hi - lo;
            if constexpr (HasChangeFilter)
            {
                f.changeExcluded.assign((n + 63) >> 6, 0ull);
                bool anyExcluded = false;
                BuildChangeExcludedStorageRange<false, Par>(chunk, cm, lo, n, since, f.changeExcluded.data(), anyExcluded, static_cast<ChangedTypes*>(nullptr));
                BuildChangeExcludedStorageRange<true , Par>(chunk, cm, lo, n, since, f.changeExcluded.data(), anyExcluded, static_cast<AddedTypes*>(nullptr));
                if (anyExcluded)
                {
                    ASTRA_ASSERT(f.nExclude < MaxWordSets, "View::ChunkFilter: exclude word-set capacity exceeded");
                    f.exclude[f.nExclude++] = f.changeExcluded.data();
                }
            }

            w.req = { MakeFetch<std::tuple_element_t<ReqIs, RequiredTypes>>(chunk, cm, m_stores)... };
            w.opt = { MakeFetch<std::tuple_element_t<OptIs, OptionalTypes>>(chunk, cm, m_stores)... };
            w.entities = chunk->GetEntities().data();
            w.runs = Detail::MatchingRunCursor(f.exclude, f.nExclude, f.require, f.nRequire, n);
            w.lo = lo;
            w.next = 0;
            w.end = 0;
            return true;
        }

        // Out of line, per entity: NextStorageEntity with the cursor's local runs shifted by lo.
        template<bool Par, size_t... ReqIs, size_t... OptIs>
        ASTRA_NOINLINE bool NextStorageRangeEntity(StorageRangeWalk& w, StorageEntitySlot& s, [[maybe_unused]] Tick now,
                                                   std::index_sequence<ReqIs...> reqSeq, std::index_sequence<OptIs...> optSeq)
        {
            for (;;)
            {
                if (w.next >= w.end)
                {
                    size_t begin = 0;
                    size_t end = 0;
                    if (!w.runs.Next(begin, end))
                        return false;
                    w.next = w.lo + begin;
                    w.end = w.lo + end;
                    continue;
                }
                const size_t i = w.next++;
                const Entity e = w.entities[i];
                if (!FetchAndStampEntity<true, Par>(e, i, w.req, w.opt, now, s.rp, s.op, reqSeq, optSeq))
                    continue;
                s.e = e;
                s.i = i;
                return true;
            }
        }

        // Range form of VisitChunkStorage (a Table-only view with a Universal member).
        template<bool Par, typename Func, size_t... ReqIs, size_t... OptIs>
        ASTRA_FORCEINLINE void VisitRangeStorage(Archetype* archetype, ArchetypeChunk* chunk, size_t lo, size_t hi, Func& func,
                                                 Tick now, Tick since,
                                                 std::index_sequence<ReqIs...> reqSeq, std::index_sequence<OptIs...> optSeq)
        {
            StorageRangeWalk w;
            if (!BeginStorageRange<Par>(archetype, chunk, lo, hi, now, since, w, reqSeq, optSeq))
                return;
            StorageEntitySlot s;
            while (NextStorageRangeEntity<Par>(w, s, now, reqSeq, optSeq))
            {
                std::tuple<typename YieldType<std::tuple_element_t<ReqIs, RequiredTypes>>::type...> y{
                    MakeStorageYield<ReqIs>(std::get<ReqIs>(w.req), std::get<ReqIs>(s.rp), s.e, s.i, now)... };
                func(s.e, std::get<ReqIs>(y)..., static_cast<std::tuple_element_t<OptIs, OptionalTypes>*>(std::get<OptIs>(s.op))...);
            }
        }

        // Range form of VisitChunkStorageInline (a view with a Sparse argument).
        template<bool Par, typename Func, size_t... ReqIs, size_t... OptIs>
        ASTRA_FORCEINLINE void VisitRangeStorageInline(Archetype* archetype, ArchetypeChunk* chunk, size_t lo, size_t hi, Func& func,
                                                       Tick now, Tick since,
                                                       std::index_sequence<ReqIs...> reqSeq, std::index_sequence<OptIs...> optSeq)
        {
            static_assert(HasSparseArg, "View: the inline storage range walk is for Sparse-argument views only (see VisitRangeStorage)");
            StorageRangeWalk w;
            if (!BeginStorageRange<Par>(archetype, chunk, lo, hi, now, since, w, reqSeq, optSeq))
                return;
            size_t begin = 0;
            size_t end = 0;
            while (w.runs.Next(begin, end))
            {
                for (size_t i = w.lo + begin; i < w.lo + end; ++i)
                    InvokeStorageEntity<true, Par>(w.entities[i], i, w.req, w.opt, func, now, reqSeq, optSeq);
            }
        }

        // ---- The one view shape a parallel walk runs serially ----
        // An untracked type U that this registry declares Universal, named in a Changed<U> or
        // Added<U> term and yielded non-const: the walk's own per-entity MarkWritten bumps U's
        // page version, and the change tier of every entity on that page reads it. Pages follow
        // entity ids, not chunks, so ranges on different workers share pages and the answer
        // would depend on timing. Only types that are both change-term types and non-const
        // yields are candidates; a view with none compiles the test to false.
        template<typename U, typename Tuple> struct AnyMutableYieldOf;
        template<typename U, typename... Ts> struct AnyMutableYieldOf<U, std::tuple<Ts...>>
            : std::bool_constant<((Detail::IsMutableYield<Ts> && std::is_same_v<std::remove_const_t<Ts>, U>) || ...)> {};

        template<typename T>
        ASTRA_NODISCARD bool IsSerialOnlyChangeTerm() const noexcept
        {
            using U = std::remove_const_t<T>;
            if constexpr (!IsChangeTrackedV<U> && (AnyMutableYieldOf<U, RequiredTypes>::value || AnyMutableYieldOf<U, OptionalTypes>::value))
                return m_kinds[PlanIndex<U>] == StorageKind::Universal;
            else
                return false;
        }

        ASTRA_NODISCARD bool RunsSeriallyOnly() const noexcept
        {
            bool serial = false;
            [&]<typename... Ts>(std::tuple<Ts...>*)
            {
                ((serial = serial || IsSerialOnlyChangeTerm<Ts>()), ...);
            }(static_cast<decltype(std::tuple_cat(std::declval<ChangedTypes>(), std::declval<AddedTypes>()))*>(nullptr));
            return serial;
        }

        // ---- Random access (spec s6.5): Get / Single / Contains ----

        // The record iff `e` is alive, matches at archetype level, and passes every
        // per-entity constraint. `st` receives the stores the caller then fetches through.
        ASTRA_NODISCARD const EntityRecord* VisibleRecordWith(Entity e, StoreArray& st) const
        {
            if (!m_archetypeManager) ASTRA_UNLIKELY
                return nullptr;
            const EntityRecord* rec = m_archetypeManager->GetEntityRecord(e);
            if (!rec || !rec->chunk)
                return nullptr;
            if (!MatchesArchetype(rec->archetype->GetMask()))
                return nullptr;
            ResolveStoresInto(st);
            return EntityPasses(rec, e, st, Tick{0}) ? rec : nullptr;   // Tick unused: change views refuse Get
        }

        // Get()'s Optional: a present tag yields its static instance (the pre-existing
        // Table contract via ArchetypeChunk::GetComponent); otherwise the ForEach rule.
        template<size_t K, typename F>
        std::remove_const_t<std::tuple_element_t<K, OptionalTypes>>* GetOptionalAt(F& f, const EntityRecord* rec, Entity e,
                                                                                   size_t i, const StoreArray& st) const
        {
            using Bare = std::remove_const_t<std::tuple_element_t<K, OptionalTypes>>;
            if constexpr (std::is_empty_v<Bare>)
            {
                if (!EntityHolds<Bare>(rec, e, st))
                    return nullptr;
                if constexpr (IsEnableableV<Bare>)
                {
                    if (!EntityEnabled<Bare>(rec, e, st))
                        return nullptr;
                }
                static Bare s_emptyInstance{};
                return &s_emptyInstance;
            }
            else
            {
                return f.OptionalAt(e, i);
            }
        }

        template<size_t K, typename F>
        AccessElement<std::tuple_element_t<K, RequiredTypes>> AccessFrom([[maybe_unused]] F& f,
                                                                         std::remove_const_t<std::tuple_element_t<K, RequiredTypes>>* p,
                                                                         [[maybe_unused]] Entity e, [[maybe_unused]] size_t i,
                                                                         [[maybe_unused]] Tick now) const
        {
            using R = std::tuple_element_t<K, RequiredTypes>;
            if constexpr (Detail::IsMutableYield<R> && IsChangeTrackedV<R>)
                return Mut<R>(p, TicksFor(f, e, i), now);   // marks on use, with the tick current at Get()
            else
                return p;
        }

        // Get() on the storage path: visibility per entity, the same write stamps a
        // ForEach visit applies (a non-const request is a write, spec s3.3), Mut<T> for
        // tracked elements.
        template<size_t... ReqIs, size_t... OptIs>
        Result<AccessTuple, QueryError> GetStorageImpl(Entity e, std::index_sequence<ReqIs...> reqSeq, std::index_sequence<OptIs...> optSeq) const
        {
            StoreArray st{};
            const EntityRecord* rec = VisibleRecordWith(e, st);
            if (!rec) ASTRA_UNLIKELY
                return Result<AccessTuple, QueryError>::Err(QueryError::NotMatched);
            ArchetypeChunk* chunk = rec->chunk;
            const ArchetypeColumnMeta& cm = rec->archetype->GetColumnMeta();
            const size_t i = rec->location.GetEntityIndex();
            const Tick now = m_archetypeManager->CurrentTick();

            StampVisit<false>(chunk, cm, now, reqSeq, optSeq);   // Task 25's shared stamp block
            std::tuple<Fetch<std::tuple_element_t<ReqIs, RequiredTypes>>...> req{
                MakeFetch<std::tuple_element_t<ReqIs, RequiredTypes>>(chunk, cm, st)... };
            std::tuple<Fetch<std::tuple_element_t<OptIs, OptionalTypes>>...> opt{
                MakeFetch<std::tuple_element_t<OptIs, OptionalTypes>>(chunk, cm, st)... };
            std::tuple<std::remove_const_t<std::tuple_element_t<ReqIs, RequiredTypes>>*...> rp{ std::get<ReqIs>(req).At(e, i)... };
            std::tuple<std::remove_const_t<std::tuple_element_t<OptIs, OptionalTypes>>*...> op{
                GetOptionalAt<OptIs>(std::get<OptIs>(opt), rec, e, i, st)... };
            (StampRequiredStore<std::tuple_element_t<ReqIs, RequiredTypes>, false>(std::get<ReqIs>(req), e, now), ...);
            (StampOptionalStore<std::tuple_element_t<OptIs, OptionalTypes>, false>(std::get<OptIs>(opt), std::get<OptIs>(op), e, i, now), ...);
            return Result<AccessTuple, QueryError>::Ok(AccessTuple{
                AccessFrom<ReqIs>(std::get<ReqIs>(req), std::get<ReqIs>(rp), e, i, now)...,
                static_cast<std::tuple_element_t<OptIs, OptionalTypes>*>(std::get<OptIs>(op))... });
        }

        // ---- Range-for hooks (spec s6.5) ----

        // Step one entity at a time when a non-empty yielded component lives in a store.
        ASTRA_NODISCARD bool IterPerEntity() const noexcept
        {
            bool per = false;
            [&]<typename... Ts>(std::tuple<Ts...>*)
            {
                ((per = per || (!std::is_empty_v<std::remove_const_t<Ts>> && m_kinds[PlanIndex<Ts>] != StorageKind::Table)), ...);
            }(static_cast<RequiredTypes*>(nullptr));
            return per;
        }

        static bool IterChunkMask(const void* self, Archetype* archetype, ArchetypeChunk* chunk, std::vector<uint64_t>& words)
        {
            const View* v = static_cast<const View*>(self);
            const size_t count = chunk->GetCount();
            if (count == 0)
                return false;
            ChunkFilter f;
            if (!v->BuildChunkFilter(archetype, chunk, count, f))
                return false;
            words.assign((count + 63) >> 6, 0ull);
            Detail::WriteMatchWords(f.exclude, f.nExclude, f.require, f.nRequire, count, words.data());
            return true;
        }

        template<size_t... ReqIs>
        bool IterResolveImpl(ArchetypeChunk* chunk, const ArchetypeColumnMeta& cm, size_t index, [[maybe_unused]] void** out,
                             std::index_sequence<ReqIs...>) const
        {
            // The iterator walks the count cached at chunk entry; an entity destroyed mid-walk
            // (even a bystander with no Sparse component, which trips no guard) shrinks the chunk.
            if (index >= chunk->GetCount())
                return false;
            const Entity e = chunk->GetEntities()[index];
            std::tuple<Fetch<std::tuple_element_t<ReqIs, RequiredTypes>>...> req{
                MakeFetch<std::tuple_element_t<ReqIs, RequiredTypes>>(chunk, cm, m_stores)... };
            bool ok = true;
            ((out[ReqIs] = std::get<ReqIs>(req).At(e, index), ok = ok && out[ReqIs] != nullptr), ...);
            if (ok)
            {
                // Range-for yields plain T& (tracked non-const yields are refused), so an
                // untracked Sparse/Universal write is stamped here, like ForEach's visit.
                const Tick now = m_archetypeManager->CurrentTick();
                ComponentStorage* storage = m_archetypeManager->GetComponentStorage();
                (StampRequiredStore<std::tuple_element_t<ReqIs, RequiredTypes>, false>(std::get<ReqIs>(req), e, now), ...);
                (StampSparseCoarse<std::tuple_element_t<ReqIs, RequiredTypes>, false, false>(chunk, storage, now), ...);
            }
            return ok;
        }

        static bool IterResolve(const void* self, Archetype* archetype, ArchetypeChunk* chunk, size_t index, void** out)
        {
            return static_cast<const View*>(self)->IterResolveImpl(chunk, archetype->GetColumnMeta(), index, out,
                std::make_index_sequence<std::tuple_size_v<RequiredTypes>>{});
        }

        // Size() over one archetype on the storage path: popcount of the match words.
        size_t SizeStorage(Archetype* archetype) const
        {
            size_t total = 0;
            for (auto& chunkPtr : archetype->GetChunks())
            {
                ArchetypeChunk* chunk = chunkPtr.get();
                const size_t count = chunk->GetCount();
                if (count == 0) ASTRA_UNLIKELY
                    continue;
                ChunkFilter f;
                if (!BuildChunkFilter(archetype, chunk, count, f))
                    continue;
                total += Detail::CountMatching(f.exclude, f.nExclude, f.require, f.nRequire, count);
            }
            return total;
        }

        // Exact visible-entity count for a required-filtered view: enabled-in-all
        // required enableable columns, per chunk. Called only when HasRequiredFilter.
        size_t SizeFiltered(Archetype* archetype)
        {
            if (UsesStoragePath())
                return SizeStorage(archetype);
            const ArchetypeColumnMeta& cm = archetype->GetColumnMeta();
            size_t total = 0;
            for (auto& chunkPtr : archetype->GetChunks())
            {
                ArchetypeChunk* chunk = chunkPtr.get();
                const size_t count = chunk->GetCount();
                if (count == 0) ASTRA_UNLIKELY
                    continue;

                constexpr size_t NReq = std::tuple_size_v<EnabledRequiredFilter>;
                const uint64_t* reqWords[NReq == 0 ? 1 : NReq];
                bool allZero = true;
                const bool anyFull = ResolveRequiredFilter(chunk, cm, count, reqWords, allZero, std::make_index_sequence<NReq>{});
                if (anyFull) continue;                    // 0 visible in this chunk
                if (allZero) { total += count; continue; }

                // Mixed: subtract popcount of the disabled union, tail-masked to count.
                const size_t numWords = (count + 63) >> 6;
                size_t disabled = 0;
                for (size_t w = 0; w < numWords; ++w)
                {
                    uint64_t dis = 0;
                    for (size_t s = 0; s < NReq; ++s)
                        dis |= reqWords[s][w];
                    const size_t validBits = count - (w << 6);
                    if (validBits < 64)
                        dis &= (uint64_t(1) << validBits) - 1;
                    disabled += static_cast<size_t>(std::popcount(dis));
                }
                total += count - disabled;
            }
            return total;
        }

        std::vector<Archetype*> m_archetypes;
        std::shared_ptr<ArchetypeManager> m_archetypeManager;
        std::shared_ptr<IWorkScheduler> m_scheduler;  // null = sequential inline fallback

        uint32_t m_lastRefreshCounter = 0;
        uint32_t m_lastGeneration = 0;
        uint32_t m_lastRemovalCounter = 0;

        // Storage plan (spec 2026-10-01 s6.1), built once by BuildStoragePlan().
        std::array<StorageKind, NPlanSlots> m_kinds{};
        ComponentMask m_matchRequired{};   // Table-kind required | With | Changed | Added
        ComponentMask m_matchExcluded{};   // Table-kind Not<>
        size_t m_matchCount = 0;           // m_matchRequired.Count(): CollectArchetypes' pre-filter
        bool m_anyUniversal = false;       // some named type is Universal in this registry
        StoreArray m_stores{};             // resolved per walk (ResolveStores)
        ViewIterHooks m_iterHooks{};       // handed to range-for iterators by begin()
    };

    // Compile-time read/write access sets of a View's type args, for the scheduler
    // (Stage 2). With<T>/Not<T>/Any/OneOf contribute nothing (match-only). Masks are
    // built at runtime from the type-lists, mirroring how SystemScheduler harvests
    // component masks today.
    template<typename V> struct ViewAccess;

    template<typename... Args>
    struct ViewAccess<View<Args...>>
    {
        using Reads  = typename Detail::AccessReads<Args...>::type;
        using Writes = typename Detail::AccessWrites<Args...>::type;

        static ComponentMask ReadMask()  { return MaskOf(static_cast<Reads*>(nullptr)); }
        static ComponentMask WriteMask() { return MaskOf(static_cast<Writes*>(nullptr)); }

    private:
        template<typename... Ts>
        static ComponentMask MaskOf(std::tuple<Ts...>*) { return MakeComponentMask<Ts...>(); }
    };
} // namespace Astra