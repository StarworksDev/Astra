#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

#include "../Container/SmallVector.hpp"
#include "../Core/Base.hpp"
#include "../Core/Result.hpp"
#include "../Serialization/BinaryReader.hpp"
#include "../Serialization/BinaryWriter.hpp"
#include "../Serialization/SerializationError.hpp"
#include "Entity.hpp"
#include "EntityIDStack.hpp"
#include "EntityTable.hpp"

namespace Astra
{
    class EntityManager
    {
    public:
        using VersionType = Entity::VersionType;
        using IDType = Entity::StorageType;
        
        struct Config
        {
            EntityTable::Config tableConfig;
            
            Config(IDType segmentSize = EntityTable::Config::DEFAULT_ENTITIES_PER_SEGMENT) :
                tableConfig(segmentSize)
            {}
        };

        static constexpr VersionType NULL_VERSION = EntityTable::NULL_VERSION;
        static constexpr VersionType INITIAL_VERSION = EntityTable::INITIAL_VERSION;
        static constexpr IDType INVALID_ID = EntityIDStack::INVALID_ID;

        EntityManager() = default;

        explicit EntityManager(std::size_t capacity)
        {
            Reserve(capacity);
        }
        
        explicit EntityManager(const Config& config) :
            m_idStack(),
            m_table(config.tableConfig),
            m_config(config)
        {}

        ASTRA_NODISCARD Entity Create() noexcept
        {
            auto [id, version] = m_idStack.Allocate();
            
            if (id == INVALID_ID) ASTRA_UNLIKELY
            {
                return Entity::Invalid();
            }
            
            m_table.SetVersion(id, version);
            return Entity(id, version);
        }

        // Creates up to `count` entities; returns how many were actually
        // created (can be < count when the ID space is exhausted). Only the
        // first `return-value` slots of the output are written.
        template<typename OutputIt>
        std::size_t CreateBatch(std::size_t count, OutputIt out) noexcept
        {
            if (count == 0)
                ASTRA_UNLIKELY return 0;
            
            // For small batches, simple loop is fine
            if (count < 32) ASTRA_LIKELY
            {
                std::size_t created = 0;
                for (std::size_t i = 0; i < count; ++i)
                {
                    Entity e = Create();
                    if (!e.IsValid()) ASTRA_UNLIKELY
                        break;
                    *out++ = e;
                    ++created;
                }
                return created;
            }
            
            // Large batch: allocate IDs in batch
            SmallVector<EntityIDStack::VersionedID, 256> allocations;
            allocations.resize(count);
            
            size_t allocated = m_idStack.AllocateBatch(count, allocations.begin());
            
            // Set versions in batch and create entities
            for (size_t i = 0; i < allocated; ++i)
            {
                auto [id, version] = allocations[i];
                m_table.SetVersion(id, version);
                *out++ = Entity(id, version);
            }
            return allocated;
        }

        bool Destroy(Entity entity) noexcept
        {
            if (!IsValid(entity)) ASTRA_UNLIKELY
            {
                return false;
            }

            const IDType id = entity.GetID();
            const VersionType currentVersion = entity.GetVersion();
            
            // Verify version matches
            if (m_table.GetVersion(id) != currentVersion) ASTRA_UNLIKELY
            {
                return false;
            }

            // Mark as destroyed in table, then recycle or retire (one rule, RecycleOrRetire)
            m_table.Destroy(id);
            RecycleOrRetire(id, currentVersion);

            return true;
        }

        // Record-completing variant: the caller (Registry::DestroyEntity) already
        // holds the entity's VALIDATED record, so the IsValid/GetVersion re-walks
        // are skipped. The version write stays HERE -- EntityManager alone owns
        // EntityRecord::version (W1).
        bool Destroy(Entity entity, EntityRecord* rec) noexcept
        {
            ASTRA_ASSERT(rec == m_table.GetRecord(entity.GetID()), "record/entity mismatch");
            const VersionType currentVersion = entity.GetVersion();
            if (rec->version != currentVersion) ASTRA_UNLIKELY
            {
                return false;
            }

            const IDType id = entity.GetID();

            // Mark as destroyed in table, then recycle or retire (one rule, RecycleOrRetire)
            m_table.Destroy(id);
            RecycleOrRetire(id, currentVersion);

            return true;
        }

        template<typename InputIt>
        std::size_t DestroyBatch(InputIt first, InputIt last) noexcept
        {
            const size_t estimatedCount = std::distance(first, last);
            
            // For small batches, use simple approach
            if (estimatedCount < 32) ASTRA_LIKELY
            {
                std::size_t destroyed = 0;
                for (auto it = first; it != last; ++it)
                {
                    if (Destroy(*it)) ASTRA_LIKELY
                    {
                        ++destroyed;
                    }
                }
                return destroyed;
            }
            
            // Large batch: collect valid entities and their recycling info
            SmallVector<EntityIDStack::RecycledEntry, 256> toRecycle;
            std::size_t destroyed = 0;
            
            for (auto it = first; it != last; ++it)
            {
                if (!IsValid(*it)) ASTRA_UNLIKELY continue;
                
                IDType id = it->GetID();
                VersionType currentVersion = it->GetVersion();
                
                // Verify version matches
                if (m_table.GetVersion(id) != currentVersion) ASTRA_UNLIKELY continue;
                
                // Mark as destroyed; an exhausted slot retires (RecycleOrRetire's rule)
                m_table.Destroy(id);
                ++destroyed;
                VersionType nextVersion = NULL_VERSION;
                if (RetireIfExhausted(currentVersion, nextVersion)) ASTRA_UNLIKELY continue;
                toRecycle.push_back({id, nextVersion});
            }
            
            // Batch recycle the IDs
            if (!toRecycle.empty())
            {
                m_idStack.RecycleBatch(toRecycle.begin(), toRecycle.end());
            }
            
            return destroyed;
        }

        ASTRA_NODISCARD bool IsValid(Entity entity) const noexcept
        {
            const IDType id = entity.GetID();
            const VersionType version = entity.GetVersion();
            
            if (version == NULL_VERSION) return false;
            return m_table.IsAlive(id, version);
        }

        ASTRA_NODISCARD VersionType GetVersion(IDType id) const noexcept
        {
            return m_table.GetVersion(id);
        }

        // The shared paged EntityRecord table. ArchetypeManager is injected a
        // pointer to this same table so validate (version) and locate
        // (archetype/location) hit one paged slot. EntityManager owns its
        // lifecycle; ArchetypeManager only writes archetype/location, never version.
        ASTRA_NODISCARD EntityTable&       GetRecordTable()       noexcept { return m_table; }
        ASTRA_NODISCARD const EntityTable& GetRecordTable() const noexcept { return m_table; }

        // Clear() RECYCLES (Astra "now" batch, 2026-09-30). Every live id goes
        // back on the free list at its next version, and an exhausted one
        // retires. The free list and m_nextID are KEPT, then the table empties.
        // Ids freed before Clear stay free and are reused after it; LIFO hands
        // out the just-cleared ids first. EntityIDStack::Clear (the raw reset)
        // is no longer called here.
        void Clear() noexcept
        {
            for (auto it = m_table.begin(); it != m_table.end(); ++it)
            {
                const auto [id, version] = *it;
                RecycleOrRetire(id, version);
            }
            m_table.Clear();
        }

        void Reserve(std::size_t capacity)
        {
            m_idStack.Reserve(capacity);
            m_table.Reserve(capacity);
        }

        ASTRA_NODISCARD std::size_t Size() const noexcept
        {
            return m_table.AliveCount();
        }

        ASTRA_NODISCARD std::size_t Capacity() const noexcept
        {
            return m_idStack.GetNextID();
        }

        ASTRA_NODISCARD std::size_t RecycledCount() const noexcept
        {
            return m_idStack.RecycledCount();
        }

        // Slots retired by this instance (exhausted versions, never recycled).
        // A per-instance diagnostic: not serialized, so a Load starts at 0.
        // The retired ids themselves stay retired across Save/Load.
        ASTRA_NODISCARD std::size_t GetRetiredCount() const noexcept
        {
            return m_retiredCount;
        }

        ASTRA_NODISCARD bool Empty() const noexcept
        {
            return m_table.AliveCount() == 0;
        }

        void ShrinkToFit()
        {
            m_idStack.ShrinkToFit();
            m_table.ShrinkToFit();
        }

        // Iterator support for range-based for loops
        class iterator
        {
        public:
            using iterator_category = std::forward_iterator_tag;
            using value_type = Entity;
            using difference_type = std::ptrdiff_t;
            using pointer = Entity*;
            using reference = Entity;
            
            iterator(EntityTable::iterator it) : m_it(it) {}
            
            reference operator*() const 
            {
                auto [id, version] = *m_it;
                return Entity(id, version);
            }
            
            iterator& operator++() 
            {
                ++m_it;
                return *this;
            }
            
            iterator operator++(int) 
            {
                iterator tmp = *this;
                ++(*this);
                return tmp;
            }
            
            bool operator==(const iterator& other) const { return m_it == other.m_it; }
            bool operator!=(const iterator& other) const { return m_it != other.m_it; }
            
        private:
            EntityTable::iterator m_it;
        };
        
        iterator begin() const { return iterator(m_table.begin()); }
        iterator end() const { return iterator(m_table.end()); }
        
        void Validate() const noexcept
        {
#ifdef ASTRA_BUILD_DEBUG
            // Verify that alive count matches table's alive count
            // Note: Can't iterate without iterators, so we trust the table's count
            ASTRA_ASSERT(m_table.AliveCount() == Size(), "Alive count mismatch");
            ASTRA_ASSERT(m_idStack.GetNextID() <= Entity::ID_MASK, "Next ID overflow");
#endif
        }

        void Serialize(BinaryWriter& writer) const
        {
            // Write configuration (only table config now)
            writer(m_config.tableConfig.entitiesPerSegment);
            writer(m_config.tableConfig.entitiesPerSegmentShift);
            writer(m_config.tableConfig.entitiesPerSegmentMask);
            writer(m_config.tableConfig.releaseThreshold);
            writer(m_config.tableConfig.autoRelease);
            writer(static_cast<uint64_t>(m_config.tableConfig.maxEmptySegments));
            
            // Write ID stack state
            writer(m_idStack.GetNextID());
            
            // Get and write all recycled entries
            std::vector<EntityIDStack::RecycledEntry> recycledEntries;
            m_idStack.GetAllRecycledEntries(recycledEntries);
            writer.WriteCount32(recycledEntries.size());
            for (const auto& entry : recycledEntries)
            {
                writer(entry.id);
                writer(entry.nextVersion);
            }
            
            // Write table state
            writer.WriteCount32(m_table.AliveCount());
            
            // Write all alive entities
            for (auto it = m_table.begin(); it != m_table.end(); ++it)
            {
                auto [id, version] = *it;
                writer(id);
                writer(version);
            }
        }

        static Result<std::unique_ptr<EntityManager>, SerializationError> Deserialize(BinaryReader& reader)
        {
            auto manager = std::make_unique<EntityManager>();
            
            // Read configuration (only table config now)
            reader(manager->m_config.tableConfig.entitiesPerSegment);
            reader(manager->m_config.tableConfig.entitiesPerSegmentShift);
            reader(manager->m_config.tableConfig.entitiesPerSegmentMask);
            reader(manager->m_config.tableConfig.releaseThreshold);
            // Serialize writes the bool as one byte, 0 or 1. Read the byte, not a bool:
            // any other value in a bool is undefined behaviour.
            static_assert(sizeof(bool) == sizeof(uint8_t), "the archived autoRelease flag is one byte");
            uint8_t autoRelease = 0;
            reader(autoRelease);
            uint64_t maxEmptySegments;
            reader(maxEmptySegments);
            manager->m_config.tableConfig.maxEmptySegments = static_cast<size_t>(maxEmptySegments);

            if (reader.HasError())
            {
                return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(reader.GetError());
            }
            if (autoRelease > 1)
            {
                return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(SerializationError::CorruptedData);
            }
            manager->m_config.tableConfig.autoRelease = autoRelease != 0;

            // Validate the segment-config trio BEFORE anything derives sizing or
            // indexing from it. EntityTable::GetOrCreateSegment computes
            // `segIdx = id >> entitiesPerSegmentShift` and then resizes
            // m_segmentIndex to segIdx + 1, and Segment allocates
            // `versions[entitiesPerSegment]` with ToLocal(id) = id - baseID guarded
            // only by an ASTRA_ASSERT (compiled out in Release/Dist). A valid save
            // (EntityManager::Serialize above) always writes a mutually consistent
            // triple: entitiesPerSegment is a power of two, shift ==
            // log2(entitiesPerSegment), and mask == entitiesPerSegment - 1.
            // Corrupting any one of the three decouples segment sizing from
            // indexing and can otherwise drive a multi-GB m_segmentIndex resize, a
            // heap OOB write into Segment::versions[], or the ToLocal fail-fast --
            // none of which is recoverable once reached. Reject unless all of the
            // following hold, mirroring the reader's existing failure convention.
            {
                const IDType entitiesPerSegment = manager->m_config.tableConfig.entitiesPerSegment;
                const IDType entitiesPerSegmentShift = manager->m_config.tableConfig.entitiesPerSegmentShift;
                const IDType entitiesPerSegmentMask = manager->m_config.tableConfig.entitiesPerSegmentMask;

                // (1) entitiesPerSegment must be nonzero and a power of two.
                const bool isPowerOfTwo = entitiesPerSegment != 0 &&
                    (entitiesPerSegment & static_cast<IDType>(entitiesPerSegment - 1)) == 0;

                // (2) entitiesPerSegmentShift must be a valid shift amount for
                // IDType (otherwise `1 << shift` and `id >> shift` are UB) and must
                // reproduce entitiesPerSegment exactly. Short-circuits before the
                // shift so an out-of-range amount is never evaluated.
                constexpr size_t kIDTypeBits = sizeof(IDType) * 8;
                const bool shiftInRange = entitiesPerSegmentShift < kIDTypeBits;
                const bool shiftMatches = shiftInRange &&
                    static_cast<IDType>(IDType{1} << entitiesPerSegmentShift) == entitiesPerSegment;

                // (3) entitiesPerSegmentMask must be entitiesPerSegment - 1.
                const bool maskMatches = entitiesPerSegmentMask == static_cast<IDType>(entitiesPerSegment - 1);

                // (4) Absolute sanity cap so a consistent-but-absurd triple can't
                // drive a huge per-segment allocation (entitiesPerSegment *
                // sizeof(VersionType) bytes for Segment::versions[]). This bounds
                // ONLY that one per-segment allocation, not the segment machinery
                // generally -- in particular it says nothing about how large
                // m_segmentIndex (ID -> segment lookup table) can grow, since that
                // is driven by id >> entitiesPerSegmentShift, not by
                // entitiesPerSegment itself. m_segmentIndex growth is bounded
                // separately by the kMaxSegmentsOnLoad segIdx cap applied to every
                // restored id below. EntityTable::Config::DEFAULT_ENTITIES_PER_SEGMENT
                // is 65536 (64K, clamped to the id space for narrow builds); this cap
                // leaves comfortable headroom above that (and above any smaller
                // ID-space clamp for narrower ID configurations) while still keeping
                // the resulting allocation sane. Widened to uint64_t for the
                // comparison so this is correct across every IDType width the
                // library supports (16/32/64-bit), not just the default 32-bit one.
                constexpr uint64_t kMaxEntitiesPerSegment = uint64_t{1} << 22; // 4,194,304
                const bool withinSanityCap = static_cast<uint64_t>(entitiesPerSegment) <= kMaxEntitiesPerSegment;

                // (5) Lower bound: entitiesPerSegment must be at least the floor
                // EntityTable::Config's converting constructor clamps every
                // legitimately-constructed table to (see EntityTable.hpp -- 1024,
                // or the whole ID space if narrower). The trio-consistency checks
                // above accept a fully self-consistent but absurdly small triple
                // like {entitiesPerSegment=1, shift=0, mask=0} -- a save can never
                // legitimately produce one, since Serialize always writes whatever
                // EntityTable::Config the table was actually constructed with, and
                // that constructor never produces a value below this floor. With
                // shift==0, `id >> shift == id`, so a small-but-legitimate id
                // already makes segIdx == id -- this is the primary defense against
                // that (the kMaxSegmentsOnLoad segIdx cap below is the redundant
                // second layer, since it also catches this same triple once any
                // restored id is large enough).
                constexpr uint64_t kMinEntitiesPerSegment =
                    std::min<uint64_t>(1024, static_cast<uint64_t>(Entity::ID_MASK) + 1ull);
                const bool aboveFloor = static_cast<uint64_t>(entitiesPerSegment) >= kMinEntitiesPerSegment;

                if (!isPowerOfTwo || !shiftMatches || !maskMatches || !withinSanityCap || !aboveFloor)
                {
                    return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(SerializationError::CorruptedData);
                }
            }

            // Bounds the segment index a restored id can create (see the segIdx
            // checks in the recycled-entry and alive-entity restore loops below).
            // EntityTable::GetOrCreateSegment computes segIdx = id >>
            // entitiesPerSegmentShift and resizes m_segmentIndex (a
            // std::vector<size_t>) to segIdx + 1 -- unbounded by the segment-config
            // validation above, since that only constrains entitiesPerSegment
            // (see point (4)'s comment), not how large id >> shift can get. A valid
            // save allocates ids densely from 0, and entitiesPerSegment is always
            // >= the Config clamp floor (1024, enforced by check (5) above), so a
            // legitimate save's max segIdx is at most (max id) / 1024 -- for every
            // IDType width the library supports (16/32/64-bit), that is far below
            // this cap. Set well above any real save's segIdx while still bounding
            // the resize to a sane size (~1M entries * 8 bytes/entry = ~8MB).
            constexpr uint64_t kMaxSegmentsOnLoad = uint64_t{1} << 20; // 1,048,576 segments

            // Read ID stack state
            IDType nextFreshID;
            reader(nextFreshID);
            
            // Read recycled entries
            uint32_t recycledCount;
            reader(recycledCount);

            if (reader.HasError())
            {
                return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(reader.GetError());
            }

            // Fresh ids are handed out below nextFreshID and never past ID_MASK, so every id
            // a save names, live or recycled, is below it, and it is at most ID_MASK.
            if (static_cast<uint64_t>(nextFreshID) > static_cast<uint64_t>(Entity::ID_MASK))
            {
                return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(SerializationError::CorruptedData);
            }

            // Bound recycledCount against the remaining buffer via the reader's
            // width-agnostic count-bound helper (recycledCount is a uint32_t on
            // disk; Serialize above writes it via writer.WriteCount32(
            // recycledEntries.size()), which refuses a count above UINT32_MAX). Each recycled entry's fixed on-disk
            // footprint is id(IDType) + nextVersion(VersionType), written
            // unconditionally per entry in the loop below.
            constexpr uint64_t kMinBytesPerRecycledEntry = sizeof(IDType) + sizeof(VersionType);
            if (reader.CountExceedsRemaining(recycledCount, kMinBytesPerRecycledEntry))
            {
                return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(SerializationError::CorruptedData);
            }

            // The list is read here, then copied into the id stack.
            if (!reader.ChargeLoad(LoadChargeOf(recycledCount, 2 * sizeof(EntityIDStack::RecycledEntry))))
            {
                return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(reader.GetError());
            }
            std::vector<EntityIDStack::RecycledEntry> recycledEntries;
            recycledEntries.reserve(recycledCount);

            for (uint32_t i = 0; i < recycledCount; ++i)
            {
                IDType id;
                VersionType nextVersion;
                reader(id);
                reader(nextVersion);

                // Reject a corrupted id before it can be handed back out by a
                // later Allocate() and flow into EntityTable::SetVersion /
                // GetOrCreateSegment: those compute segIdx = id >> shift and
                // index/resize m_segmentIndex by it, and Segment::ToLocal's
                // bounds check is only an ASTRA_ASSERT (compiled out in
                // Release/Dist). A legitimately-recycled id is always <
                // Entity::ID_MASK -- Allocate()/AllocateBatch() never hand out
                // ID_MASK itself, it's reserved as the "IDs exhausted"
                // sentinel -- so anything >= ID_MASK cannot come from a valid
                // save.
                if (id >= Entity::ID_MASK || id >= nextFreshID)
                {
                    return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(SerializationError::CorruptedData);
                }

                // Bound the segment index this id would create if it were ever
                // recycled back out and reached EntityTable::SetVersion /
                // GetOrCreateSegment (segIdx = id >> entitiesPerSegmentShift,
                // which then resizes m_segmentIndex to segIdx + 1). This loop
                // itself never touches EntityTable -- RestoreRecycledEntries
                // below only feeds the free-id stack -- but a corrupt id (or an
                // abnormally small-but-internally-consistent segment config, see
                // check (5) above) must not be allowed to re-enter circulation
                // only to explode the very next time it's handed out by
                // Allocate(). entitiesPerSegmentShift is already range-validated
                // above, so the shift itself is well-defined.
                if ((static_cast<uint64_t>(id) >> manager->m_config.tableConfig.entitiesPerSegmentShift) >= kMaxSegmentsOnLoad)
                {
                    return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(SerializationError::CorruptedData);
                }

                // A recycled nextVersion is what Allocate() hands back out.
                // NULL_VERSION (0) is IsValid()'s "dead" value and the
                // CommandBuffer placeholder encoding, and no valid save carries
                // it: Destroy recycles at 1..VERSION_MASK or retires the slot
                // (never recycled). Reject it before a version-0 handle exists.
                if (nextVersion == NULL_VERSION)
                {
                    return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(SerializationError::CorruptedData);
                }

                recycledEntries.push_back({id, nextVersion});
            }

            // Read table state
            uint32_t aliveCount;
            reader(aliveCount);

            if (reader.HasError())
            {
                return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(reader.GetError());
            }

            // Bound aliveCount against the remaining buffer using the same helper;
            // aliveCount is a uint32_t on disk (Serialize writes
            // writer.WriteCount32(m_table.AliveCount())) and each alive-entity
            // record's fixed on-disk footprint is id(IDType) + version(VersionType),
            // written unconditionally per entity in the loop below.
            constexpr uint64_t kMinBytesPerAliveEntity = sizeof(IDType) + sizeof(VersionType);
            if (reader.CountExceedsRemaining(aliveCount, kMinBytesPerAliveEntity))
            {
                return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(SerializationError::CorruptedData);
            }

            // Every live id restores its segment of records: entitiesPerSegment records,
            // however few of its ids are live. Ids one segment apart make each 8-byte entry
            // cost a whole segment, so each new segment is charged before SetVersion creates
            // it, along with the segment index entries up to it (doubled: the index may
            // reallocate while the old one still exists). The live count alone already
            // needs ceil(aliveCount / entitiesPerSegment) segments.
            const uint64_t segmentBytes = LoadChargeOf(manager->m_config.tableConfig.entitiesPerSegment, sizeof(EntityRecord));
            const uint64_t minSegments = (static_cast<uint64_t>(aliveCount) + manager->m_config.tableConfig.entitiesPerSegment - 1)
                / manager->m_config.tableConfig.entitiesPerSegment;
            if (!reader.CheckLoadFits(LoadChargeOf(minSegments, segmentBytes)))
            {
                return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(reader.GetError());
            }
            uint64_t indexedSegments = 0;

            // Recreate table with the restored configuration (not default)
            manager->m_table = EntityTable(manager->m_config.tableConfig);
            
            // Restore ID stack state
            manager->m_idStack.SetNextID(nextFreshID);
            manager->m_idStack.RestoreRecycledEntries(recycledEntries);
            
            // Read and restore alive entities
            for (uint32_t i = 0; i < aliveCount; ++i)
            {
                IDType id;
                VersionType version;
                reader(id);
                reader(version);
                
                if (reader.HasError())
                {
                    return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(reader.GetError());
                }

                // Reject before SetVersion(id, ...) resolves/creates a segment
                // and indexes into it -- see the recycled-entry check above
                // for why a legitimate id must be < Entity::ID_MASK. Without
                // this, a corrupted id near IDType max makes
                // Segment::Contains's `id < baseID + capacity` overflow-wrap,
                // firing Segment::ToLocal's ASTRA_ASSERT (an uncatchable abort
                // in Debug) or, if it happened to pass, driving an enormous
                // m_segmentIndex resize.
                if (id >= Entity::ID_MASK)
                {
                    return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(SerializationError::CorruptedData);
                }

                // Bound the segment index this id would create: a corrupt id (or
                // an abnormally small-but-internally-consistent segment config,
                // see check (5) above) must not drive m_segmentIndex.resize()
                // below to an unbounded size. A valid save allocates ids
                // densely, so segIdx stays tiny; this cap keeps the index
                // allocation bounded across every IDType width, without ever
                // rejecting a legitimate save (see kMaxSegmentsOnLoad's comment
                // above). entitiesPerSegmentShift is already range-validated
                // above, so the shift itself is well-defined.
                if ((static_cast<uint64_t>(id) >> manager->m_config.tableConfig.entitiesPerSegmentShift) >= kMaxSegmentsOnLoad)
                {
                    return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(SerializationError::CorruptedData);
                }

                // A save lists each live id once, at a live version. A repeated id or the
                // dead version would let entries drive a segment's live count back to zero,
                // and each such entry would run the table's release scan over every segment.
                // Refused, every entry raises the live count by one and none releases. A live
                // id at or past nextFreshID would be handed out again by Create().
                if (version == NULL_VERSION || id >= nextFreshID || manager->m_table.GetVersion(id) != NULL_VERSION)
                {
                    return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(SerializationError::CorruptedData);
                }

                if (!manager->m_table.GetRecord(id))
                {
                    const uint64_t segIdx = static_cast<uint64_t>(id) >> manager->m_config.tableConfig.entitiesPerSegmentShift;
                    const uint64_t newIndexEntries = segIdx + 1 > indexedSegments ? segIdx + 1 - indexedSegments : 0;
                    if (!reader.ChargeLoad(LoadChargeOf(newIndexEntries, 2 * sizeof(size_t), segmentBytes)))
                    {
                        return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(reader.GetError());
                    }
                    indexedSegments += newIndexEntries;
                }

                manager->m_table.SetVersion(id, version);
            }

            // Create() hands recycled ids out before fresh ones, so each must be free: not
            // live, and listed once. Otherwise Create() returns an id another entity holds.
            if (!RecycledIdsAreFree(reader, manager->m_table, recycledEntries))
            {
                return Result<std::unique_ptr<EntityManager>, SerializationError>::Err(
                    reader.HasError() ? reader.GetError() : SerializationError::CorruptedData);
            }

            return Result<std::unique_ptr<EntityManager>, SerializationError>::Ok(std::move(manager));
        }

    private:
        // True when no recycled id is live in `table` and none is listed twice. The repeat
        // check radix-sorts a copy of the ids, one pass per byte of the id width, so it is
        // linear in the list; the copy and its scratch buffer are charged to the load.
        static bool RecycledIdsAreFree(BinaryReader& reader, const EntityTable& table,
                                       const std::vector<EntityIDStack::RecycledEntry>& recycled)
        {
            for (const auto& entry : recycled)
            {
                if (table.GetVersion(entry.id) != NULL_VERSION)
                    return false;
            }
            if (recycled.size() < 2)
                return true;

            const uint64_t scratchBytes = LoadChargeOf(recycled.size(), 2 * sizeof(IDType));
            if (!reader.ChargeLoad(scratchBytes))
                return false;
            std::vector<IDType> ids(recycled.size()), sorted(recycled.size());
            for (size_t i = 0; i < recycled.size(); ++i)
                ids[i] = recycled[i].id;
            constexpr unsigned kIdBits = static_cast<unsigned>(std::bit_width(static_cast<uint64_t>(Entity::ID_MASK)));
            for (unsigned shift = 0; shift < kIdBits; shift += 8)
            {
                std::array<size_t, 257> start{};
                for (const IDType id : ids)
                    ++start[((static_cast<uint64_t>(id) >> shift) & 0xFF) + 1];
                for (size_t b = 1; b < start.size(); ++b)
                    start[b] += start[b - 1];
                for (const IDType id : ids)
                    sorted[start[(static_cast<uint64_t>(id) >> shift) & 0xFF]++] = id;
                ids.swap(sorted);
            }
            const bool unique = std::adjacent_find(ids.begin(), ids.end()) == ids.end();
            reader.ReleaseLoad(scratchBytes);
            return unique;
        }

        // The retire rule, shared by RecycleOrRetire and DestroyBatch's large
        // branch (which batches its recycles). Writes the next version to `next`,
        // or counts a retirement and returns true when the version is exhausted.
        bool RetireIfExhausted(VersionType currentVersion, VersionType& next) noexcept
        {
            next = Detail::NextEntityVersion<VersionType>(
                currentVersion, static_cast<VersionType>(Entity::VERSION_MASK), NULL_VERSION);
            if (next == NULL_VERSION) ASTRA_UNLIKELY
            {
                ++m_retiredCount;
                return true;
            }
            return false;
        }

        // The one recycle rule for every destroy path and Clear(). Recycle `id`
        // at its next version, or RETIRE it when the version is exhausted. A
        // retired id stays below m_nextID, dead in the table and on no free
        // list, so it is never handed out again. Save/Load reproduce that with
        // no format change.
        void RecycleOrRetire(IDType id, VersionType currentVersion) noexcept
        {
            VersionType nextVersion = NULL_VERSION;
            if (RetireIfExhausted(currentVersion, nextVersion)) ASTRA_UNLIKELY
            {
                return;
            }
            m_idStack.Recycle(id, nextVersion, true);   // preferLocal is ignored (LIFO)
        }

        EntityIDStack m_idStack;
        EntityTable m_table;
        Config m_config;
        std::size_t m_retiredCount = 0;
    };
}
