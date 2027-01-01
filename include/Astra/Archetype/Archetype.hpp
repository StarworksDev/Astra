#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "../Component/Component.hpp"
#include "../Container/Bitmap.hpp"
#include "../Container/FlatMap.hpp"
#include "../Container/SmallVector.hpp"
#include "../Core/Base.hpp"
#include "../Core/Memory.hpp"
#include "../Core/Platform.hpp"
#include "../Core/Result.hpp"
#include "../Serialization/SerializationError.hpp"
#include "../Core/Simd.hpp"
#include "../Core/TypeID.hpp"
#include "../Entity/Entity.hpp"
#include "../Serialization/BinaryReader.hpp"
#include "../Serialization/BinaryWriter.hpp"
#include "../Serialization/StorageMigration.hpp"
#include "ArchetypeChunkPool.hpp"
#include "EntityLocation.hpp"

namespace Astra
{
    class ArchetypeManager;
    class Registry;

    template<Component... Components>
    ASTRA_NODISCARD ComponentMask MakeComponentMask() noexcept
    {
        ComponentMask mask{};
        ((mask.Set(TypeID<Components>::Value())), ...);
        return mask;
    }

    namespace Detail
    {
        template<typename... Ids>
        ASTRA_NODISCARD ASTRA_FORCEINLINE bool SetHotBits(ComponentMask::HotBits& hot, Ids... ids) noexcept
        {
            // The threshold is a power of two, so every id is below it exactly when their
            // OR is: one compare for the whole pack.
            static_assert(std::has_single_bit(static_cast<unsigned>(kHotComponentThreshold)),
                          "SetHotBits tests the pack with one OR: kHotComponentThreshold must be a power of two");
            if ((0u | ... | static_cast<unsigned>(ids)) >= kHotComponentThreshold) ASTRA_UNLIKELY
                return false;
            [[maybe_unused]] ComponentMask::Word* words = hot.Data();
            ((words[ids / ComponentMask::BITS_PER_WORD] |= ComponentMask::Word(1) << (ids % ComponentMask::BITS_PER_WORD)), ...);
            return true;
        }
    }

    // The pack's ids as a hot bitmap, the archetype map's probe key for a pack with no
    // cold id. `hot` must start empty. Returns false, leaving `hot` empty, when some id is
    // cold: only a full ComponentMask names that pack.
    template<Component... Components>
    ASTRA_NODISCARD ASTRA_FORCEINLINE bool MakeHotBits(ComponentMask::HotBits& hot) noexcept
    {
        return Detail::SetHotBits(hot, TypeID<Components>::Value()...);
    }

    namespace Detail
    {
        // Word `w` of `mask` as an archetype record older than kArchetypeCountRecordVersion
        // stores it: bit i of word w is component id 64 * w + i. The hot bitmap holds the
        // first ComponentMask::HOT_WORDS words and the spill the ones after; words past
        // both are 0.
        ASTRA_NODISCARD inline uint64_t LegacyMaskWord(const ComponentMask& mask, std::size_t w) noexcept
        {
            if (w < ComponentMask::HOT_WORDS)
                return mask.hot.Data()[w];
            const std::size_t s = w - ComponentMask::HOT_WORDS;
            return s < mask.spill.size() ? mask.spill[s] : 0;
        }

        // True when every id in `mask` fits in the kLegacyArchiveMaskWords words a legacy
        // archetype record holds.
        ASTRA_NODISCARD inline bool MaskFitsLegacyWords(const ComponentMask& mask) noexcept
        {
            const std::size_t words = ComponentMask::HOT_WORDS + mask.spill.size();
            for (std::size_t w = kLegacyArchiveMaskWords; w < words; ++w)
            {
                if (LegacyMaskWord(mask, w) != 0)
                    return false;
            }
            return true;
        }
    }

    class Archetype
    {
    public:
        explicit Archetype(ComponentMask mask) :
            m_mask(mask),
            m_componentCount(mask.Count()),
            m_entityCount(0),
            m_initialized(false)
        {}
        
        ~Archetype() = default;

    private:
        // Builds m_columnMeta from m_componentDescriptors: excludes NON-enableable tags (desc.size == 0) from
        // columns, sorts columns ascending by id (required by the merge-join used for
        // cross-archetype moves), maps id -> column index, and flags the archetype complex if
        // any column is not trivially copyable. Called once, from Initialize(), immediately
        // after m_componentDescriptors is set.
        void BuildColumnMeta()
        {
            m_columnMeta = ArchetypeColumnMeta::FromDescriptors(m_componentDescriptors);
        }

        // Exact (non-pow2) capacity for a chunk of chunkBytes, under the same
        // conservative alignment-overhead estimate Initialize() uses. Zero-size
        // archetypes (tag-only / the root archetype every registry carries) store
        // their entities in the chunk's side vector rather than in chunk memory:
        // give them chunkBytes/64 slots, which reproduces the legacy 256-at-16KB,
        // or fewer when the per-column regions of enableable tags (version stamps,
        // disabled words) need the room. 0 == not even one slot fits.
        ASTRA_NODISCARD size_t ComputeCapacityForBytes(size_t chunkBytes) const noexcept
        {
            if (m_perEntitySize == 0)
            {
                const size_t cap = chunkBytes >> 6;
                if (ComputeLayoutBytesForCapacity(cap) <= chunkBytes) ASTRA_LIKELY
                    return cap;
                // The layout never shrinks as slots are added: bisect for the most that fit.
                size_t fits = 0;
                size_t tooMany = cap;
                while (tooMany - fits > 1)
                {
                    const size_t mid = fits + (tooMany - fits) / 2;
                    (ComputeLayoutBytesForCapacity(mid) <= chunkBytes ? fits : tooMany) = mid;
                }
                return fits;
            }
            const size_t usable = chunkBytes > m_alignmentOverhead ? chunkBytes - m_alignmentOverhead : 0;
            size_t cap = usable / m_perEntitySize;

            // Enableable columns carve disabled-bit words INSIDE the chunk (Task 2),
            // and change-tracked columns carve per-entity tick columns (Task 6) --
            // neither of which the column-only estimate above accounts for.
            // Archetypes with NO enableable and NO tracked column skip this entirely
            // and keep the exact legacy value (verified: both counts == 0 => early
            // return of `cap`). Otherwise shrink `cap` until the precise carve layout
            // (columns + word regions + tick columns, mirrored by
            // ComputeLayoutBytesForCapacity) fits chunkBytes, using an
            // overshoot-proportional step so even tiny components converge in a
            // couple of iterations, then reclaim any slack the step overshot.
            if ((m_columnMeta.enableableColumnCount > 0 || m_columnMeta.trackedColumnCount > 0) && cap > 0)
            {
                size_t layout = ComputeLayoutBytesForCapacity(cap);
                while (cap > 0 && layout > chunkBytes)
                {
                    // Each unit of cap contributes >= m_perEntitySize column bytes PLUS
                    // sizeof(EntityTicks) (8) bytes per change-tracked column (the
                    // per-entity tick columns, see ComputeLayoutBytesForCapacity), so
                    // dividing the overshoot by that per-unit cost is still a safe
                    // UNDER-estimate of the units to drop (the disabled-word regions
                    // add more per unit, never less): the step can never over-shrink,
                    // and `dec >= 1` keeps the termination argument unchanged. Dividing
                    // by m_perEntitySize alone made the first step over-shrink a tracked
                    // archetype and left the grow-back loop below to climb the
                    // difference one capacity unit at a time (~thousands of layout
                    // calls per new chunk at the 512 KB ceiling for a small tracked
                    // component); with the tick bytes in the divisor it converges in
                    // <= 2 iterations (final review Important #6b).
                    size_t dec = (layout - chunkBytes) /
                                 (m_perEntitySize + sizeof(EntityTicks) * static_cast<size_t>(m_columnMeta.trackedColumnCount));
                    if (dec == 0) dec = 1;
                    cap -= std::min(cap, dec);
                    layout = ComputeLayoutBytesForCapacity(cap);
                }
                while (ComputeLayoutBytesForCapacity(cap + 1) <= chunkBytes)
                    ++cap;
            }
            return cap;
        }

        // Exact byte footprint of a chunk holding `cap` entities, byte-for-byte
        // mirroring ArchetypeChunk::InitializeColumns: cache-line-aligned column
        // blocks, the 8-byte-aligned version region, 8-byte-aligned disabled-word
        // regions for each enableable column, then 8-byte-aligned per-entity tick
        // columns for each change-tracked column. The single source of truth the
        // capacity math shrinks against so the chunk's own `offset <= m_chunkSize`
        // carve assert can never trip.
        ASTRA_NODISCARD size_t ComputeLayoutBytesForCapacity(size_t cap) const noexcept
        {
            size_t offset = 0;
            for (uint16_t c = 0; c < m_columnMeta.columnCount; ++c)
            {
                if (m_columnMeta.columns[c].stride == 0)
                    continue;   // bit-only column (enableable tag): no data, no alignment -- mirrors InitializeColumns
                offset = (offset + CACHE_LINE_SIZE - 1) & ~(CACHE_LINE_SIZE - 1);
                offset += static_cast<size_t>(m_columnMeta.columns[c].stride) * cap;
            }
            offset = (offset + 7) & ~size_t(7);                                  // version region
            offset += static_cast<size_t>(m_columnMeta.columnCount) * sizeof(Tick);
            const size_t words = (cap + 63) / 64;
            for (uint16_t e = 0; e < m_columnMeta.enableableColumnCount; ++e)
            {
                offset = (offset + 7) & ~size_t(7);
                offset += words * 8;
            }
            for (uint16_t t = 0; t < m_columnMeta.trackedColumnCount; ++t)   // per-entity tick columns
            {
                offset = (offset + 7) & ~size_t(7);
                offset += cap * sizeof(EntityTicks);
            }
            return offset;
        }

        // Byte size a chunk must be allocated at to be GUARANTEED to hold exactly
        // `cap` entities once ComputeCapacityForBytes re-derives its capacity, i.e.
        // the conservative column estimate (perEntitySize*cap + alignmentOverhead)
        // PLUS an upper bound on the enableable word regions and the change-tracked
        // tick columns. Callers that size a chunk from a known capacity (Deserialize)
        // MUST use this rather than the raw column formula, or the carves would shrink
        // the re-derived capacity below `cap` and overflow. Zero-size archetypes keep
        // the legacy entity-vector sizing, raised to the exact layout when their
        // per-column regions need more.
        ASTRA_NODISCARD size_t ChunkBytesToHold(size_t cap) const noexcept
        {
            if (m_perEntitySize == 0)
                return std::max({size_t(64), cap << 6, ComputeLayoutBytesForCapacity(cap)});
            size_t bytes = cap * m_perEntitySize + m_alignmentOverhead;
            const uint16_t ec = m_columnMeta.enableableColumnCount;
            if (ec > 0)
            {
                const size_t words = (cap + 63) / 64;
                bytes += static_cast<size_t>(ec) * (words * 8 + 8);   // +8/col: 8-byte-align slack upper bound
            }
            const uint16_t tc = m_columnMeta.trackedColumnCount;
            if (tc > 0)
            {
                bytes += static_cast<size_t>(tc) * (cap * sizeof(EntityTicks) + 8);   // +8/col: align slack, as above
            }
            return bytes;
        }

        // Chunk size of a zero-size archetype: the pool's fixed chunk size, or what one
        // entity needs when its per-column regions outgrow that (up to maxChunkBytes).
        ASTRA_NODISCARD size_t ZeroSizeChunkBytes() const noexcept
        {
            return std::max(m_chunkPool->GetChunkSize(),
                            std::min(ChunkBytesToHold(1), m_chunkPool->GetMaxChunkBytes()));
        }

        // Grow-as-populate (Phase 2 Unit C part 2): size each NEW chunk from the
        // archetype's current data footprint. Empty archetype -> minChunkBytes;
        // geometric ramp (~1.5x total per chunk at divisor 2) toward maxChunkBytes.
        // Zero-size archetypes do not ramp (entities live in the side vector): see
        // ZeroSizeChunkBytes.
        //
        // Fit-one-entity floor: the ramp target computed from the data footprint
        // (raw) is never allowed to fall below oneEntityBytes, one entity's own
        // footprint under the same conservative alignment estimate
        // ComputeCapacityForBytes subtracts. Without this floor, the FIRST chunk
        // of any archetype is always sized from raw == 0 (m_totalCapacity == 0),
        // which clamps straight to minChunkBytes (4KB) regardless of how big a
        // single entity actually is -- so any component whose footprint exceeded
        // ~4KB usable made Initialize's refusal path below trip, even though a
        // 512KB-capable pool could easily have fit that one entity. Flooring at
        // oneEntityBytes guarantees a chunk sized to fit >= 1 entity is always
        // attempted first; the min/max clamp still applies around it, so small
        // components keep their 4KB first chunk and big components get a first
        // chunk just big enough (up to maxChunkBytes).
        ASTRA_NODISCARD size_t NextChunkBytes() const noexcept
        {
            if (!m_chunkPool)
                return ArchetypeChunkPool::DEFAULT_CHUNK_SIZE;
            if (m_perEntitySize == 0)
                return ZeroSizeChunkBytes();
            const size_t dataBytes = m_totalCapacity * m_perEntitySize;
            const size_t raw = dataBytes / m_chunkPool->GetGrowDivisor();
            // One entity's footprint INCLUDING the per-column carves (enableable
            // disabled words, change-tracked per-entity tick columns): the same
            // conservative bound Deserialize sizes restored chunks with. With no
            // enableable and no tracked column this is exactly the legacy
            // `m_perEntitySize + m_alignmentOverhead`; with them, the legacy value
            // under-counted the carve, so a single large tracked component could
            // make ComputeCapacityForBytes(target) == 0 and Initialize refuse
            // (final review Important #6a).
            const size_t oneEntityBytes = ChunkBytesToHold(1);
            const size_t target = std::max(raw, oneEntityBytes);
            return std::clamp(target, m_chunkPool->GetMinChunkBytes(), m_chunkPool->GetMaxChunkBytes());
        }

        // THE single chunk-creation path: computes the chunk's exact capacity from
        // its byte size, allocates it, and keeps m_totalCapacity in step. Returns
        // nullptr (never throws) when no layout is possible or the pool is out.
        ArchetypeChunk* AppendChunk(size_t chunkBytes)
        {
            const size_t capacity = ComputeCapacityForBytes(chunkBytes);
            if (capacity == 0 || !m_chunkPool) ASTRA_UNLIKELY
            {
                return nullptr;
            }

            auto chunk = m_chunkPool->CreateChunk(capacity, chunkBytes, &m_columnMeta);
            if (!chunk) ASTRA_UNLIKELY
            {
                return nullptr;
            }

            m_totalCapacity += capacity;
            m_chunks.emplace_back(std::move(chunk));
            return m_chunks.back().get();
        }

        // Drops the trailing chunk, keeping m_totalCapacity in step. Every chunk
        // removal must go through here (or recompute the sum) or the running
        // total silently drifts above the real capacity.
        void PopBackChunk()
        {
            ASTRA_ASSERT(!m_chunks.empty(), "PopBackChunk on an empty chunk list");
            const size_t capacity = m_chunks.back()->GetCapacity();
            ASTRA_ASSERT(m_totalCapacity >= capacity, "m_totalCapacity underflow");
            m_totalCapacity -= capacity;
            m_chunks.pop_back();
        }

    public:
        void Initialize(const std::vector<ComponentDescriptor>& componentDescriptors)
        {
            if (m_initialized) ASTRA_UNLIKELY
                return;

            m_componentDescriptors = componentDescriptors;
            // m_columnMeta.descriptor pointers point into m_componentDescriptors above, which is
            // a std::vector set once here and never mutated afterward -- see the stability note
            // on m_columnMeta's declaration.
            BuildColumnMeta();

            size_t perEntitySize = 0;

            // Count non-empty components for alignment overhead estimation
            size_t nonEmptyComponents = 0;
            for (size_t i = 0; i < m_componentDescriptors.size(); ++i)
            {
                if (m_componentDescriptors[i].size == 0)
                {
                    continue;
                }
                perEntitySize += m_componentDescriptors[i].size;
                ++nonEmptyComponents;
            }

            // Estimate alignment overhead: each component array (except first) needs up to
            // (CACHE_LINE_SIZE - 1) bytes of padding for cache-line alignment.
            // Use conservative estimate of (numComponents - 1) * CACHE_LINE_SIZE for padding.
            size_t alignmentOverhead = nonEmptyComponents > 1
                ? (nonEmptyComponents - 1) * CACHE_LINE_SIZE
                : 0;

            // Change-detection version region (ArchetypeChunk::InitializeColumns):
            // 8-byte align slack + one Tick per COLUMN -- an enableable tag's bit-only
            // column included (columnCount equals nonEmptyComponents unless one is
            // present, so every other archetype's layout is byte-identical). Folded into
            // the overhead so ComputeCapacityForBytes' estimate stays a guaranteed fit.
            alignmentOverhead += 8 + static_cast<size_t>(m_columnMeta.columnCount) * sizeof(Tick);

            m_perEntitySize = perEntitySize;
            m_alignmentOverhead = alignmentOverhead;

            // Grow-as-populate: the archetype is empty (m_totalCapacity == 0), so
            // this always clamps to minChunkBytes for non-zero-size archetypes.
            const size_t chunkBytes = NextChunkBytes();

            // A single entity's footprint must fit in the usable chunk space. The old
            // code clamped the per-chunk count to 1 and proceeded even when
            // perEntitySize exceeded that space, so writing that one entity's
            // components later overflowed past the chunk's actual allocation into
            // neighboring memory. NextChunkBytes() floors its ramp target at one
            // entity's footprint (perEntitySize + alignmentOverhead), so the first
            // chunk it proposes is always big enough to hold one entity UNLESS that
            // footprint itself exceeds the pool's maxChunkBytes ceiling (the clamp's
            // upper bound wins over the floor). This check therefore no longer fires
            // merely because a component is bigger than some particular chunk size
            // in the ramp -- it fires only when there is no chunk size this pool
            // could ever produce, at any point in the ramp, that could hold even one
            // entity. Refuse to initialize instead of clamping-and-overflowing.
            // Leave m_initialized == false and create no chunk; GetOrCreateChunk()
            // and the batch-add paths check m_initialized and refuse to create a
            // chunk that could never legally hold even one entity, so callers
            // degrade gracefully (entity creation succeeds but the entity never
            // gets this component) instead of overflowing.
            if (perEntitySize > 0 && ComputeCapacityForBytes(chunkBytes) == 0) ASTRA_UNLIKELY
            {
                m_initialized = false;
                return;
            }

            m_initialized = true;

            if (!AppendChunk(chunkBytes)) ASTRA_UNLIKELY
            {
                m_initialized = false;
                return;
            }
        }

        EntityLocation AddEntity(Entity entity)
        {
            return AddEntityInternal(entity, [&](auto& chunk, Entity e)
            {
                return chunk->AddEntity(e, Now());
            });
        }
        
        template<typename... Components>
        EntityLocation AddEntityWith(Entity entity, Components&&... components)
        {
            return AddEntityInternal(entity, [&](auto& chunk, Entity e)
            {
                return chunk->AddEntityWithComponents(e, Now(), std::forward<Components>(components)...);
            });
        }
        
        std::vector<EntityLocation> AddEntities(std::span<const Entity> entities)
        {
            size_t count = entities.size();
            if (count == 0) ASTRA_UNLIKELY
                return {};

            std::vector<EntityLocation> locations;
            locations.reserve(count);

            // Calculate and allocate needed chunks upfront. Chunk capacities can
            // differ, so grow by asking each newly appended chunk what it added
            // rather than dividing by a uniform per-chunk count.
            size_t remainingCapacity = GetRemainingCapacity();
            if (count > remainingCapacity) ASTRA_UNLIKELY
            {
                if (!m_initialized) ASTRA_UNLIKELY
                {
                    // See GetOrCreateChunk(): this archetype never found a valid
                    // per-chunk layout and can never hold an entity.
                    return locations;
                }

                // Recompute NextChunkBytes() every iteration (not hoisted): each
                // appended chunk grows m_totalCapacity, so sizes must ramp within
                // this one batch, not just across separate AddEntities calls.
                while (remainingCapacity < count)
                {
                    ArchetypeChunk* chunk = AppendChunk(NextChunkBytes());
                    if (!chunk) ASTRA_UNLIKELY
                    {
                        return locations;
                    }
                    remainingCapacity += chunk->GetCapacity();
                }
            }

            size_t entityIndex = 0;
            size_t chunkIndex = m_firstNonFullChunkIndex;

            while (entityIndex < count && chunkIndex < m_chunks.size()) ASTRA_LIKELY
            {
                auto& chunk = m_chunks[chunkIndex];
                size_t available = chunk->GetCapacity() - chunk->GetCount();

                if (available > 0) ASTRA_LIKELY
                {
                    size_t toAdd = std::min(available, count - entityIndex);
                    size_t startIndex = chunk->GetCount();

                    chunk->BatchAddEntities(entities.subspan(entityIndex, toAdd), Now());

                    for (size_t i = 0; i < toAdd; ++i)
                    {
                        locations.push_back(EntityLocation::Create(chunkIndex, startIndex + i));
                    }

                    entityIndex += toAdd;

                    if (chunk->IsFull() && chunkIndex == m_firstNonFullChunkIndex) ASTRA_UNLIKELY
                    {
                        m_firstNonFullChunkIndex = chunkIndex + 1;
                    }
                }

                ++chunkIndex;
            }

            m_entityCount += entityIndex;
            return locations;
        }

        template<std::invocable<size_t> Generator>
        std::vector<EntityLocation> AddEntitiesWith(std::span<const Entity> entities, Generator&& generator)
        {
            size_t count = entities.size();
            if (count == 0) ASTRA_UNLIKELY
                return {};

            std::vector<EntityLocation> locations;
            locations.reserve(count);

            size_t remainingCapacity = GetRemainingCapacity();
            if (count > remainingCapacity) ASTRA_UNLIKELY
            {
                if (!m_initialized) ASTRA_UNLIKELY
                {
                    // See GetOrCreateChunk(): this archetype never found a valid
                    // per-chunk layout and can never hold an entity.
                    return locations;
                }

                // Recompute NextChunkBytes() every iteration -- see AddEntities.
                while (remainingCapacity < count)
                {
                    ArchetypeChunk* chunk = AppendChunk(NextChunkBytes());
                    if (!chunk) ASTRA_UNLIKELY
                    {
                        return locations;
                    }
                    remainingCapacity += chunk->GetCapacity();
                }
            }

            // Deduce the generator's component tuple ONCE (the generator is never
            // called here -- the contract is exactly one invocation per entity, in
            // index order, inside the run loop below).
            using TupleType = std::decay_t<std::invoke_result_t<Generator&, size_t>>;
            constexpr size_t tupleSize = std::tuple_size_v<TupleType>;

            const ArchetypeColumnMeta& cm = m_columnMeta;

            // Uncovered storage columns: those the generator tuple does NOT produce.
            // On this path the archetype was built from the tuple's exact component set,
            // so this is normally empty -- computed ONCE (not per entity) and kept as a
            // defensive guard so a column the tuple misses is still default-constructed
            // rather than left as raw (zeroed) bytes.
            SmallVector<uint16_t, 16> uncovered;
            [&]<std::size_t... Is>(std::index_sequence<Is...>)
            {
                for (uint16_t c = 0; c < cm.columnCount; ++c)
                {
                    const ComponentID id = cm.columns[c].id;
                    const bool covered = ((TypeID<std::decay_t<std::tuple_element_t<Is, TupleType>>>::Value() == id) || ...);
                    if (!covered) ASTRA_UNLIKELY
                        uncovered.push_back(c);
                }
            }(std::make_index_sequence<tupleSize>{});

            // Chunk-run loop: claim a contiguous run of slots in the current non-full
            // chunk, hoist that chunk's typed column bases ONCE for the run, then
            // move-construct each entity's components directly through those typed
            // pointers (no ColumnOf resolution, no per-element fn-ptr indirection).
            size_t produced = 0;
            while (produced < count)
            {
                auto [chunkIndex, wasCreated] = GetOrCreateChunk();
                if (chunkIndex == INVALID_CHUNK_INDEX) ASTRA_UNLIKELY
                {
                    break;
                }

                ArchetypeChunk* chunk = m_chunks[chunkIndex].get();
                const size_t startSlot = chunk->GetCount();
                const size_t capacity  = chunk->GetCapacity();
                const size_t runLen    = std::min(count - produced, capacity - startSlot);
                ASTRA_ASSERT(runLen > 0 && startSlot + runLen <= capacity,
                             "AddEntitiesWith: run exceeds chunk capacity");

                // One bulk entity-handle append + one count bump for the whole run.
                std::vector<Entity>& entityVec = chunk->GetEntities();
                entityVec.insert(entityVec.end(),
                                 entities.begin() + produced,
                                 entities.begin() + produced + runLen);
                chunk->SetCount(startSlot + runLen);
                chunk->StampAllColumns(Now());
                if (cm.trackedColumnCount) ASTRA_UNLIKELY
                {
                    const Tick now = Now();
                    for (size_t r = 0; r < runLen; ++r)
                        chunk->InitTicks(startSlot + r, now);
                }

                // Hoist the run's typed column bases ONCE. Empty (tag) components yield
                // a null base -- never dereferenced; their placement-new is elided below.
                auto bases = [&]<std::size_t... Is>(std::index_sequence<Is...>)
                {
                    return std::tuple{ chunk->template GetComponentArray<std::decay_t<std::tuple_element_t<Is, TupleType>>>()... };
                }(std::make_index_sequence<tupleSize>{});

                for (size_t r = 0; r < runLen; ++r)
                {
                    const size_t slot = startSlot + r;
                    ASTRA_ASSERT(slot < capacity, "AddEntitiesWith: slot out of chunk capacity");

                    auto componentTuple = generator(produced + r);   // exactly once, in order

                    [&]<std::size_t... Is>(std::index_sequence<Is...>)
                    {
                        // Move-construct each covered element straight into its slot
                        // through the hoisted typed base (ConstructComponentAt semantics
                        // without the id->column lookup).
                        (([&]
                        {
                            using ElemT = std::decay_t<std::tuple_element_t<Is, TupleType>>;
                            if constexpr (!std::is_empty_v<ElemT>)
                            {
                                ::new (static_cast<void*>(std::get<Is>(bases) + slot))
                                    ElemT(std::get<Is>(std::move(componentTuple)));
                            }
                        }()), ...);
                    }(std::make_index_sequence<tupleSize>{});

                    // Defensive: default-construct any column the tuple did not cover.
                    for (const uint16_t c : uncovered)
                    {
                        cm.columns[c].descriptor->DefaultConstruct(chunk->GetColumnPointer(c, slot));
                    }

                    locations.push_back(EntityLocation::Create(chunkIndex, slot));
                }

                produced += runLen;
                m_entityCount += runLen;

                // Chunk transition: advance the non-full cursor past a now-full chunk
                // (IsFull => chunkIndex + 1), matching AddEntities' convention.
                if (chunk->IsFull() && chunkIndex == m_firstNonFullChunkIndex) ASTRA_UNLIKELY
                {
                    m_firstNonFullChunkIndex = chunkIndex + 1;
                }
            }

            return locations;
        }

        std::optional<Entity> RemoveEntity(EntityLocation location)
        {
            size_t chunkIndex = location.GetChunkIndex();
            size_t entityIndex = location.GetEntityIndex();

            ASTRA_ASSERT(chunkIndex < m_chunks.size(), "Chunk index out of bounds");

            // Remove from chunk - chunk handles the swap-and-pop
            auto movedEntity = m_chunks[chunkIndex]->RemoveEntity(entityIndex);

            --m_entityCount;

            // Update first non-full chunk index if this chunk now has space
            if (chunkIndex < m_firstNonFullChunkIndex && !m_chunks[chunkIndex]->IsFull()) ASTRA_UNLIKELY
            {
                m_firstNonFullChunkIndex = chunkIndex;
            }

            if (chunkIndex == m_chunks.size() - 1 && chunkIndex > 0 && m_chunks[chunkIndex]->IsEmpty()) ASTRA_UNLIKELY
            {
                PopBackChunk();

                if (m_firstNonFullChunkIndex >= m_chunks.size()) ASTRA_UNLIKELY
                {
                    m_firstNonFullChunkIndex = m_chunks.size() > 0 ? m_chunks.size() - 1 : 0;
                }
            }

            return movedEntity;
        }

        std::vector<std::pair<Entity, EntityLocation>> RemoveEntities(std::span<const EntityLocation> locations, bool deferChunkCleanup = false)
        {
            if (locations.empty()) ASTRA_UNLIKELY
                return {};

            std::vector<std::pair<Entity, EntityLocation>> movedEntities;
            movedEntities.reserve(locations.size());

            std::vector<EntityLocation> sortedLocations(locations.begin(), locations.end());
            std::sort(sortedLocations.begin(), sortedLocations.end(), std::greater<EntityLocation>());

            size_t lowestModifiedChunk = std::numeric_limits<size_t>::max();

            for (EntityLocation location : sortedLocations)
            {
                size_t chunkIndex = location.GetChunkIndex();
                size_t entityIndex = location.GetEntityIndex();

                if (chunkIndex >= m_chunks.size()) ASTRA_UNLIKELY
                {
                    continue;
                }

                if (entityIndex >= m_chunks[chunkIndex]->GetCount()) ASTRA_UNLIKELY
                {
                    continue;  // Stale or duplicated location
                }

                auto movedEntity = m_chunks[chunkIndex]->RemoveEntity(entityIndex);
                if (movedEntity) ASTRA_LIKELY
                {
                    EntityLocation newEntityLocation = EntityLocation::Create(chunkIndex, entityIndex);
                    movedEntities.emplace_back(*movedEntity, newEntityLocation);
                }

                --m_entityCount;
                lowestModifiedChunk = std::min(lowestModifiedChunk, chunkIndex);
            }

            if (lowestModifiedChunk < m_firstNonFullChunkIndex && lowestModifiedChunk < m_chunks.size()) ASTRA_UNLIKELY
            {
                if (!m_chunks[lowestModifiedChunk]->IsFull()) ASTRA_LIKELY
                {
                    m_firstNonFullChunkIndex = lowestModifiedChunk;
                }
            }

            if (!deferChunkCleanup) ASTRA_LIKELY
            {
                while (!m_chunks.empty() && m_chunks.back()->IsEmpty() && m_chunks.size() > 1) ASTRA_UNLIKELY
                {
                    PopBackChunk();
                }
            }

            if (m_firstNonFullChunkIndex >= m_chunks.size()) ASTRA_UNLIKELY
            {
                m_firstNonFullChunkIndex = m_chunks.size() > 0 ? m_chunks.size() - 1 : 0;
            }

            return movedEntities;
        }

        ASTRA_NODISCARD Entity GetEntity(EntityLocation location) const 
        { 
            size_t chunkIndex = location.GetChunkIndex();
            size_t entityIndex = location.GetEntityIndex();
            ASTRA_ASSERT(chunkIndex < m_chunks.size(), "Chunk index out of bounds");
            return m_chunks[chunkIndex]->GetEntity(entityIndex);
        }

        void MoveEntityFrom(EntityLocation dstEntityLocation, Archetype& srcArchetype, EntityLocation srcEntityLocation)
        {
            size_t dstChunkIndex = dstEntityLocation.GetChunkIndex();
            size_t dstEntityIndex = dstEntityLocation.GetEntityIndex();
            size_t srcChunkIndex = srcEntityLocation.GetChunkIndex();
            size_t srcEntityIndex = srcEntityLocation.GetEntityIndex();

            ASTRA_ASSERT(dstChunkIndex < m_chunks.size(), "Destination chunk index out of bounds");
            ASTRA_ASSERT(srcChunkIndex < srcArchetype.m_chunks.size(), "Source chunk index out of bounds");

            auto& dstChunk = m_chunks[dstChunkIndex];
            auto& srcChunk = srcArchetype.m_chunks[srcChunkIndex];
            const ArchetypeColumnMeta& dm = m_columnMeta;
            const ArchetypeColumnMeta& sm = srcArchetype.m_columnMeta;

            // Sparse presence bits are NOT carried here: the caller (ArchetypeManager::
            // MoveEntity) carries them from the source record's chunk. Checking here would
            // resolve both chunks even when the destination has no columns at all (every
            // remove of an entity's last component), which the column walk never does.

            // Merge-join over the two archetypes' storage columns -- both sorted ascending by id
            // (BuildColumnMeta guarantees this). For each destination column: a matching source
            // column is moved (std::memcpy for a trivially-copyable component, MoveConstruct
            // otherwise); a destination-only column is default-constructed. Source-only columns
            // (present in src, absent from dst) are simply advanced past -- their slots are
            // destructed by the caller's source-entity removal, so this function only ever
            // CONSTRUCTS into the destination (never destructs the source).
            //
            // The per-column is_trivially_copyable check is the CORRECTNESS GATE, not a mere
            // optimization: memcpy of a move-only / non-trivially-relocatable component (e.g. one
            // owning a unique_ptr, or with lifetime-counting invariants) would skip its move ctor
            // and corrupt it. It must NOT be widened to a blanket memcpy.
            // Both column tables are read once: element stores in the loop may alias them.
            const ArchetypeColumnMeta::ColumnDesc* const dcols = dm.columns.data();
            const ArchetypeColumnMeta::ColumnDesc* const scols = sm.columns.data();
            uint16_t a = 0, b = 0;
            while (a < dm.columnCount)
            {
                const ComponentID dId = dcols[a].id;
                // dstEntityIndex is < the dst chunk's count here: AllocateEntitySlot (invoked by
                // MoveEntityInternal before this runs) already bumped the destination slot's
                // count, so the count-asserting GetColumnPointer is safe on the destination.
                void* dstPtr = dstChunk->GetColumnPointer(a, dstEntityIndex);

                // Advance src past any ids strictly less than dId (src-only columns: dropped).
                while (b < sm.columnCount && scols[b].id < dId) ++b;

                if (b < sm.columnCount && scols[b].id == dId) ASTRA_LIKELY   // matched: move src -> dst
                {
                    void* srcPtr = srcChunk->GetColumnPointer(b, srcEntityIndex);
                    const ComponentDescriptor& desc = *dcols[a].descriptor;
                    if (desc.is_trivially_copyable) std::memcpy(dstPtr, srcPtr, dcols[a].stride);
                    else                            desc.MoveConstruct(dstPtr, srcPtr);
                    // Disabled-bit carry (Task 2): shared enableable column keeps its
                    // state. dst slot is freshly allocated (born enabled); the src bit
                    // is cleared by the caller's source swap-remove. Both column a (dst)
                    // and b (src) share id dId => same enableable-ness.
                    if (desc.isEnableable) ASTRA_UNLIKELY
                        dstChunk->SetDisabled(a, dstEntityIndex, srcChunk->IsDisabled(b, srcEntityIndex));
                    // Tick carry (Task 6): a shared tracked column keeps the entity's own
                    // {added, changed}; AllocateEntitySlot's InitTicks(Now()) survives only
                    // on dst-only (newly added) tracked columns.
                    if (desc.isChangeTracked) ASTRA_UNLIKELY
                        dstChunk->CopyTicks(a, dstEntityIndex, *srcChunk, b, srcEntityIndex);
                    ++b;
                }
                else ASTRA_UNLIKELY                                              // dst-only: default-construct
                {
                    dcols[a].descriptor->DefaultConstruct(dstPtr);
                }
                ++a;
            }
        }

        template<Component T>
        ASTRA_NODISCARD T* GetComponent(EntityLocation location)
        {
            ComponentID id = TypeID<T>::Value();
            if (!m_mask.Test(id)) ASTRA_UNLIKELY
                return nullptr;

            size_t chunkIndex = location.GetChunkIndex();
            size_t entityIndex = location.GetEntityIndex();

            ASTRA_ASSERT(chunkIndex < m_chunks.size(), "Chunk index out of bounds");
            ASTRA_ASSERT(entityIndex < m_chunks[chunkIndex]->GetCount(), "Entity index out of bounds");

            return m_chunks[chunkIndex]->GetComponent<T>(entityIndex);
        }

        template<typename T>
        void SetComponent(EntityLocation location, T&& value)
        {
            static_assert(Component<std::decay_t<T>>, "T must be a Component");

            std::decay_t<T>* ptr = GetComponent<std::decay_t<T>>(location);
            ASTRA_ASSERT(ptr != nullptr, "Component pointer is null");
            *ptr = std::forward<T>(value);
        }

        template<Component T>
        void SetComponents(std::span<const EntityLocation> locations, const T& value)
        {
            if (locations.empty())
                return;

            // Make a local copy to avoid any span/reference issues
            std::vector<EntityLocation> locationsCopy(locations.begin(), locations.end());

            // Group by chunk for efficient processing
            FlatMap<size_t, std::vector<size_t>> chunkBatches;
            chunkBatches.Reserve(8);  // Pre-allocate to reduce rehashing

            for (const auto& location : locationsCopy)
            {
                size_t chunkIndex = location.GetChunkIndex();
                size_t entityIndex = location.GetEntityIndex();

                // Validate before inserting
                if (chunkIndex >= m_chunks.size()) ASTRA_UNLIKELY
                    continue;

                chunkBatches[chunkIndex].push_back(entityIndex);
            }

            // Batch construct component in each chunk
            for (auto& [chunkIndex, indices] : chunkBatches)
            {
                if (!ASTRA_ENSURE(chunkIndex < m_chunks.size(), "Chunk index out of bounds")) ASTRA_UNLIKELY
                    continue;  // Skip invalid chunk indices
                m_chunks[chunkIndex]->BatchConstructComponent<T>(indices, value);
            }
        }

        template<Component C>
        ASTRA_NODISCARD bool HasComponent() const { return m_mask.Test(TypeID<C>::Value()); }
        ASTRA_NODISCARD bool HasComponent(ComponentID id) const { return m_mask.Test(id); }

        template<Component... Components, std::invocable<Entity, Components&...> Func>
        ASTRA_FORCEINLINE void ForEach(Func&& func) { ForEachBody<false, Components...>(std::forward<Func>(func)); }

        // Same loop as ForEach, plus the coarse change-detection stamp: every
        // mutable-yield column (non-const, has storage) of every visited chunk is
        // stamped with Now() BEFORE the chunk is iterated (spec §3.3 row 1). A view
        // whose yields are all const instantiates the plain loop (empty column list).
        template<Component... Components, std::invocable<Entity, Components&...> Func>
        ASTRA_FORCEINLINE void ForEachStamped(Func&& func) { ForEachBody<true, Components...>(std::forward<Func>(func)); }

        template<Component... Components, std::invocable<Entity, Components&...> Func>
        ASTRA_FORCEINLINE void ForEachChunk(size_t chunkIndex, Func&& func) { ForEachChunkBody<false, Components...>(chunkIndex, std::forward<Func>(func)); }

        template<Component... Components, std::invocable<Entity, Components&...> Func>
        ASTRA_FORCEINLINE void ForEachChunkStamped(size_t chunkIndex, Func&& func) { ForEachChunkBody<true, Components...>(chunkIndex, std::forward<Func>(func)); }

        void EnsureCapacity(size_t additionalCount)
        {
            size_t required = m_entityCount + additionalCount;

            if (required > m_totalCapacity) ASTRA_UNLIKELY
            {
                // Vector-reserve estimate only: chunk capacities may differ under
                // grow-as-populate ramping, so this sizes off the NEXT chunk's
                // projected capacity and lets the actual growth paths append
                // however many are really needed.
                const size_t perChunk = std::max<size_t>(1, ComputeCapacityForBytes(NextChunkBytes()));
                const size_t neededChunks = (required - m_totalCapacity + perChunk - 1) / perChunk;
                m_chunks.reserve(m_chunks.size() + neededChunks);
            }
        }

        ASTRA_NODISCARD size_t GetRemainingCapacity() const
        {
            if (m_chunks.empty()) ASTRA_UNLIKELY
                return 0;

            size_t remaining = 0;
            for (size_t i = m_firstNonFullChunkIndex; i < m_chunks.size(); ++i)
            {
                remaining += m_chunks[i]->GetCapacity() - m_chunks[i]->GetCount();
            }
            return remaining;
        }

        ASTRA_NODISCARD float GetFragmentationLevel() const noexcept
        {
            if (m_chunks.empty() || m_entityCount == 0)
                return 0.0f;

            // Fill-based: 0 == perfectly packed, 1 == all wasted space. With
            // per-chunk capacities there is no single "optimal chunk count" to
            // compare against, and unused slots are what defragmentation actually
            // reclaims -- so measure them directly.
            if (m_totalCapacity == 0) ASTRA_UNLIKELY
                return 0.0f;

            return 1.0f - static_cast<float>(m_entityCount) / static_cast<float>(m_totalCapacity);
        }
        
        void Serialize(BinaryWriter& writer) const
        {
            // Records older than kArchetypeCountRecordVersion start with the component
            // mask, in the fixed word count those archives were written with. A mask with
            // an id past those words cannot be written there: refuse the save rather than
            // drop the id. Newer records carry no mask; the reader rebuilds it from the
            // descriptors.
            if (writer.GetVersion() < kArchetypeCountRecordVersion)
            {
                if (!Detail::MaskFitsLegacyWords(m_mask)) ASTRA_UNLIKELY
                {
                    writer.SetError(SerializationError::SizeMismatch);
                    return;
                }
                for (size_t w = 0; w < kLegacyArchiveMaskWords; ++w)
                {
                    writer(Detail::LegacyMaskWord(m_mask, w));
                }
            }
            writer(static_cast<uint64_t>(m_entityCount));

            // Field layout is unchanged, but its MEANING is now the maximum
            // per-chunk entity count rather than a uniform per-chunk capacity:
            // chunks no longer share a capacity, and the bound is all the reader
            // ever uses this field for (it validates each chunkEntityCount
            // against it, then sizes each chunk to an exact fit). Floored at 1 so
            // an all-empty archetype still round-trips through the reader's
            // `chunkEntityCount > entitiesPerChunk` guard.
            uint64_t maxChunkEntityCount = 1;
            for (const auto& chunk : m_chunks)
            {
                if (chunk) ASTRA_LIKELY
                    maxChunkEntityCount = std::max(maxChunkEntityCount, static_cast<uint64_t>(chunk->GetCount()));
            }
            writer(maxChunkEntityCount);

            writer.WriteCount32(m_chunks.size());

            // Write component descriptors
            writer.WriteCount32(m_componentDescriptors.size());
            for (const auto& desc : m_componentDescriptors)
            {
                writer(desc.hash);  // Write stable hash instead of runtime ID
                writer(static_cast<uint64_t>(desc.size));
                writer(static_cast<uint64_t>(desc.alignment));
                writer(desc.version);

                // IM-9 (format v4): record whether this component carries a per-chunk
                // disabled-bit section (written below iff desc.isEnableable). Recording
                // presence EXPLICITLY makes it a property of the ARCHIVE rather than of
                // the loading build -- so a component whose ASTRA_ENABLEABLE status
                // differs between the saving and loading builds no longer desyncs the
                // reader from the byte stream. Written unconditionally in the current
                // (v4) format; the reader consumes it iff the archive is v4+.
                writer(static_cast<uint8_t>(desc.isEnableable ? 1 : 0));
            }
            
            // Write each chunk's data
            for (const auto& chunk : m_chunks)
            {
                if (!chunk) continue;
                
                // Write chunk metadata
                size_t chunkEntityCount = chunk->GetCount();
                writer.WriteCount32(chunkEntityCount);
                
                // Write entities array
                const auto& entities = chunk->GetEntities();
                for (size_t i = 0; i < chunkEntityCount; ++i)
                {
                    writer(entities[i]);
                }
                
                // Write component arrays (SOA layout). One block per COLUMN: every data
                // component, and every enableable tag's bit-only column (zero data bytes +
                // its disabled section, spec 2026-10-01 s3.2). A non-enableable tag has no
                // column and writes nothing -- byte-identical to the earlier format.
                for (const auto& desc : m_componentDescriptors)
                {
                    if (m_columnMeta.ColumnOf(desc.id) < 0) continue;

                    // Format v7: every column payload is prefixed with a u64 byte
                    // length (the whole WriteCompressedBlock frame in LZ4 mode) so a
                    // reader can verify it, and later skip an unknown column. A writer
                    // stamped below v7 (a synthesized legacy archive) keeps the old body.
                    const bool framed = writer.GetVersion() >= 7;
                    if (writer.GetCompressionMode() == CompressionMode::LZ4)
                    {
                        // Per-column block (orthogonal to versioning): serialize the
                        // column (data + disabled section) into a sub-buffer with
                        // checksum off, then compress that buffer as ONE block into
                        // the main stream. WriteCompressedBlock stores raw when below
                        // threshold / incompressible, so tiny columns never inflate.
                        // The sub-writer's memory ctor defaults to None mode, so the
                        // inner SerializeColumn writes plain (uncompressed) bytes;
                        // compression happens exactly once, here in the outer stream.
                        std::vector<std::byte> colBuf;
                        {
                            BinaryWriter sub(colBuf, 256);
                            sub.SetChecksumEnabled(false);
                            SerializeColumn(sub, chunk.get(), desc, chunkEntityCount);
                            sub.Flush();
                            if (sub.HasError()) writer.SetError(sub.GetError());
                        }
                        if (framed)
                            writer.WriteLengthPrefixedCompressedBlock(colBuf.data(), colBuf.size());
                        else
                            writer.WriteCompressedBlock(colBuf.data(), colBuf.size());
                    }
                    else
                    {
                        if (framed)
                        {
                            // v7 None mode mirrors the LZ4 shape without compression: serialize
                            // ONCE into a checksum-off sub-buffer (padding is relative to the
                            // payload, as under LZ4), write u64 n, then the n bytes as ONE call.
                            // The reader mirrors it with one n-byte read, so the chunk-sensitive
                            // checksum agrees and a later skip is a single n-byte read.
                            std::vector<std::byte> colBuf;
                            {
                                BinaryWriter sub(colBuf, 256);
                                sub.SetChecksumEnabled(false);
                                SerializeColumn(sub, chunk.get(), desc, chunkEntityCount);
                                sub.Flush();
                                if (sub.HasError()) writer.SetError(sub.GetError());
                            }
                            writer(static_cast<uint64_t>(colBuf.size()));
                            writer.WriteBytes(colBuf.data(), colBuf.size());
                        }
                        else
                        {
                            // v<=6 None mode: byte-identical to the pre-compression format --
                            // SerializeColumn writes straight into the main stream.
                            SerializeColumn(writer, chunk.get(), desc, chunkEntityCount);
                        }
                    }
                }
            }
        }
        
        static Result<std::unique_ptr<Archetype>, SerializationError> Deserialize(BinaryReader& reader, const std::vector<ComponentDescriptor>& registryDescriptors, ArchetypeChunkPool* componentPool = nullptr, const Tick* tickSource = nullptr, const StorageLoadHooks* hooks = nullptr)
        {
            using ResultType = Result<std::unique_ptr<Archetype>, SerializationError>;

            // Records older than kArchetypeCountRecordVersion start with the saving run's
            // mask words. Only their popcount is used (checked against the descriptor count
            // below); newer records have no mask field.
            const bool legacyRecord = reader.GetVersion() < kArchetypeCountRecordVersion;
            size_t legacyMaskCount = 0;
            if (legacyRecord)
            {
                for (size_t w = 0; w < kLegacyArchiveMaskWords; ++w)
                {
                    uint64_t word = 0;
                    reader(word);
                    legacyMaskCount += static_cast<size_t>(std::popcount(word));
                }

                if (reader.HasError())
                {
                    return ResultType::Err(reader.GetError());
                }
            }

            uint64_t entityCount;
            uint64_t entitiesPerChunk;
            uint32_t chunkCount;
            reader(entityCount);
            reader(entitiesPerChunk);
            reader(chunkCount);

            if (reader.HasError())
            {
                return ResultType::Err(reader.GetError());
            }

            // Bound chunkCount against the remaining buffer via the reader's
            // width-agnostic count-bound helper (chunkCount is a uint32_t on disk;
            // Archetype::Serialize writes it via writer.WriteCount32(...), which refuses a count above UINT32_MAX).
            // Each chunk's only guaranteed fixed prefix is its 4-byte chunkEntityCount
            // field; everything after it is variable-length.
            if (reader.CountExceedsRemaining(chunkCount, sizeof(uint32_t)))
            {
                return ResultType::Err(SerializationError::CorruptedData);
            }

            // Read component descriptors
            uint32_t descriptorCount;
            reader(descriptorCount);

            if (reader.HasError())
            {
                return ResultType::Err(reader.GetError());
            }

            // Same bound, sized to a descriptor entry's fixed on-disk fields:
            // hash(8) + size(8) + alignment(8) + version(4) = 28 bytes, plus a 1-byte
            // has-disabled-section flag (IM-9) present only from format v4 onward,
            // written unconditionally by Archetype::Serialize for every descriptor.
            const uint64_t kMinBytesPerDescriptor = sizeof(uint64_t) * 3 + sizeof(uint32_t)
                + (reader.GetVersion() >= 4 ? sizeof(uint8_t) : 0);
            if (reader.CountExceedsRemaining(descriptorCount, kMinBytesPerDescriptor))
            {
                return ResultType::Err(SerializationError::CorruptedData);
            }

            std::vector<ComponentDescriptor> descriptors;
            descriptors.reserve(descriptorCount);

            // Every ARCHIVED descriptor, in disk order (the column order chunks were
            // written in). `descriptors` above keeps only the ones this registry stores
            // in tables; a diverted one (s8.3: Table in the archive, Sparse/Universal
            // here) is read straight into ComponentStorage. hasDisabledSection is the
            // IM-9 disk flag; diskSize > 0 || hasDisabledSection says whether the
            // archive wrote a column for it at all (tags without bits never did). Both
            // drive stream CONSUMPTION, so it depends on the archive, not the local build.
            struct ArchivedColumn
            {
                ComponentDescriptor desc;
                uint64_t diskSize;
                bool hasDisabledSection;
                bool diverted;
            };
            std::vector<ArchivedColumn> archived;
            archived.reserve(descriptorCount);
            ComponentMask archivedIds;   // ids resolved so far, to refuse a repeated descriptor

            for (uint32_t i = 0; i < descriptorCount; ++i)
            {
                uint64_t hash;
                uint64_t size, alignment;
                uint32_t version;
                reader(hash)(size)(alignment)(version);

                // IM-9: format v4+ records a per-descriptor has-disabled-section flag
                // right after version. Pre-v4 archives have no such byte and never wrote
                // a disabled section, so it defaults to 0 (absent) for them.
                uint8_t hasDisabledSection = 0;
                if (reader.GetVersion() >= 4)
                {
                    reader(hasDisabledSection);
                }

                if (reader.HasError())
                {
                    return ResultType::Err(reader.GetError());
                }

                // Find matching descriptor from registry by hash
                auto it = std::find_if(registryDescriptors.begin(), registryDescriptors.end(), [hash](const auto& desc) { return desc.hash == hash; });

                if (it != registryDescriptors.end())
                {
                    // A component named twice would build two columns for one id.
                    // Hashes resolve to distinct ids, so a repeated id is a repeated
                    // descriptor: corrupt input.
                    if (archivedIds.Test(it->id))
                    {
                        return ResultType::Err(SerializationError::CorruptedData);
                    }
                    archivedIds.Set(it->id);

                    const bool diverted = hooks && hooks->IsDiverted(it->id);
                    archived.push_back(ArchivedColumn{*it, size, hasDisabledSection != 0, diverted});
                    if (!diverted)
                        descriptors.push_back(*it);
                }
                else
                {
                    // Component not registered - cannot deserialize
                    // The component with this hash needs to be registered before deserialization
                    return ResultType::Err(SerializationError::UnknownComponent);
                }
            }

            // The mask is always rebuilt from the descriptors, which are keyed on the
            // stable TypeID::Hash() and were just resolved to THIS run's descriptors (each
            // carrying this run's desc.id, tags included). ComponentIDs are assigned per
            // run, so the mask words an older record carries hold the SAVING run's bit
            // positions and are never used as the mask.
            ComponentMask localMask;
            for (const auto& d : descriptors)
            {
                localMask.Set(d.id);
            }

            // Older records only: their mask's popcount is run-independent (it counts the
            // archetype's components, not which ids), so it must equal the descriptor
            // count. A mismatch means the two halves of the record disagree -> corrupt
            // input. The disk mask counts every ARCHIVED component; the rebuilt localMask
            // counts only the ones this registry stores in tables.
            if (legacyRecord && legacyMaskCount != archived.size())
            {
                return ResultType::Err(SerializationError::CorruptedData);
            }

            // Validate that the saved per-chunk layout fits the pool we will
            // allocate from — a save produced with a larger chunk than this pool
            // can ever produce must fail cleanly instead of overflowing chunk
            // memory. Bound against the pool's grow-as-populate CEILING
            // (maxChunkBytes), not its legacy fixed chunkSize: chunks are written
            // at whatever size the archetype had ramped to at save time (up to
            // maxChunkBytes), so a save with large ramped chunks must still load;
            // old 16KB-era saves still pass, since 16KB < the 512KB default cap.
            {
                size_t perEntitySize = 0;
                size_t nonEmptyComponents = 0;
                for (const auto& d : descriptors)
                {
                    if (d.size == 0) continue;
                    perEntitySize += d.size;
                    ++nonEmptyComponents;
                }
                size_t alignmentOverhead = nonEmptyComponents > 1
                    ? (nonEmptyComponents - 1) * CACHE_LINE_SIZE
                    : 0;
                size_t poolChunkSize = componentPool ? componentPool->GetMaxChunkBytes()
                                                     : ArchetypeChunkPool::DEFAULT_MAX_CHUNK_BYTES;
                if (static_cast<size_t>(entitiesPerChunk) * perEntitySize + alignmentOverhead > poolChunkSize)
                {
                    return ResultType::Err(SerializationError::SizeMismatch);
                }

                // The guard above is vacuous for a zero-component (or all-empty-
                // component) archetype: perEntitySize == 0 makes the product 0
                // regardless of entitiesPerChunk, so it never rejects anything.
                // Every registry always carries such a root archetype, so this is
                // not an edge case. Chunk::Chunk unconditionally does
                // m_entities.reserve(entitiesPerChunk) for the entity-handle array,
                // independent of component count, so bound entitiesPerChunk against
                // that array's own footprint fitting in the chunk regardless of
                // perEntitySize -- otherwise a corrupted entitiesPerChunk drives an
                // unbounded reserve() that throws std::bad_alloc uncaught out of
                // Registry::Load.
                if (static_cast<uint64_t>(entitiesPerChunk) > static_cast<uint64_t>(poolChunkSize) / std::max<size_t>(1, sizeof(Entity)))
                {
                    return ResultType::Err(SerializationError::SizeMismatch);
                }
            }

            // Create new archetype from the run-local mask rebuilt above (CR-4), not
            // the untrusted raw disk mask.
            auto archetype = std::make_unique<Archetype>(localMask);
            archetype->m_chunkPool = componentPool;
            archetype->SetTickSource(tickSource);
            archetype->Initialize(descriptors);

            if (!archetype->IsInitialized())
            {
                return ResultType::Err(SerializationError::CorruptedData);
            }
            
            // Clear the pre-allocated chunk. m_totalCapacity is the running sum
            // over m_chunks, so it has to be reset alongside it.
            archetype->m_chunks.clear();
            archetype->m_totalCapacity = 0;
            archetype->m_entityCount = 0;

            // Untrusted-load (2026-09-11 grading finding S1): m_entityCount is
            // derived from what the chunks actually hold, never taken from the
            // header. The header's entityCount is a cross-check only -- a
            // disagreement means a crafted or corrupted archive, and it is
            // refused here rather than caught by the trailing checksum, because
            // Defragment/CompactChunks size their work from this field.
            uint64_t chunkEntitySum = 0;

            // Read each chunk's data
            for (uint32_t chunkIndex = 0; chunkIndex < chunkCount; ++chunkIndex)
            {
                uint32_t chunkEntityCount;
                reader(chunkEntityCount);

                if (reader.HasError())
                {
                    return ResultType::Err(reader.GetError());
                }

                // A chunk cannot legally hold more entities than the pool chunk it
                // will be allocated from (entitiesPerChunk, already validated above
                // to fit the pool's chunk size). Without this guard, a corrupted or
                // crafted chunkEntityCount drives the entity-add loop and the
                // component-array reads below into writing past the end of the
                // chunk's fixed-size heap arena -- and AddEntity's own capacity
                // check is an ASTRA_ASSERT, which compiles out in Release/Dist,
                // leaving the overflow live in shipping builds.
                if (chunkEntityCount > entitiesPerChunk)
                {
                    return ResultType::Err(SerializationError::CorruptedData);
                }

                // Create the chunk at an EXACT fit for the entities it actually
                // carries, through the archetype so m_totalCapacity stays correct
                // (m_chunks was cleared above). This is location-safe: entity slots
                // stay [0, count) within each chunk, so every serialized
                // EntityRecord (chunkIndex, entityIndex) still resolves identically.
                // The reconstructed archetype's Initialize() above already built its
                // m_columnMeta (via BuildColumnMeta) from `descriptors`, and its
                // m_componentDescriptors (which the meta's descriptor pointers
                // reference) is set once and never reassigned, so that pointer is
                // stable for the life of every chunk created here.
                const size_t capacity = std::max<size_t>(1, chunkEntityCount);
                // The size guard above bounds a chunk through its data bytes. A tag-only
                // chunk has none, only per-column regions, which grow with the count and
                // the number of columns. No pool saves a chunk above MAX_CHUNK_SIZE, so a
                // record that needs more is refused before anything is allocated for it.
                if (archetype->m_perEntitySize == 0 &&
                    archetype->ComputeLayoutBytesForCapacity(capacity) > ArchetypeChunkPool::MAX_CHUNK_SIZE)
                {
                    return ResultType::Err(SerializationError::SizeMismatch);
                }
                // ChunkBytesToHold (not the raw column formula) so that when an
                // enableable archetype's chunk re-derives its capacity via
                // ComputeCapacityForBytes, the carved disabled-word regions do not
                // shrink it below `capacity` and overflow. Reduces to the legacy
                // formula exactly when there are no enableable columns.
                const size_t chunkBytes = archetype->ChunkBytesToHold(capacity);

                ArchetypeChunk* chunk = archetype->AppendChunk(chunkBytes);
                if (!chunk)
                {
                    // Out of memory (or no valid layout) - cannot continue
                    return ResultType::Err(SerializationError::OutOfMemory);
                }

                // Read entities array
                for (uint32_t i = 0; i < chunkEntityCount; ++i)
                {
                    Entity entity;
                    reader(entity);
                    chunk->AddEntity(entity, archetype->Now());
                }

                if (reader.HasError())
                {
                    return ResultType::Err(reader.GetError());
                }

                // Read component arrays (SOA layout), one archived column at a time, in
                // disk order. Each carries its own disk has-disabled-section flag (IM-9).
                for (const ArchivedColumn& column : archived)
                {
                    const ComponentDescriptor& desc = column.desc;

                    if (column.diverted)
                    {
                        // s8.3: Table in the archive, Sparse/Universal here. Consume the
                        // column exactly as DeserializeColumn would, but into the store.
                        // A column block exists iff the archive wrote one; a tag the
                        // archive wrote nothing for reads zero bytes in DivertColumn.
                        const bool diskHasColumn = column.diskSize > 0 || column.hasDisabledSection;
                        bool ok = false;
                        if (diskHasColumn && reader.GetVersion() >= 7)
                        {
                            // Format v7: u64 n + n bytes; ReadFramedPayload verifies the length
                            // and that the decode consumed the whole payload.
                            ok = reader.ReadFramedPayload([&](BinaryReader& sub)
                            {
                                return DivertColumn(sub, chunk, desc, chunkEntityCount,
                                                    column.diskSize > 0, column.hasDisabledSection, *hooks);
                            });
                        }
                        else if (diskHasColumn && reader.GetVersion() >= 5 && reader.GetCompressionMode() == CompressionMode::LZ4)
                        {
                            auto blk = reader.ReadCompressedBlock();
                            if (blk.IsErr())
                                return ResultType::Err(SerializationError::CorruptedData);
                            const auto& bytes = *blk.GetValue();   // std::vector<uint8_t>
                            BinaryReader sub(std::span<const std::byte>(
                                reinterpret_cast<const std::byte*>(bytes.data()), bytes.size()));
                            sub.SetChecksumEnabled(false);
                            ok = DivertColumn(sub, chunk, desc, chunkEntityCount,
                                              column.diskSize > 0, column.hasDisabledSection, *hooks);
                        }
                        else
                        {
                            ok = DivertColumn(reader, chunk, desc, chunkEntityCount,
                                              column.diskSize > 0, column.hasDisabledSection, *hooks);
                        }
                        if (!ok)
                            return ResultType::Err(reader.HasError() ? reader.GetError() : SerializationError::CorruptedData);
                        continue;
                    }

                    // A block follows iff the WRITER had a column: every data component, and a
                    // tag only when the writer stored it as an enableable bit-only column --
                    // which the archive records as the has-disabled-section flag (IM-9). Keyed
                    // on the ARCHIVE, never on this build's column, so a tag whose
                    // enableability differs between builds keeps the stream in sync.
                    const bool archiveHasColumn = column.diskSize > 0 || column.hasDisabledSection;
                    if (!archiveHasColumn) continue;
                    // IM-9: the archive holds values this build's (empty) type cannot hold.
                    if (column.diskSize > 0 && desc.size == 0)
                        return ResultType::Err(SerializationError::CorruptedData);

                    // Mirror of the write path (Serialize above): LZ4 archives wrap
                    // each column in a compressed block, so read+decompress it into a
                    // memory sub-reader (checksum off, matching the writer) and let
                    // DeserializeColumn consume the plain bytes. None archives feed
                    // the main reader directly -- byte-identical to the old format.
                    ResultType colResult = ResultType::Ok(nullptr);
                    // Compressed columns exist only in v5+ archives. A v<=4 file predates
                    // per-column compression, so its columns are always plain -- even when
                    // its header carries a CompressionMode::LZ4 flag (the flag was written
                    // but never acted on before v5, so last-build v4 "LZ4" files hold plain
                    // columns). Gate on version AND mode so those legacy files read as raw
                    // (spec 4), never misparsed through ReadCompressedBlock.
                    if (reader.GetVersion() >= 7)
                    {
                        // Format v7: u64 n + n bytes (the whole compressed frame under LZ4);
                        // ReadFramedPayload verifies the length and full consumption.
                        const bool okFramed = reader.ReadFramedPayload([&](BinaryReader& sub)
                        {
                            colResult = DeserializeColumn(sub, chunk, archetype.get(), desc,
                                                          static_cast<size_t>(chunkEntityCount),
                                                          column.diskSize > 0, column.hasDisabledSection);
                            return colResult.IsOk();
                        });
                        if (!okFramed)
                        {
                            if (colResult.IsErr())
                                return colResult;
                            return ResultType::Err(reader.HasError() ? reader.GetError() : SerializationError::CorruptedData);
                        }
                    }
                    else if (reader.GetVersion() >= 5 && reader.GetCompressionMode() == CompressionMode::LZ4)
                    {
                        auto blk = reader.ReadCompressedBlock();
                        if (blk.IsErr())
                            return ResultType::Err(SerializationError::CorruptedData);
                        const auto& bytes = *blk.GetValue();   // std::vector<uint8_t>
                        BinaryReader sub(std::span<const std::byte>(
                            reinterpret_cast<const std::byte*>(bytes.data()), bytes.size()));
                        sub.SetChecksumEnabled(false);
                        colResult = DeserializeColumn(sub, chunk, archetype.get(), desc,
                                                      static_cast<size_t>(chunkEntityCount),
                                                      column.diskSize > 0, column.hasDisabledSection);
                    }
                    else
                    {
                        colResult = DeserializeColumn(reader, chunk, archetype.get(), desc,
                                                      static_cast<size_t>(chunkEntityCount),
                                                      column.diskSize > 0, column.hasDisabledSection);
                    }
                    if (colResult.IsErr())
                        return colResult;
                }

                // AppendChunk already installed the chunk in archetype->m_chunks.
                chunkEntitySum += chunkEntityCount;
            }

            if (chunkEntitySum != entityCount) ASTRA_UNLIKELY
            {
                return ResultType::Err(SerializationError::CorruptedData);
            }
            archetype->m_entityCount = static_cast<size_t>(chunkEntitySum);

            return ResultType::Ok(std::move(archetype));
        }
        
        // Rebuild-style compaction (Phase 2 Unit D): repack every live entity
        // into fresh chunks sized for the CURRENT live count (the study formula
        // applied directly -- N is known here), free all old chunks (TLSF
        // coalesces them), and report EVERY entity's new location so the caller
        // rewrites all records. Column moves memcpy whole runs for trivially
        // copyable columns and MoveConstruct+Destruct element-wise otherwise.
        //
        // Replaces the old ShouldCoalesce/CoalesceChunks pair, which erased empty
        // middle chunks from m_chunks -- shifting every later chunk's index -- but
        // reported new locations only for the entities it moved, leaving entities
        // in the shifted chunks with stale chunkIndex records (a since-confirmed
        // out-of-bounds/aliasing defect). Reporting every entity's location makes
        // that whole class of bug impossible.
        std::pair<size_t, std::vector<std::pair<Entity, EntityLocation>>> CompactChunks()
        {
            std::vector<std::pair<Entity, EntityLocation>> newLocations;
            if (m_chunks.size() <= 1 || m_entityCount == 0)
                return {0, std::move(newLocations)};

            const size_t oldChunkCount = m_chunks.size();
            // Fit-one-entity floor (mirrors NextChunkBytes): without it, a fragmented
            // low-live-count archetype whose per-entity footprint exceeds the raw
            // liveBytes/divisor value would compute a targetBytes too small to hold
            // even one entity, so ComputeCapacityForBytes(targetBytes) == 0 below and
            // compaction aborts every time it is tried -- a silent permanent no-op for
            // that archetype. Flooring the pre-clamp value at oneEntityBytes (then
            // clamping min/max, same order NextChunkBytes uses -- clamping oneEntityBytes
            // directly could otherwise present std::clamp with lo > hi when
            // oneEntityBytes exceeds maxChunkBytes) guarantees a chunk sized to fit
            // >= 1 entity is always attempted; components bigger than the pool's cap
            // still legitimately hit capacity == 0 below and abort.
            const size_t targetBytes = [this]
            {
                if (!m_chunkPool || m_perEntitySize == 0)
                    return m_chunkPool ? ZeroSizeChunkBytes() : ArchetypeChunkPool::DEFAULT_CHUNK_SIZE;
                const size_t liveBytes = m_entityCount * m_perEntitySize;
                const size_t raw = liveBytes / m_chunkPool->GetGrowDivisor();
                // Carve-inclusive one-entity floor, same as NextChunkBytes (reduces
                // to the legacy value when no column is enableable or tracked).
                const size_t oneEntityBytes = ChunkBytesToHold(1);
                const size_t target = std::max(raw, oneEntityBytes);
                return std::clamp(target, m_chunkPool->GetMinChunkBytes(), m_chunkPool->GetMaxChunkBytes());
            }();

            // Build the new chunk list on the side; on ANY allocation failure,
            // abort untouched (compaction is an optimization, not an obligation).
            std::vector<std::unique_ptr<ArchetypeChunk, ArchetypeChunkPool::ChunkDeleter>> newChunks;
            const size_t capacity = ComputeCapacityForBytes(targetBytes);
            if (capacity == 0) ASTRA_UNLIKELY
                return {0, std::move(newLocations)};
            const size_t chunkCountNeeded = (m_entityCount + capacity - 1) / capacity;
            newChunks.reserve(chunkCountNeeded);
            for (size_t i = 0; i < chunkCountNeeded; ++i)
            {
                auto chunk = m_chunkPool->CreateChunk(capacity, targetBytes, &m_columnMeta);
                if (!chunk) ASTRA_UNLIKELY
                    return {0, std::move(newLocations)};   // old chunks untouched
                newChunks.emplace_back(std::move(chunk));
            }

            newLocations.reserve(m_entityCount);
            size_t dstChunk = 0, dstIndex = 0;
            for (auto& src : m_chunks)
            {
                const size_t srcCount = src->GetCount();
                size_t srcIndex = 0;
                while (srcIndex < srcCount)
                {
                    if (dstIndex == capacity) { ++dstChunk; dstIndex = 0; }
                    auto& dst = newChunks[dstChunk];
                    const size_t run = std::min(srcCount - srcIndex, capacity - dstIndex);

                    // Entities: bulk-append the run.
                    auto& srcEntities = src->GetEntities();
                    auto& dstEntities = dst->GetEntities();
                    for (size_t k = 0; k < run; ++k)
                    {
                        const Entity e = srcEntities[srcIndex + k];
                        dstEntities.push_back(e);
                        newLocations.emplace_back(e, EntityLocation::Create(dstChunk, dstIndex + k));
                    }

                    // Components: per column, memcpy the whole run when trivially
                    // copyable, else per-element MoveConstruct + Destruct.
                    for (uint16_t c = 0; c < m_columnMeta.columnCount; ++c)
                    {
                        const ComponentID id = m_columnMeta.columns[c].id;
                        const uint32_t stride = m_columnMeta.columns[c].stride;
                        const ComponentDescriptor& desc = *m_columnMeta.columns[c].descriptor;
                        std::byte* srcPtr = static_cast<std::byte*>(src->GetComponentArrayByID(id)) + srcIndex * stride;
                        std::byte* dstPtr = static_cast<std::byte*>(dst->GetComponentArrayByID(id)) + dstIndex * stride;
                        if (desc.is_trivially_copyable)
                        {
                            std::memcpy(dstPtr, srcPtr, run * static_cast<size_t>(stride));
                        }
                        else
                        {
                            for (size_t k = 0; k < run; ++k)
                            {
                                desc.MoveConstruct(dstPtr + k * stride, srcPtr + k * stride);
                                desc.Destruct(srcPtr + k * stride);
                            }
                        }

                        // Disabled-bit carry (Task 2, spec §12.5): src and dst are
                        // chunks of the SAME archetype, so column ordinal `c` matches on
                        // both. dst is a fresh chunk (born enabled); copy each moved
                        // slot's bit. src bits need no clearing -- the old chunks are
                        // freed wholesale below.
                        if (desc.isEnableable) ASTRA_UNLIKELY
                        {
                            for (size_t k = 0; k < run; ++k)
                                dst->SetDisabled(c, dstIndex + k, src->IsDisabled(c, srcIndex + k));
                        }

                        // Tick carry (Task 6): same archetype => same ordinal; each moved
                        // slot keeps its own {added, changed} in the fresh chunk.
                        if (desc.isChangeTracked) ASTRA_UNLIKELY
                        {
                            for (size_t k = 0; k < run; ++k)
                                dst->CopyTicks(c, dstIndex + k, *src, c, srcIndex + k);
                        }
                    }

                    // Change-detection carry (plan deviation 4): the fresh dst chunk is at
                    // version 0; fold in the source chunk's version per column so a recent
                    // write is not lost by repacking. Ordinals match (same archetype).
                    for (uint16_t c = 0; c < m_columnMeta.columnCount; ++c)
                        dst->FoldColumnVersion(c, src->GetColumnVersion(c));

                    // Sparse presence carry (storage policies, spec s5.3): a block is
                    // re-created in the fresh chunk only for a slot some moved entity
                    // holds, so compaction also drops emptied blocks.
                    if (src->HasSparseBlocks()) ASTRA_UNLIKELY
                    {
                        for (size_t k = 0; k < run; ++k)
                            dst->CarrySparseBits(*src, srcIndex + k, dstIndex + k);
                    }

                    dst->SetCount(dst->GetCount() + run);
                    srcIndex += run;
                    dstIndex += run;
                }
                // Every element was moved out (trivial columns need no Destruct;
                // complex ones were destructed above): make the chunk inert so its
                // destructor doesn't re-destruct moved-from slots.
                src->GetEntities().clear();
                src->SetCount(0);
            }

            m_chunks = std::move(newChunks);   // old chunks free here -> TLSF coalesces
            m_totalCapacity = chunkCountNeeded * capacity;
            // Every new chunk except possibly the last is packed exactly full. Point
            // m_firstNonFullChunkIndex at the last chunk when it has room; when the
            // live count is an exact multiple of capacity the last chunk is itself
            // full, so point one past the end -- mirroring the "chunk became full ->
            // chunkIndex + 1" convention AllocateEntitySlot/AddEntities already use.
            // GetOrCreateChunk tolerates either (it rescans from this index and
            // appends when nothing is free), but the precise value spares the next
            // allocation a wasted IsFull() probe. (The brief's literal code used a
            // flat size()-1; this refinement is documented in the task report.)
            m_firstNonFullChunkIndex = m_chunks.back()->IsFull() ? m_chunks.size() : m_chunks.size() - 1;

            const size_t freed = oldChunkCount > m_chunks.size() ? oldChunkCount - m_chunks.size() : 0;
            return {freed, std::move(newLocations)};
        }

        ASTRA_NODISCARD bool IsInitialized() const noexcept { return m_initialized; }
        ASTRA_NODISCARD const ComponentMask& GetMask() const noexcept { return m_mask; }

        ASTRA_NODISCARD size_t GetEntityCount() const noexcept { return m_entityCount; }
        ASTRA_NODISCARD size_t GetChunkCount() const noexcept { return m_chunks.size(); }
        ASTRA_NODISCARD size_t GetComponentCount() const noexcept { return m_componentCount; }
        ASTRA_NODISCARD size_t GetChunkEntityCount(size_t chunkIndex) const noexcept { return (chunkIndex < m_chunks.size()) ? m_chunks[chunkIndex]->GetCount() : 0; }
        // Sum of the live chunks' capacities. Chunks are no longer uniformly
        // sized, so this replaces `chunkCount * entitiesPerChunk` everywhere.
        ASTRA_NODISCARD size_t GetTotalCapacity() const noexcept { return m_totalCapacity; }

        ASTRA_NODISCARD const std::vector<std::unique_ptr<ArchetypeChunk, ArchetypeChunkPool::ChunkDeleter>>& GetChunks() const { return m_chunks; }
        ASTRA_NODISCARD const std::vector<ComponentDescriptor>& GetComponentDescriptors() const { return m_componentDescriptors; }
        ASTRA_NODISCARD const ArchetypeColumnMeta& GetColumnMeta() const noexcept { return m_columnMeta; }

        void SetComponentPool(ArchetypeChunkPool* pool) { m_chunkPool = pool; }

        void SetTickSource(const Tick* source) noexcept { m_tickSource = source; }
        ASTRA_NODISCARD Tick Now() const noexcept { return m_tickSource ? *m_tickSource : Tick{1}; }

        // Transition edges. A hot id reads one slot of a dense per-direction array; a cold id
        // binary-searches a sorted per-direction list, out of line.
        ASTRA_NODISCARD ASTRA_FORCEINLINE Archetype* GetAddEdge(ComponentID id) const noexcept
        {
            if (id < kHotComponentThreshold) ASTRA_LIKELY
                return m_addEdges ? m_addEdges[id] : nullptr;
            return FindColdEdge(m_coldAddEdges, id);
        }
        ASTRA_NODISCARD ASTRA_FORCEINLINE Archetype* GetRemoveEdge(ComponentID id) const noexcept
        {
            if (id < kHotComponentThreshold) ASTRA_LIKELY
                return m_removeEdges ? m_removeEdges[id] : nullptr;
            return FindColdEdge(m_coldRemoveEdges, id);
        }
        void SetAddEdge(ComponentID id, Archetype* to)
        {
            SetEdge(m_addEdges, m_coldAddEdges, id, to);
        }
        void SetRemoveEdge(ComponentID id, Archetype* to)
        {
            SetEdge(m_removeEdges, m_coldRemoveEdges, id, to);
        }
        void ClearEdgesTo(Archetype* target) noexcept
        {
            for (std::unique_ptr<Archetype*[]>* hot : {&m_addEdges, &m_removeEdges})
                if (*hot)
                    for (ComponentID i = 0; i < kHotComponentThreshold; ++i)
                        if ((*hot)[i] == target) (*hot)[i] = nullptr;
            const auto pointsAtTarget = [target](const ColdEdge& e) noexcept { return e.second == target; };
            std::erase_if(m_coldAddEdges, pointsAtTarget);
            std::erase_if(m_coldRemoveEdges, pointsAtTarget);
        }
        // Bytes the edge storage holds: the dense hot arrays that exist plus the cold lists'
        // capacity.
        ASTRA_NODISCARD std::size_t EdgeBytes() const noexcept
        {
            const std::size_t hot = (m_addEdges ? 1u : 0u) + (m_removeEdges ? 1u : 0u);
            return hot * kHotComponentThreshold * sizeof(Archetype*) +
                   (m_coldAddEdges.capacity() + m_coldRemoveEdges.capacity()) * sizeof(ColdEdge);
        }
        // Drop ALL cached transition edges (both directions). Used when every edge
        // target has been freed en masse (e.g. Deserialize replaces the archetype set)
        // so lazy recompute repopulates correctly instead of reading freed archetypes.
        void ClearAllEdges() noexcept
        {
            m_addEdges.reset();
            m_removeEdges.reset();
            std::vector<ColdEdge>().swap(m_coldAddEdges);
            std::vector<ColdEdge>().swap(m_coldRemoveEdges);
        }

    private:
        // Writes one component column's per-chunk data: custom serialize
        // (versioned or plain) or a compressed trivially-copyable block,
        // followed by the column's disabled-bit section iff it is enableable.
        // Extracted verbatim from Serialize()'s per-column loop body (Task 2 of
        // the LZ4 per-column compression plan, NO behavior change) so Task 3's
        // compressed-column path can reuse it. Caller guarantees desc has a column
        // here (ColumnOf >= 0): a data column, or an enableable tag's bit-only
        // column, which writes ZERO data bytes and then its disabled section.
        void SerializeColumn(BinaryWriter& w, ArchetypeChunk* chunk, const ComponentDescriptor& desc, size_t chunkEntityCount) const
        {
            void* componentArray = chunk->GetComponentArrayByID(desc.id);

            // Per-element serialize. Every registered component has serializeVersioned
            // (ComponentRegistry.hpp), so the first arm always runs; the plain-serialize
            // arm is kept for completeness. The former `is_trivially_copyable ->
            // WriteCompressedBlock(rawArray)` bypass was REMOVED with the LZ4
            // per-column wrapper (compression is now orthogonal to versioning and lives
            // in Serialize()'s column loop, never here) -- it silently skipped
            // versioning for POD columns and never actually ran anyway.
            // Every registered component gets both serialize hooks set unconditionally
            // (ComponentRegistry), so the branch below always runs. Assert the precondition
            // in Debug: a descriptor with neither hook would silently write zero bytes for
            // chunkEntityCount elements -- a stream desync with no other trip.
            ASTRA_ASSERT(desc.serializeVersioned || desc.serialize,
                "SerializeColumn: component descriptor has no serialize hook");
            // desc.size == 0: an enableable tag's bit-only column -- no data, zero bytes.
            if (desc.size != 0 && (desc.serializeVersioned || desc.serialize))
            {
                // For custom serialization, we can't compress the whole array
                // as each component is serialized individually
                if (desc.serializeVersioned)
                {
                    for (size_t i = 0; i < chunkEntityCount; ++i)
                    {
                        void* componentPtr = static_cast<char*>(componentArray) + (i * desc.size);
                        desc.serializeVersioned(w, componentPtr);
                    }
                }
                else
                {
                    for (size_t i = 0; i < chunkEntityCount; ++i)
                    {
                        void* componentPtr = static_cast<char*>(componentArray) + (i * desc.size);
                        desc.serialize(w, componentPtr);
                    }
                }
            }

            // Enableable-components (Task 4, format v4): persist this column's
            // per-chunk disabled-bit state immediately after its component data.
            // Zero-cost for non-enableable columns (invariant 1) -- the branch
            // below is skipped entirely unless the descriptor opted into
            // ASTRA_ENABLEABLE, so a zero-enableable archetype's serialized size
            // is unchanged by this feature (beyond the version-constant bump).
            if (desc.isEnableable)
            {
                // An enableable tag reaches here through its bit-only column
                // (zero data bytes above); every admitted desc has ColumnOf >= 0.
                const int col = m_columnMeta.ColumnOf(desc.id);
                w(chunk->GetDisabledCount(col));

                const uint64_t* words = chunk->GetDisabledWords(col);
                // Word count mirrors the EXACT capacity Deserialize will
                // reconstruct this chunk at (max(1, chunkEntityCount)), not this
                // (possibly larger, not-yet-full) live chunk's own capacity. Any
                // bit at or beyond chunkEntityCount is guaranteed zero by the
                // disabled-bit invariant (spec 14.2), so truncating to the
                // reader's exact-fit word count loses no information.
                const size_t wordCapacity = std::max<size_t>(1, chunkEntityCount);
                const size_t wordCount = (wordCapacity + 63) / 64;
                for (size_t wi = 0; wi < wordCount; ++wi)
                {
                    w(words[wi]);
                }
            }
        }

        // s8.3: one chunk-column archived as Table whose component the loading
        // registry keeps in ComponentStorage. Values are deserialized over the
        // store's element for each of the chunk's entities; the column's disabled
        // section (IM-9 disk flag) becomes the store's per-element flag. Consumes
        // the stream exactly as DeserializeColumn does (the shared element-run reader
        // is also the v6 block reader's body). diskHasData is the ARCHIVE's value
        // size: data archived for a type that is a tag here is refused, never skipped.
        static bool DivertColumn(BinaryReader& r, ArchetypeChunk* chunk, const ComponentDescriptor& desc,
                                 size_t chunkEntityCount, bool diskHasData, bool hasDisabledSection,
                                 const StorageLoadHooks& hooks)
        {
            const auto& entities = chunk->GetEntities();
            return StorageFormat::ReadElementRun(r, chunkEntityCount, desc, diskHasData, hasDisabledSection,
                [&](size_t i) { return hooks.acquire(hooks.ctx, desc, entities[i]); },
                [&](size_t i) { hooks.setDisabled(hooks.ctx, desc.id, entities[i]); });
        }

        // Reads one component column's per-chunk data (custom deserialize,
        // versioned or plain, or a compressed trivially-copyable block) into
        // the chunk's component array, then (iff hasDisabledSection) reads,
        // validates, and applies the column's disabled-bit section. Extracted
        // verbatim from Deserialize()'s per-column loop body (Task 2 of the LZ4
        // per-column compression plan, NO behavior change) so Task 3's
        // compressed-column path can reuse it. Called iff the ARCHIVE holds a block
        // for desc (diskHasData || hasDisabledSection, the archive's own flags). For a tag that
        // block is zero data bytes plus the section; diskHasData (ArchivedColumn::diskSize > 0)
        // gates the value loop; when THIS build has no column for the tag (not
        // enableable here) the section is consumed, validated and dropped below.
        // hasDisabledSection is the per-descriptor
        // disk flag (ArchivedColumn::hasDisabledSection, IM-9), not this build's
        // desc.isEnableable. Static (like Deserialize itself): archetype is
        // passed explicitly rather than accessed via `this`.
        static Result<std::unique_ptr<Archetype>, SerializationError> DeserializeColumn(BinaryReader& r, ArchetypeChunk* chunk, Archetype* archetype, const ComponentDescriptor& desc, size_t chunkEntityCount, bool diskHasData, bool hasDisabledSection)
        {
            using ResultType = Result<std::unique_ptr<Archetype>, SerializationError>;

            void* componentArray = chunk->GetComponentArrayByID(desc.id);

            // Per-element deserialize (mirror of SerializeColumn). The former
            // `is_trivially_copyable -> ReadCompressedBlock` arm was REMOVED with the
            // LZ4 per-column wrapper: decompression now happens once, in Deserialize()'s
            // column loop, which hands this helper the already-decompressed plain bytes.
            // Mirror of SerializeColumn's precondition assert: a hookless descriptor would
            // silently read zero bytes for chunkEntityCount elements -> stream desync.
            ASTRA_ASSERT(desc.deserializeVersioned || desc.deserialize,
                "DeserializeColumn: component descriptor has no deserialize hook");
            // !diskHasData: the ARCHIVE's block carries no values (a tag's bit-only column) --
            // read none, whatever this build's descriptor says. A tag archived as enableable
            // and loaded as a data type keeps AddEntity's default-constructed values.
            if (diskHasData && desc.size != 0 && (desc.deserializeVersioned || desc.deserialize))
            {
                // For custom deserialization, components are not compressed
                // as they were serialized individually
                if (desc.deserializeVersioned)
                {
                    for (uint32_t i = 0; i < chunkEntityCount; ++i)
                    {
                        void* componentPtr = static_cast<char*>(componentArray) + (i * desc.size);
                        desc.deserializeVersioned(r, componentPtr);
                    }
                }
                else
                {
                    for (uint32_t i = 0; i < chunkEntityCount; ++i)
                    {
                        void* componentPtr = static_cast<char*>(componentArray) + (i * desc.size);
                        desc.deserialize(r, componentPtr);
                    }
                }

                if (r.HasError())
                {
                    return ResultType::Err(r.GetError());
                }
            }

            // Enableable-components (Task 4, format v4): mirror-image of the
            // write side above. When the ARCHIVE recorded a disabled-bit section
            // for this column (hasDisabledSection -- the per-descriptor flag read
            // from the descriptor block), a disabledCount + word section follows
            // this column's component data. Consume it iff that flag is set --
            // NOT iff THIS build marks the component enableable (IM-9):
            // recording presence in the stream keeps the reader byte-synchronized
            // even when a component's ASTRA_ENABLEABLE status differs between the
            // saving and loading builds. The flag is only ever set for v4+
            // archives (pre-v4 defaults it to 0), which subsumes the old explicit
            // version gate; pre-v4 archives never wrote this section for ANY
            // column, so the chunk's word region stays zero-init from
            // AppendChunk/InitializeColumns above and every entity comes back
            // enabled (invariant 8's "legacy loads all-enabled" contract).
            //
            // The section is always VALIDATED (refuse-not-trust, spec 14 invariant
            // 8): a disabledCount that doesn't match popcount(words), or any bit
            // set at or beyond this chunk's live entity count, is corrupted data
            // and fails the whole load rather than loading it silently.
            if (hasDisabledSection)
            {
                const size_t wordCapacity = std::max<size_t>(1, static_cast<size_t>(chunkEntityCount));
                const size_t wordCount = (wordCapacity + 63) / 64;

                uint32_t diskDisabledCount = 0;
                r(diskDisabledCount);
                if (r.HasError())
                {
                    return ResultType::Err(r.GetError());
                }

                // Read into a local buffer first and validate BEFORE touching the
                // live chunk -- a rejected section must not leave the chunk's real
                // word region partially written (the archetype is discarded on Err
                // either way, but this keeps the write atomic/all-or-nothing,
                // matching the compressed-block read above).
                std::vector<uint64_t> diskWords(wordCount, 0);
                uint32_t popcount = 0;
                for (size_t w = 0; w < wordCount; ++w)
                {
                    r(diskWords[w]);
                    popcount += static_cast<uint32_t>(std::popcount(diskWords[w]));
                }
                if (r.HasError())
                {
                    return ResultType::Err(r.GetError());
                }

                if (diskDisabledCount != popcount)
                {
                    return ResultType::Err(SerializationError::CorruptedData);
                }

                for (size_t i = static_cast<size_t>(chunkEntityCount); i < wordCount * 64; ++i)
                {
                    if ((diskWords[i >> 6] >> (i & 63)) & 1ull)
                    {
                        return ResultType::Err(SerializationError::CorruptedData);
                    }
                }

                if (desc.isEnableable)
                {
                    // This build still stores per-entity disabled bits for the
                    // type -- apply the validated section to the live chunk.
                    const int col = archetype->m_columnMeta.ColumnOf(desc.id);
                    uint64_t* liveWords = chunk->GetDisabledWords(col);
                    std::memcpy(liveWords, diskWords.data(), wordCount * sizeof(uint64_t));
                    chunk->Columns()[col].disabledCount = diskDisabledCount;
                }
                // else: the archive carried disabled bits, but THIS build no
                // longer marks the component ASTRA_ENABLEABLE. The bytes are
                // consumed and validated (stream stays in sync) then dropped;
                // every entity of this type loads enabled -- graceful schema
                // evolution for a column that lost ASTRA_ENABLEABLE.
            }

            return ResultType::Ok(nullptr);
        }

        static constexpr size_t INVALID_CHUNK_INDEX = std::numeric_limits<size_t>::max();

        template<typename AddFunc>
        EntityLocation AddEntityInternal(Entity entity, AddFunc&& addFunc)
        {
            auto [chunkIndex, wasCreated] = GetOrCreateChunk();
            if (chunkIndex == INVALID_CHUNK_INDEX) ASTRA_UNLIKELY
            {
                return EntityLocation();
            }

            size_t entityIndex = addFunc(m_chunks[chunkIndex], entity);
            ++m_entityCount;

            if (m_chunks[chunkIndex]->IsFull()) ASTRA_UNLIKELY
            {
                m_firstNonFullChunkIndex = chunkIndex + 1;
            }

            return EntityLocation::Create(chunkIndex, entityIndex);
        }

        std::vector<EntityLocation> BatchMoveEntitiesFrom(std::span<const Entity> entities, Archetype& srcArchetype, std::span<const EntityLocation> srcLocations)
        {
            ASTRA_ASSERT(entities.size() == srcLocations.size(), "Entity and location array size mismatch");
            size_t count = entities.size();
            if (count == 0)
                return {};

            std::vector<EntityLocation> dstLocations;
            dstLocations.reserve(count);

            size_t remainingCapacity = GetRemainingCapacity();
            if (count > remainingCapacity) ASTRA_UNLIKELY
            {
                if (!m_initialized) ASTRA_UNLIKELY
                {
                    // See GetOrCreateChunk(): this archetype never found a valid
                    // per-chunk layout and can never hold an entity.
                    return {};
                }

                // All-or-nothing growth, as before: if any chunk in the run cannot
                // be allocated, unwind the ones already appended so a failed batch
                // move leaves the archetype exactly as it found it. NextChunkBytes()
                // is recomputed every iteration so sizes ramp within this batch.
                const size_t chunksBefore = m_chunks.size();

                while (remainingCapacity < count)
                {
                    ArchetypeChunk* chunk = AppendChunk(NextChunkBytes());
                    if (!chunk) ASTRA_UNLIKELY
                    {
                        // Failed to allocate all required chunks - return empty to indicate failure
                        while (m_chunks.size() > chunksBefore)
                        {
                            PopBackChunk();
                        }
                        return {};
                    }
                    remainingCapacity += chunk->GetCapacity();
                }
            }

            size_t entityIndex = 0;
            size_t chunkIndex = m_firstNonFullChunkIndex;

            while (entityIndex < count && chunkIndex < m_chunks.size()) ASTRA_LIKELY
            {
                auto& chunk = m_chunks[chunkIndex];
                size_t available = chunk->GetCapacity() - chunk->GetCount();

                if (available > 0) ASTRA_LIKELY
                {
                    size_t toAdd = std::min(available, count - entityIndex);
                    size_t startIndex = chunk->GetCount();

                    for (size_t i = 0; i < toAdd; ++i)
                    {
                        chunk->GetEntities().push_back(entities[entityIndex + i]);
                        dstLocations.push_back(EntityLocation::Create(chunkIndex, startIndex + i));
                    }
                    chunk->SetCount(chunk->GetCount() + toAdd);
                    chunk->StampAllColumns(Now());
                    // Tracked columns: every claimed slot starts at Now(); the
                    // BatchMoveComponentsFrom copy below overwrites the SHARED tracked
                    // columns with the source's ticks, so only a newly ADDED tracked
                    // component keeps Now().
                    if (m_columnMeta.trackedColumnCount) ASTRA_UNLIKELY
                    {
                        const Tick now = Now();
                        for (size_t i = 0; i < toAdd; ++i)
                            chunk->InitTicks(startIndex + i, now);
                    }

                    entityIndex += toAdd;

                    // Update first non-full chunk if this one is now full
                    if (chunk->IsFull() && chunkIndex == m_firstNonFullChunkIndex) ASTRA_UNLIKELY
                    {
                        m_firstNonFullChunkIndex = chunkIndex + 1;
                    }
                }

                ++chunkIndex;
            }

            m_entityCount += entityIndex;

            // Check if allocation was successful for all entities
            if (dstLocations.size() != entities.size())
            {
                // Partial allocation - only process what we got
                // This shouldn't happen in normal operation but handle it gracefully
                return dstLocations;
            }

            // Group by chunks for efficient batch processing
            struct ChunkBatch
            {
                size_t srcChunkIndex;
                size_t dstChunkIndex;
                SmallVector<size_t, 32> srcIndices;  // Use SmallVector to avoid allocations
                SmallVector<size_t, 32> dstIndices;
            };

            FlatMap<uint64_t, ChunkBatch> batches;
            batches.Reserve(16);  // Pre-allocate for typical case

            for (size_t i = 0; i < dstLocations.size(); ++i)
            {
                // Check if source location is valid
                if (!srcLocations[i].IsValid())
                {
                    // Skip invalid source locations
                    continue;
                }

                size_t srcChunkIndex = srcLocations[i].GetChunkIndex();
                size_t srcEntityIndex = srcLocations[i].GetEntityIndex();
                size_t dstChunkIndex = dstLocations[i].GetChunkIndex();
                size_t dstEntityIndex = dstLocations[i].GetEntityIndex();

                // Validate source and destination locations
                ASTRA_ASSERT(srcChunkIndex < srcArchetype.m_chunks.size(), "Source chunk index out of bounds");
                ASTRA_ASSERT(dstChunkIndex < m_chunks.size(), "Destination chunk index out of bounds");

                // Create unique key for src-dst chunk pair
                uint64_t key = (uint64_t(srcChunkIndex) << 32) | dstChunkIndex;

                auto& batch = batches[key];
                batch.srcChunkIndex = srcChunkIndex;
                batch.dstChunkIndex = dstChunkIndex;
                batch.srcIndices.push_back(srcEntityIndex);
                batch.dstIndices.push_back(dstEntityIndex);
            }

            // Calculate components to move (only shared components)
            // This is the intersection of source and destination masks
            ComponentMask componentsToMove = srcArchetype.GetMask() & GetMask();

            // Per chunk pair: carry sparse presence (spec s5.3) -- ALWAYS, because
            // presence follows the entity even when no column is shared (a batch
            // leaving the root archetype) -- then move the shared columns.
            for (auto& [key, batch] : batches)
            {
                // Validate chunk indices
                if (batch.srcChunkIndex >= srcArchetype.m_chunks.size() || batch.dstChunkIndex >= m_chunks.size())
                {
                    ASTRA_ASSERT(false, "Invalid chunk index in batch move");
                    continue;
                }

                auto& srcChunk = srcArchetype.m_chunks[batch.srcChunkIndex];
                auto& dstChunk = m_chunks[batch.dstChunkIndex];

                if (srcChunk->HasSparseBlocks()) ASTRA_UNLIKELY
                {
                    for (size_t i = 0; i < batch.srcIndices.size(); ++i)
                        dstChunk->CarrySparseBits(*srcChunk, batch.srcIndices[i], batch.dstIndices[i]);
                }

                if (componentsToMove.None())
                    continue;   // e.g. moving from the root archetype: no column to move

                dstChunk->BatchMoveComponentsFrom(batch.dstIndices, *srcChunk, batch.srcIndices, componentsToMove);
            }

            return dstLocations;
        }

        ASTRA_NODISCARD std::pair<ArchetypeChunk*, size_t> ResolveLocation(EntityLocation location)
        {
            size_t chunkIndex = location.GetChunkIndex();
            size_t entityIndex = location.GetEntityIndex();
            ASTRA_ASSERT(chunkIndex < m_chunks.size(), "Chunk index out of bounds");
            return {m_chunks[chunkIndex].get(), entityIndex};
        }

        // Helper to get component value - handles empty components specially
        template<typename T>
        ASTRA_FORCEINLINE static auto& GetComponentValue(T* array, size_t index)
        {
            if constexpr (std::is_empty_v<T>)
            {
                // Empty components (tags) have no data, array pointer is nullptr
                static T emptyInstance{};
                return emptyInstance;
            }
            else
            {
                ASTRA_ASSERT(array != nullptr, "Component array is null");
                return array[index];
            }
        }
        
        template<typename... Components, typename Func, size_t... Is>
        ASTRA_FORCEINLINE void ForEachImpl(ArchetypeChunk* chunk, size_t count, Func&& func, std::index_sequence<Is...>)
        {
            ForEachRow<Components...>(chunk->GetEntities(), count, func, chunk->GetComponentArray<Components>()...);
        }

        // One chunk's entity loop. The arrays are parameters, not a tuple: MSVC inlines up to a
        // size limit per calling function, and in a caller that has used it up a tuple's
        // constructor stays a call that takes the arrays' addresses, so the loop reloads every
        // one of them from the stack for each entity.
        template<typename... Components, typename Func, typename... Arrays>
        ASTRA_FORCEINLINE static void ForEachRow(const std::vector<Entity>& entities, size_t count, Func& func, Arrays*... arrays)
        {
            for (size_t i = 0; i < count; ++i)
            {
                func(entities[i], GetComponentValue<Components>(arrays, i)...);
            }
        }

        // The chunk loop of ForEachBody: each component's array comes from its column
        // ordinal, resolved once per call, so a chunk costs no id -> column lookup.
        template<typename... Components, typename Func, size_t... Is>
        ASTRA_FORCEINLINE void ForEachImplColumns(ArchetypeChunk* chunk, size_t count, Func&& func, const int* cols, std::index_sequence<Is...>)
        {
            ForEachRow<Components...>(chunk->GetEntities(), count, func, ColumnArray<Components>(chunk, cols[Is])...);
        }

        // The typed array of column ordinal `col` in `chunk` (nullptr for a tag or an absent
        // component), as GetComponentArray<T> returns it.
        template<typename T>
        ASTRA_FORCEINLINE static auto ColumnArray(ArchetypeChunk* chunk, int col) noexcept
        {
            using Bare = std::remove_const_t<T>;
            if constexpr (std::is_empty_v<Bare>)
                return static_cast<Bare*>(nullptr);
            else if constexpr (std::is_const_v<T>)
                return static_cast<const Bare*>(chunk->GetColumnBase(col));
            else
                return static_cast<Bare*>(chunk->GetColumnBase(col));
        }

        // Column ordinal of every component, in pack order, or -1 when the archetype does
        // not store it. Tags are resolved too, so an ordinal's index is its pack position;
        // a tag yields no array and is never stamped.
        //
        // On MSVC, three or more components are resolved in a call of their own (one per
        // archetype and walk). MSVC inlines up to a size limit per calling function; with five
        // lookups expanded in front of the entity loop, a ForEach caller reached it and the
        // callback became a call per entity. One or two stay inline: the call costs more than
        // the lookups when a walk visits few entities, because the caller reads two ordinals
        // back with one wide load that must wait for both narrow stores. The callback itself
        // must never be handed to an out-of-line function: what it captures by reference would
        // then live in memory during the loop, on every compiler.
        template<typename... Components>
        ASTRA_FORCEINLINE void ResolveColumns([[maybe_unused]] int* cols) const noexcept
        {
#if defined(_MSC_VER) && !defined(__clang__)
            if constexpr (sizeof...(Components) > 2)
            {
                ResolveColumnsOutOfLine<Components...>(cols);
                return;
            }
#endif
            ResolveColumnsInline<Components...>(cols);
        }

        template<typename... Components>
        ASTRA_FORCEINLINE void ResolveColumnsInline([[maybe_unused]] int* cols) const noexcept
        {
            [[maybe_unused]] size_t i = 0;
            ((cols[i++] = m_columnMeta.ColumnOf(TypeID<std::remove_const_t<Components>>::Value())), ...);
        }

        template<typename... Components>
        ASTRA_NOINLINE void ResolveColumnsOutOfLine(int* cols) const noexcept { ResolveColumnsInline<Components...>(cols); }

        // StampMutableColumns over ResolveColumns' ordinals: only the mutable yields.
        //
        // A call of its own on MSVC (one per chunk). Inline, its tests of the same ordinals
        // that select the arrays make MSVC stop carrying a local that the callback captures by
        // reference in a register: `sum += c.value` then re-reads the value stored for the
        // previous entity, and the loop runs at the speed of that round trip through memory,
        // two to four times slower.
        template<typename... Components, size_t... Is>
#if defined(_MSC_VER) && !defined(__clang__)
        ASTRA_NOINLINE
#else
        ASTRA_FORCEINLINE
#endif
        static void StampMutableYields(ArchetypeChunk* chunk, const int* cols, Tick now, std::index_sequence<Is...>) noexcept
        {
            ((Detail::IsMutableYield<Components> && cols[Is] >= 0 ? chunk->StampColumn(cols[Is], now) : void()), ...);
        }

        // ---- Coarse change-detection stamp for the iteration entry points ----
        // Column ordinals of the mutable-yield components, resolved once per call.
        // -1 for a const or tag component (skipped by StampMutableColumns).
        template<typename... Components>
        ASTRA_FORCEINLINE void ResolveMutableColumns(int* cols) const noexcept
        {
            size_t i = 0;
            ((cols[i++] = Detail::IsMutableYield<Components>
                ? m_columnMeta.ColumnOf(TypeID<std::remove_const_t<Components>>::Value())
                : -1), ...);
        }

        template<size_t N>
        ASTRA_FORCEINLINE static void StampMutableColumns(ArchetypeChunk* chunk, const int (&cols)[N], Tick now) noexcept
        {
            for (size_t i = 0; i < N; ++i)
                if (cols[i] >= 0) chunk->StampColumn(cols[i], now);
        }

        // The one chunk loop behind ForEach (Stamp=false) and ForEachStamped
        // (Stamp=true), so the stamped and unstamped iteration cannot drift. With
        // Stamp=false, or when every yield is const/tag, the stamp block is not
        // instantiated and this is the pre-existing loop byte for byte.
        template<bool Stamp, Component... Components, typename Func>
        ASTRA_FORCEINLINE void ForEachBody(Func&& func)
        {
            if (m_entityCount == 0 || m_chunks.empty()) ASTRA_UNLIKELY
                return;

            constexpr bool AnyMutable = (Detail::IsMutableYield<Components> || ...);
            // One column resolve per component per call, shared by every chunk's arrays,
            // the next-chunk prefetch and the stamp.
            [[maybe_unused]] int cols[sizeof...(Components) == 0 ? 1 : sizeof...(Components)];
            ResolveColumns<Components...>(cols);
            [[maybe_unused]] Tick now = 0;
            if constexpr (Stamp && AnyMutable)
                now = Now();

            const size_t numChunks = m_chunks.size();

            for (size_t i = 0; i < numChunks; ++i)
            {
                auto& chunk = m_chunks[i];
                const size_t count = chunk->GetCount();
                if (count == 0) ASTRA_UNLIKELY
                {
                    continue;
                }

                // Prefetch next chunk's data while processing current chunk
                if (i + 1 < numChunks) ASTRA_LIKELY
                {
                    auto& nextChunk = m_chunks[i + 1];
                    if (nextChunk->GetCount() > 0)
                    {
                        // Prefetch the entity array and first component array of next chunk
                        Simd::Ops::PrefetchT0(&nextChunk->GetEntities()[0]);
                        if constexpr (sizeof...(Components) > 0)
                        {
                            using FirstComponent = std::tuple_element_t<0, std::tuple<Components...>>;
                            Simd::Ops::PrefetchT0(ColumnArray<FirstComponent>(nextChunk.get(), cols[0]));
                        }
                    }
                }

                if constexpr (Stamp && AnyMutable)
                    StampMutableYields<Components...>(chunk.get(), cols, now, std::index_sequence_for<Components...>{});

                ForEachImplColumns<Components...>(chunk.get(), count, std::forward<Func>(func), cols, std::index_sequence_for<Components...>{});
            }
        }

        template<bool Stamp, Component... Components, typename Func>
        ASTRA_FORCEINLINE void ForEachChunkBody(size_t chunkIndex, Func&& func)
        {
            if (chunkIndex >= m_chunks.size()) ASTRA_UNLIKELY
                return;

            auto& chunk = m_chunks[chunkIndex];
            const size_t count = chunk->GetCount();
            if (count == 0) ASTRA_UNLIKELY
                return;

            constexpr bool AnyMutable = (Detail::IsMutableYield<Components> || ...);
            if constexpr (Stamp && AnyMutable)
            {
                int cols[sizeof...(Components)];
                ResolveMutableColumns<Components...>(cols);
                StampMutableColumns(chunk.get(), cols, Now());
            }
            ForEachImpl<Components...>(chunk.get(), count, std::forward<Func>(func), std::index_sequence_for<Components...>{});
        }

        // The fast path (the cached first non-full chunk still has room) is forced
        // inline: every single-entity placement goes through AllocateEntitySlot, and
        // left to itself the optimizer stops inlining this into it once
        // AllocateEntitySlot has many callers, adding a call to every create and move.
        // The scan and the chunk append stay out of line in GetOrCreateChunkSlow.
        ASTRA_FORCEINLINE std::pair<size_t, bool> GetOrCreateChunk()
        {
            const size_t chunkIndex = m_firstNonFullChunkIndex;
            if (m_initialized && chunkIndex < m_chunks.size() && !m_chunks[chunkIndex]->IsFull()) ASTRA_LIKELY
            {
                return {chunkIndex, false};
            }
            return GetOrCreateChunkSlow();
        }

        ASTRA_NOINLINE std::pair<size_t, bool> GetOrCreateChunkSlow()
        {
            if (!m_initialized) ASTRA_UNLIKELY
            {
                // Initialize() never found a valid per-chunk layout for this component
                // set (single-entity footprint exceeds the usable chunk space) - refuse
                // to create a chunk that could never legally hold even one entity
                // instead of overflowing into neighboring memory.
                return {INVALID_CHUNK_INDEX, false};
            }

            size_t chunkIndex;
            for (chunkIndex = m_firstNonFullChunkIndex; chunkIndex < m_chunks.size(); ++chunkIndex)
            {
                if (!m_chunks[chunkIndex]->IsFull()) ASTRA_LIKELY
                {
                    m_firstNonFullChunkIndex = chunkIndex;
                    return {chunkIndex, false};
                }
            }
            
            if (!AppendChunk(NextChunkBytes())) ASTRA_UNLIKELY
            {
                return {INVALID_CHUNK_INDEX, false};
            }

            chunkIndex = m_chunks.size() - 1;
            m_firstNonFullChunkIndex = chunkIndex;

            return {chunkIndex, true};
        }

        EntityLocation AllocateEntitySlot(Entity entity)
        {
            auto [chunkIndex, wasCreated] = GetOrCreateChunk();
            if (chunkIndex == INVALID_CHUNK_INDEX) ASTRA_UNLIKELY
            {
                return EntityLocation();
            }

            auto* chunk = m_chunks[chunkIndex].get();

            ASTRA_ASSERT(chunk->GetCount() < chunk->GetCapacity(), "Chunk is full");
            size_t entityIndex = chunk->GetCount();
            chunk->GetEntities().push_back(entity);   // capacity pre-reserved at chunk creation: never reallocates
            chunk->SetCount(entityIndex + 1);
            chunk->StampAllColumns(Now());   // the destination of every single-entity move (MoveEntityFrom/MoveAndAdd/MoveAndAddByID) is stamped here
            chunk->InitTicks(entityIndex, Now());   // tracked columns start at Now(); the move that follows copies the SHARED ones from the source

            ++m_entityCount;
            
            if (chunk->IsFull()) ASTRA_UNLIKELY
            {
                m_firstNonFullChunkIndex = chunkIndex + 1;
            }

            return EntityLocation::Create(chunkIndex, entityIndex);
        }
        
        ComponentMask m_mask;
        size_t m_componentCount;  // Cached component count for fast access
        std::vector<ComponentDescriptor> m_componentDescriptors;
        // Built once by BuildColumnMeta() in Initialize(); columns[*].descriptor points into
        // m_componentDescriptors above, which is set once and never reassigned afterward.
        ArchetypeColumnMeta m_columnMeta;
        std::vector<std::unique_ptr<ArchetypeChunk, ArchetypeChunkPool::ChunkDeleter>> m_chunks;
        size_t m_entityCount;
        // Chunks of one archetype no longer share a capacity (Phase 2), so the
        // uniform m_entitiesPerChunk + shift/mask trio is gone. What Initialize
        // establishes is the LAYOUT (bytes per entity plus the conservative
        // per-column padding estimate); a chunk's capacity is then derived from
        // its own byte size, and the archetype only caches the running sum.
        size_t m_perEntitySize = 0;         // summed non-empty component sizes
        size_t m_alignmentOverhead = 0;     // conservative per-chunk column padding estimate
        size_t m_totalCapacity = 0;         // sum of m_chunks[i]->GetCapacity(), maintained incrementally
        size_t m_firstNonFullChunkIndex = 0;  // Track first chunk with available space for O(1) lookup
        bool m_initialized;
        ArchetypeChunkPool* m_chunkPool = nullptr;

        // Change-detection time source: points at the owning ArchetypeManager's
        // counter (stable: the manager is non-movable). Null for a hand-built
        // archetype (tests), which then stamps with 1 -- "stamped at least once".
        const Tick* m_tickSource = nullptr;

        // Add/remove transition edges. Hot ids (< kHotComponentThreshold) index a dense array
        // per direction, allocated on the first hot edge; nullptr slot = no cached edge. Cold
        // ids live in a list per direction sorted by id, holding only the edges that exist.
        using ColdEdge = std::pair<ComponentID, Archetype*>;
        std::unique_ptr<Archetype*[]> m_addEdges;
        std::unique_ptr<Archetype*[]> m_removeEdges;
        std::vector<ColdEdge> m_coldAddEdges;
        std::vector<ColdEdge> m_coldRemoveEdges;

        ASTRA_NOINLINE static Archetype* FindColdEdge(const std::vector<ColdEdge>& edges, ComponentID id) noexcept
        {
            const auto it = std::lower_bound(edges.begin(), edges.end(), id,
                                             [](const ColdEdge& e, ComponentID key) noexcept { return e.first < key; });
            return it != edges.end() && it->first == id ? it->second : nullptr;
        }

        // A null target clears the edge; on the cold side the entry is erased, so the list
        // holds only live edges.
        static void SetEdge(std::unique_ptr<Archetype*[]>& hot, std::vector<ColdEdge>& cold, ComponentID id, Archetype* to)
        {
            ASTRA_ASSERT(id != INVALID_COMPONENT, "an edge needs a real component id");
            if (id < kHotComponentThreshold) ASTRA_LIKELY
            {
                if (!hot)
                {
                    if (!to) return;
                    hot = std::make_unique<Archetype*[]>(kHotComponentThreshold);  // value-inits to nullptr
                }
                hot[id] = to;
                return;
            }
            const auto it = std::lower_bound(cold.begin(), cold.end(), id,
                                             [](const ColdEdge& e, ComponentID key) noexcept { return e.first < key; });
            if (it != cold.end() && it->first == id)
            {
                if (to) it->second = to;
                else cold.erase(it);
            }
            else if (to)
            {
                cold.insert(it, ColdEdge{id, to});
            }
        }

        friend class ArchetypeManager;
        friend class Registry;
    };
}
