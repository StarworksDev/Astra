#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <ranges>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../Component/Component.hpp"
#include "../Component/ComponentRegistry.hpp"
#include "../Container/Bitmap.hpp"
#include "../Container/FlatMap.hpp"
#include "../Container/SmallVector.hpp"
#include "../Core/Tick.hpp"
#include "../Core/TypeID.hpp"
#include "../Entity/Entity.hpp"
#include "../Entity/EntityRecord.hpp"
#include "../Entity/EntityTable.hpp"
#include "../Serialization/BinaryReader.hpp"
#include "../Serialization/BinaryWriter.hpp"
#include "../Serialization/StorageMigration.hpp"
#include "Archetype.hpp"
#include "ArchetypeChunkPool.hpp"

namespace Astra
{
    template<typename... QueryArgs>
    class View;

    class ComponentStorage;

    class ArchetypeManager
    {
    public:
        explicit ArchetypeManager(std::shared_ptr<ComponentRegistry> registry,
                                  const ArchetypeChunkPool::Config& poolConfig = {},
                                  EntityTable* records = nullptr) :
            m_chunkPool(poolConfig),
            m_componentRegistry(registry),
            m_records(records)
        {
            ASTRA_ASSERT(registry, "ComponentRegistry must not be null");
            ASTRA_ASSERT(records, "EntityRecordTable must not be null");

            auto rootArchetype = std::make_unique<Archetype>(ComponentMask{});
            m_rootArchetype = rootArchetype.get();
            m_rootArchetype->m_chunkPool = &m_chunkPool;
            m_rootArchetype->SetTickSource(&m_tick);
            m_rootArchetype->Initialize({});

            ArchetypeEntry entry;
            entry.archetype = std::move(rootArchetype);
            entry.creationGeneration = 0;  // Root archetype is generation 0
            m_archetypes.push_back(std::move(entry));
        }

        template<Component... Components>
        void AddEntity(Entity entity)
        {
            if (!entity.IsValid()) ASTRA_UNLIKELY
                return;

            Archetype* archetype;
            if constexpr (sizeof...(Components) == 0)
            {
                archetype = m_rootArchetype;
            }
            else
            {
                archetype = GetOrCreateArchetype<Components...>();
            }
            
            CommitPlacement(entity, archetype, archetype->AddEntity(entity));
        }

        template<typename... Components>
            requires (Component<std::remove_cvref_t<Components>> && ...)
        void AddEntityWith(Entity entity, Components&&... components)
        {
            static_assert(sizeof...(Components) > 0, "AddEntityWith requires at least one component");

            if (!entity.IsValid()) ASTRA_UNLIKELY
                return;
            
            Archetype* archetype = GetOrCreateArchetype<std::decay_t<Components>...>();
            CommitPlacement(entity, archetype, archetype->AddEntityWith(entity, std::forward<Components>(components)...));
        }

        // Spec s7.1, for a creation pack that names a type this registry declares Universal:
        // the Table members that are NOT universal choose the archetype, decided at run time
        // (`mask`), and the entity is placed there in ONE placement. No root hop and no
        // per-member move, so no intermediate archetype is ever created (final review I1).
        // The caller has registered every id in `mask`. This form default-constructs every
        // column (the named-only create).
        void AddEntityByMask(Entity entity, const ComponentMask& mask)
        {
            if (!entity.IsValid()) ASTRA_UNLIKELY
                return;
            if (Archetype* archetype = ArchetypeForMask(mask)) ASTRA_LIKELY
                CommitPlacement(entity, archetype, archetype->AddEntity(entity));
        }

        // Batch twin: one batched placement of every entity. Precondition: every entity is
        // valid (freshly created by the Registry).
        void AddEntitiesByMask(std::span<const Entity> entities, const ComponentMask& mask)
        {
            if (entities.empty()) ASTRA_UNLIKELY
                return;
            if (Archetype* archetype = ArchetypeForMask(mask)) ASTRA_LIKELY
                CommitPlacements(entities, archetype, archetype->AddEntities(entities));
        }

        // Value form: the slot is allocated unconstructed, then `construct(chunk, index)`
        // must construct EVERY column of `mask` (the caller holds a value for each, and
        // routes its universal members elsewhere).
        template<typename Construct>
        void AddEntityByMaskWith(Entity entity, const ComponentMask& mask, Construct&& construct)
        {
            if (!entity.IsValid()) ASTRA_UNLIKELY
                return;
            Archetype* archetype = ArchetypeForMask(mask);
            if (!archetype) ASTRA_UNLIKELY
                return;
            const EntityLocation location = archetype->AllocateEntitySlot(entity);
            if (location.IsValid()) ASTRA_LIKELY
                construct(*archetype->GetChunks()[location.GetChunkIndex()], location.GetEntityIndex());
            CommitPlacement(entity, archetype, location);
        }

        template<Component... Components>
        void AddEntities(std::span<const Entity> entities)
        {
            size_t count = entities.size();
            if (count == 0) ASTRA_UNLIKELY
                return;

            SmallVector<Entity, 256> validStorage;
            bool anyInvalid = false;
            for (Entity e : entities)
            {
                if (!e.IsValid())
                {
                    anyInvalid = true;
                    break;
                }
            }
            if (anyInvalid) ASTRA_UNLIKELY
            {
                validStorage.reserve(entities.size());
                for (Entity e : entities)
                {
                    if (e.IsValid())
                    {
                        validStorage.push_back(e);
                    }
                }
                if (validStorage.empty())
                    return;
                entities = std::span<const Entity>(validStorage.data(), validStorage.size());
                count = entities.size();
            }

            Archetype* archetype;
            if constexpr (sizeof...(Components) == 0)
            {
                archetype = m_rootArchetype;
            }
            else
            {
                archetype = GetOrCreateArchetype<Components...>();
            }

            std::vector<EntityLocation> locations;
            if constexpr (sizeof...(Components) == 0)
            {
                locations = archetype->AddEntities(entities);
            }
            else
            {
                auto generator = [](size_t) { return std::make_tuple(Components{}...); };
                locations = archetype->AddEntitiesWith(entities, generator);
            }

            CommitPlacements(entities, archetype, locations);
        }

        template<Component... Components, std::invocable<size_t> Generator>
        void AddEntitiesWith(std::span<const Entity> entities, Generator&& generator)
        {
            size_t count = entities.size();
            if (count == 0) ASTRA_UNLIKELY
                return;

            Archetype* archetype = GetOrCreateArchetype<Components...>();
            std::vector<EntityLocation> locations = archetype->AddEntitiesWith(entities, std::forward<Generator>(generator));

            // See AddEntities: the shared record table is owned/sized by EntityManager.
            // Locations arrive in chunk-run order (Archetype fills one chunk fully before
            // the next), so the chunk pointer only changes at run boundaries: derive it
            // once per chunk and feed the 4-arg funnel, avoiding a per-entity
            // GetChunks()[...] re-derivation.
            const auto& chunks = archetype->GetChunks();
            size_t lastChunkIndex = SIZE_MAX;
            ArchetypeChunk* chunk = nullptr;
            for (size_t i = 0; i < locations.size(); ++i)
            {
                const size_t ci = locations[i].GetChunkIndex();
                if (ci != lastChunkIndex) ASTRA_UNLIKELY
                {
                    chunk = chunks[ci].get();
                    lastChunkIndex = ci;
                }
                EntityRecord* rec = m_records->GetOrCreateRecord(entities[i].GetID());
                SetRecordLocation(rec, archetype, chunk, locations[i]);   // NEVER assign rec->version
            }
        }

        void RemoveEntity(Entity entity)
        {
            EntityRecord* rec = m_records->GetRecord(entity.GetID());
            if (!rec || rec->version != entity.GetVersion() || !rec->archetype) ASTRA_UNLIKELY
                return;

            RemoveEntity(entity, rec);
        }

        // Record-taking variant: caller already validated the record. Same body as
        // RemoveEntity(Entity) minus the fetch/guard.
        void RemoveEntity(Entity entity, EntityRecord* rec)
        {
            ASTRA_ASSERT(rec && rec->version == entity.GetVersion() && rec->archetype,
                         "RemoveEntity(rec): caller must pass a validated record");
            Archetype* archetype = rec->archetype;
            EntityLocation oldLocation = rec->location;

            if (auto movedEntity = archetype->RemoveEntity(oldLocation)) ASTRA_LIKELY
            {
                // The swapped-in entity is guaranteed live and located.
                EntityRecord* movedRec = m_records->GetRecord(movedEntity->GetID());
                ASTRA_ASSERT(movedRec, "swap-moved entity must be live and located");
                SetRecordLocation(movedRec, archetype, oldLocation);
            }

            // Erase clears LOCATION ONLY -- EntityManager::Destroy owns the version.
            ClearRecordLocation(rec);
        }

        void RemoveEntities(std::span<Entity> entities)
        {
            if (entities.empty()) ASTRA_UNLIKELY
                return;

            FlatMap<Archetype*, SmallVector<std::pair<Entity, EntityLocation>, 8>> batches;

            for (Entity entity : entities)
            {
                EntityRecord* rec = m_records->GetRecord(entity.GetID());
                if (!rec || rec->version != entity.GetVersion() || !rec->archetype) ASTRA_UNLIKELY continue;

                batches[rec->archetype].emplace_back(entity, rec->location);
            }

            for (auto& [archetype, entityBatch] : batches)
            {
                SmallVector<EntityLocation, 8> locations;
                locations.reserve(entityBatch.size());
                for (const auto& [entity, location] : entityBatch)
                {
                    locations.push_back(location);
                }

                auto movedEntities = archetype->RemoveEntities(locations);

                for (const auto& [movedEntity, newEntityLocation] : movedEntities)
                {
                    if (EntityRecord* rec = m_records->GetRecord(movedEntity.GetID())) ASTRA_LIKELY
                    {
                        SetRecordLocation(rec, archetype, newEntityLocation);
                    }
                }

                for (const auto& [entity, _] : entityBatch)
                {
                    // Erase clears LOCATION ONLY -- versions belong to EntityManager.
                    if (EntityRecord* rec = m_records->GetRecord(entity.GetID())) ASTRA_LIKELY
                    {
                        ClearRecordLocation(rec);
                    }
                }
            }
        }

        ASTRA_NODISCARD const EntityRecord* GetEntityRecord(Entity entity) const
        {
            const EntityRecord* rec = m_records->GetRecord(entity.GetID());
            return (rec && rec->version == entity.GetVersion() && rec->archetype) ? rec : nullptr;
        }

        void SetEntityLocation(Entity entity, Archetype* archetype, EntityLocation location)
        {
            // Any caller may pass a null archetype / invalid location (a clear);
            // only resolve the cached chunk when the location is fully valid.
            ArchetypeChunk* chunk =
                (archetype && location.IsValid() &&
                 location.GetChunkIndex() < archetype->GetChunks().size())
                    ? archetype->GetChunks()[location.GetChunkIndex()].get()
                    : nullptr;
            m_records->SetRecord(entity.GetID(), archetype, chunk, location);   // archetype/chunk/location only
        }

        template<Component T, typename... Args>
        T* AddComponent(Entity entity, Args&&... args)
        {
            auto registry = m_componentRegistry.lock();
            if (!registry) ASTRA_UNLIKELY
                return nullptr;
            registry->RegisterComponent<T>();

            EntityRecord* rec = m_records->GetRecord(entity.GetID());
            if (!rec || rec->version != entity.GetVersion() || !rec->archetype) ASTRA_UNLIKELY
                return nullptr;

            EntityRecord& oldLoc = *rec;
            ComponentID componentId = TypeID<T>::Value();
            if (componentId >= MAX_COMPONENTS) ASTRA_UNLIKELY
                return nullptr;   // registration refused (ID-space exhausted): typed-path parity with the ByID guard

            if (oldLoc.archetype->GetMask().Test(componentId)) ASTRA_UNLIKELY
                return nullptr;
                
            Archetype* newArchetype = GetArchetypeWithAdded(oldLoc.archetype, componentId);
            EntityLocation newEntityLocation = MoveEntityWithComponent<T>(entity, oldLoc, newArchetype, std::forward<Args>(args)...);
            if (!newEntityLocation.IsValid()) ASTRA_UNLIKELY
            {
                return nullptr;
            }
            
            return newArchetype->GetComponent<T>(newEntityLocation);
        }

        template<Component T, typename... Args>
        void AddComponents(std::span<Entity> entities, Args&&... args)
        {
            if (entities.empty())
                return;

            auto registry = m_componentRegistry.lock();
            if (!registry) ASTRA_UNLIKELY
                return;
            registry->RegisterComponent<T>();
            ComponentID componentID = TypeID<T>::Value();
            if (componentID >= MAX_COMPONENTS) ASTRA_UNLIKELY
                return;   // registration refused (ID-space exhausted): typed-path parity with the ByID guard

            auto batches = GroupEntitiesByArchetype(entities,
                [componentID](Archetype* arch)
                {
                    return !arch->GetMask().Test(componentID);
                });

            // Process each archetype group
            for (auto& [srcArchetype, entityBatch] : batches)
            {
                if (entityBatch.empty())
                {
                    continue;
                }

                Archetype* dstArchetype = GetArchetypeWithAdded(srcArchetype, componentID);

                // Execute optimized batch move with component addition
                BatchMoveEntitiesWithComponent<T>(srcArchetype, dstArchetype, entityBatch, std::forward<Args>(args)...);
            }
        }

        template<Component T>
        bool RemoveComponent(Entity entity)
        {
            ComponentID componentId = TypeID<T>::Value();

            EntityRecord* rec = m_records->GetRecord(entity.GetID());
            if (!rec || rec->version != entity.GetVersion() || !rec->archetype) ASTRA_UNLIKELY
                return false;

            EntityRecord& oldLoc = *rec;

            if (!oldLoc.archetype->GetMask().Test(componentId)) ASTRA_UNLIKELY
                return false;

            Archetype* newArchetype = GetArchetypeWithRemoved(oldLoc.archetype, componentId);
            EntityLocation newEntityLocation = MoveEntity(entity, oldLoc, newArchetype);
            if (!newEntityLocation.IsValid()) ASTRA_UNLIKELY
            {
                return false;  // Critical: component destroyed but entity couldn't be moved
            }
            
            return true;
        }

        template<Component T>
        size_t RemoveComponents(std::span<Entity> entities)
        {
            if (entities.empty()) ASTRA_UNLIKELY
                return 0;

            ComponentID componentId = TypeID<T>::Value();

            auto batches = GroupEntitiesByArchetype(entities,
                [componentId](Archetype* arch)
                {
                    return arch->GetMask().Test(componentId);
                });

            size_t removedCount = 0;

            for (auto& [srcArchetype, entityBatch] : batches)
            {
                if (entityBatch.empty()) continue;

                Archetype* dstArchetype = GetArchetypeWithRemoved(srcArchetype, componentId);
                removedCount += BatchMoveEntitiesWithoutComponent(srcArchetype, dstArchetype, entityBatch);
            }

            return removedCount;
        }

        /**
         * Type-erased component addition for use by CommandBuffer.
         * Adds a component to an entity using the component ID and raw data pointer.
         * The component must already be registered in the ComponentRegistry.
         *
         * @param entity The entity to add the component to
         * @param componentId The ComponentID of the component to add
         * @param data Pointer to the source component data (will be copy-constructed)
         * @param dataSize Size of the component data (for validation)
         * @return true if component was added successfully, false otherwise
         */
        bool AddComponentByID(Entity entity, ComponentID componentId, const void* data, size_t dataSize)
        {
            auto registry = m_componentRegistry.lock();
            if (!registry) ASTRA_UNLIKELY
                return false;

            const ComponentDescriptor* desc = registry->GetComponentDescriptor(componentId);
            if (!desc) ASTRA_UNLIKELY
                return false;

            // Validate data size matches component size
            if (dataSize != desc->size && desc->size > 0) ASTRA_UNLIKELY
                return false;

            EntityRecord* rec = m_records->GetRecord(entity.GetID());
            if (!rec || rec->version != entity.GetVersion() || !rec->archetype) ASTRA_UNLIKELY
                return false;

            EntityRecord& oldLoc = *rec;

            // Check if entity already has this component
            if (oldLoc.archetype->GetMask().Test(componentId)) ASTRA_UNLIKELY
                return false;

            // Get or create the target archetype
            Archetype* newArchetype = GetArchetypeWithAdded(oldLoc.archetype, componentId);
            if (!newArchetype) ASTRA_UNLIKELY
                return false;

            // Move entity to new archetype with the new component
            EntityLocation newEntityLocation = MoveEntityWithComponentByID(entity, oldLoc, newArchetype, componentId, data, *desc);

            return newEntityLocation.IsValid();
        }

        /**
         * Type-erased batch component addition for use by CommandBuffer.
         * Adds a component to multiple entities using the component ID and raw data pointer.
         *
         * @param entities Span of entities to add the component to
         * @param componentId The ComponentID of the component to add
         * @param data Pointer to the source component data (will be copy-constructed to each entity)
         * @param dataSize Size of the component data (for validation)
         * @return Number of entities that successfully had the component added
         */
        size_t AddComponentsByID(std::span<Entity> entities, ComponentID componentId, const void* data, size_t dataSize)
        {
            if (entities.empty()) ASTRA_UNLIKELY
                return 0;

            // Use the simpler single-entity path to avoid complexity with batch moves
            // This is less efficient but more reliable
            size_t addedCount = 0;
            for (Entity entity : entities)
            {
                if (AddComponentByID(entity, componentId, data, dataSize))
                {
                    ++addedCount;
                }
            }

            return addedCount;
        }

        /**
         * Type-erased component removal for use by CommandBuffer.
         *
         * @param entity The entity to remove the component from
         * @param componentId The ComponentID of the component to remove
         * @return true if component was removed successfully, false otherwise
         */
        bool RemoveComponentByID(Entity entity, ComponentID componentId)
        {
            EntityRecord* rec = m_records->GetRecord(entity.GetID());
            if (!rec || rec->version != entity.GetVersion() || !rec->archetype) ASTRA_UNLIKELY
                return false;

            EntityRecord& oldLoc = *rec;

            // Check if entity has this component
            if (!oldLoc.archetype->GetMask().Test(componentId)) ASTRA_UNLIKELY
                return false;

            Archetype* newArchetype = GetArchetypeWithRemoved(oldLoc.archetype, componentId);
            EntityLocation newEntityLocation = MoveEntity(entity, oldLoc, newArchetype);

            return newEntityLocation.IsValid();
        }

        /**
         * Type-erased batch component removal for use by CommandBuffer.
         *
         * @param entities Span of entities to remove the component from
         * @param componentId The ComponentID of the component to remove
         * @return Number of entities that successfully had the component removed
         */
        size_t RemoveComponentsByID(std::span<Entity> entities, ComponentID componentId)
        {
            if (entities.empty()) ASTRA_UNLIKELY
                return 0;

            // Use the simpler single-entity path to avoid complexity with batch moves
            size_t removedCount = 0;
            for (Entity entity : entities)
            {
                if (RemoveComponentByID(entity, componentId))
                {
                    ++removedCount;
                }
            }

            return removedCount;
        }

        // The validated record for a typed COLUMN access (non-tag), or nullptr: live handle,
        // located, `id` in range, chunk present.
        ASTRA_NODISCARD ASTRA_FORCEINLINE EntityRecord* ColumnRecord(Entity entity, ComponentID id)
        {
            EntityRecord* rec = m_records->GetRecord(entity.GetID());
            if (!rec || rec->version != entity.GetVersion() || !rec->archetype) ASTRA_UNLIKELY
                return nullptr;

            // Load-bearing guard, not decoration: the old path's safety for
            // over-ceiling/collision-refused ids (INVALID_COMPONENT, Theme E) came
            // from Bitmap::Test's internal range check, which this fast path skips.
            // Without it, idToColumn[id] is an OOB read in Release. Register-only
            // compare -- zero memory traffic. Spec sec 4.4/4.5.
            if (id >= MAX_COMPONENTS) ASTRA_UNLIKELY
                return nullptr;

            // Defense-in-depth (Lever 1 final-review Minor #1): a record can hold
            // archetype != nullptr with chunk == nullptr only via SetEntityLocation
            // fed a degenerate location -- unreachable today, but the ByID sites
            // all guard, so the typed path matches them rather than null-deref.
            if (!rec->chunk) ASTRA_UNLIKELY
                return nullptr;

            ASTRA_ASSERT(rec->chunk ==
                         rec->archetype->GetChunks()[rec->location.GetChunkIndex()].get(),
                         "EntityRecord chunk/location desync");
            return rec;
        }

        template<Component T>
        ASTRA_NODISCARD T* GetComponent(Entity entity)
        {
            return GetComponentWithID<T>(entity, TypeID<T>::Value());
        }

        // The one body of the typed fetch. `id` MUST be TypeID<T>::Value(): a caller that
        // walks many entities (the Relations traversals) resolves it once instead of paying
        // the runtime TypeID lookup per entity. A tag ignores it (presence is the mask's).
        template<Component T>
        ASTRA_NODISCARD T* GetComponentWithID(Entity entity, ComponentID id)
        {
            if constexpr (std::is_empty_v<T>)
            {
                EntityRecord* rec = m_records->GetRecord(entity.GetID());
                if (!rec || rec->version != entity.GetVersion() || !rec->archetype) ASTRA_UNLIKELY
                    return nullptr;
                // Tags have no storage column (idToColumn == -1 whether present or not),
                // so presence MUST come from the archetype mask.
                return rec->archetype->GetComponent<T>(rec->location);
            }
            else
            {
                EntityRecord* rec = ColumnRecord(entity, id);
                if (!rec) ASTRA_UNLIKELY
                    return nullptr;
                return static_cast<T*>(rec->chunk->GetComponentPointer(id, rec->location.GetEntityIndex()));
            }
        }

        // Non-const component access IS a write for change detection (spec §3.3):
        // stamp T's column in the entity's chunk and, for a change-tracked T, mark
        // the entity's `changed` tick. Same validation and result as GetComponent<T>.
        // Par=true is for parallel workers that may share a chunk (Relations' dense
        // descendant range): the column-version stamp goes through the relaxed shared
        // store (RULINGS Task 28); the per-entity `changed` tick stays plain.
        template<Component T, bool Par = false>
        ASTRA_NODISCARD T* GetComponentMut(Entity entity)
        {
            return GetComponentMutWithID<T, Par>(entity, TypeID<T>::Value());
        }

        // GetComponentMut with the caller's resolved `id` (== TypeID<T>::Value()): ONE record
        // lookup, then the column, the pointer and the stamp all from that chunk.
        template<Component T, bool Par = false>
        ASTRA_NODISCARD T* GetComponentMutWithID(Entity entity, ComponentID id)
        {
            if constexpr (std::is_empty_v<T>)
            {
                return GetComponentWithID<T>(entity, id);   // a tag has no column to stamp
            }
            else
            {
                EntityRecord* rec = ColumnRecord(entity, id);
                if (!rec) ASTRA_UNLIKELY
                    return nullptr;
                const int col = rec->archetype->GetColumnMeta().idToColumn[id];
                if (col < 0) ASTRA_UNLIKELY
                    return nullptr;   // absent
                const size_t index = rec->location.GetEntityIndex();
                T* ptr = static_cast<T*>(rec->chunk->GetColumnPointer(static_cast<uint16_t>(col), index));
                rec->chunk->template StampColumn<Par>(col, m_tick);
                if constexpr (IsChangeTrackedV<T>)
                    rec->chunk->GetTicks(col)[index].changed = m_tick;
                return ptr;
            }
        }

        // Explicit "I wrote T on this entity" for raw-pointer code (Registry::Modified).
        // Returns false for a stale handle, an absent component, or a tag (no column).
        // Type-erased, so the per-entity mark is a runtime null test on the tick column.
        bool MarkWritten(Entity entity, ComponentID id)
        {
            const EntityRecord* rec = GetEntityRecord(entity);
            if (!rec || !rec->chunk || id >= MAX_COMPONENTS) ASTRA_UNLIKELY
                return false;
            const ArchetypeColumnMeta& cm = rec->archetype->GetColumnMeta();
            const int col = cm.idToColumn[id];
            if (col < 0 || cm.columns[col].stride == 0) ASTRA_UNLIKELY
                return false;   // absent, or a tag (an enableable tag's bit-only column holds no value)
            rec->chunk->StampColumn(col, m_tick);
            if (EntityTicks* t = rec->chunk->GetTicks(col))
                t[rec->location.GetEntityIndex()].changed = m_tick;
            return true;
        }

        template<Component T>
        ASTRA_NODISCARD bool HasComponent(Entity entity) const
        {
            return HasComponentWithID(entity, TypeID<T>::Value());
        }

        // HasComponent<T> with the caller's resolved `id` (== TypeID<T>::Value()).
        ASTRA_NODISCARD bool HasComponentWithID(Entity entity, ComponentID id) const
        {
            const EntityRecord* rec = m_records->GetRecord(entity.GetID());
            if (!rec || rec->version != entity.GetVersion() || !rec->archetype) ASTRA_UNLIKELY
                return false;
            return rec->archetype->HasComponent(id);
        }

        template<Component... Components>
        ASTRA_NODISCARD Archetype* FindArchetype() const
        {
            ComponentMask mask = MakeComponentMask<Components...>();
            return FindArchetype(mask);
        }

        ASTRA_NODISCARD Archetype* FindArchetype(const ComponentMask& mask) const
        {
            auto it = m_archetypeMap.Find(mask);
            if (it != m_archetypeMap.end())
            {
                return it->second;
            }
            return nullptr;
        }

        ASTRA_NODISCARD auto GetArchetypes()
        {
            return m_archetypes | std::views::transform([](auto& entry) { return entry.archetype.get(); });
        }

        ASTRA_NODISCARD size_t GetArchetypeCount() const
        {
            return m_archetypes.size();
        }

        ASTRA_NODISCARD size_t GetArchetypeMemoryUsage() const
        {
            size_t total = 0;
            for (const auto& entry : m_archetypes)
            {
                // Chunks of one archetype no longer share a byte size, so sum
                // each chunk's own footprint instead of chunkCount * chunkSize.
                for (const auto& chunk : entry.archetype->GetChunks())
                {
                    if (chunk) ASTRA_LIKELY
                        total += chunk->GetChunkBytes();
                }
                total += sizeof(Archetype) + sizeof(size_t) * MAX_COMPONENTS * 2;
            }
            return total;
        }

        ASTRA_NODISCARD ArchetypeChunkPool::Stats GetPoolStats() const
        {
            return m_chunkPool.GetStats();
        }

        ArchetypeChunkPool& GetChunkPool() { return m_chunkPool; }

        // The budget Registry::Load charges this manager's allocations to while it runs
        // (null: none): archetypes it creates and, through the pool, every chunk.
        void SetLoadBudget(LoadBudget* budget) noexcept
        {
            m_loadBudget = budget;
            m_chunkPool.SetLoadBudget(budget);
        }

        // Storage policies (spec 2026-10-01 s6): the owning Registry's ComponentStorage,
        // so View and Relations -- which hold only this manager -- reach sparse sets and
        // universal columns. Non-owning, exactly like m_records: never retain a manager
        // (or a View) past its Registry. Clear() keeps it (the storage is cleared in place).
        void SetComponentStorage(ComponentStorage* storage) noexcept { m_componentStorage = storage; }
        ASTRA_NODISCARD ComponentStorage* GetComponentStorage() const noexcept { return m_componentStorage; }

        // Monotonic count of archetype-SET changes: a new archetype being
        // created, or an empty archetype removed during defragmentation. This
        // does NOT count entity add/remove/destroy or component transitions that
        // stay within already-existing archetypes. Used as a best-effort Debug
        // tripwire by the built-in ParallelExecutor and for View cache
        // invalidation. Read-only; single-writer.
        ASTRA_NODISCARD uint32_t GetStructuralChangeCounter() const noexcept
        {
            return m_structuralChangeCounter.load(std::memory_order_acquire);
        }

        ASTRA_NODISCARD uint32_t GetSparseStructuralCounter() const noexcept
        {
            return m_sparseStructuralCounter.load(std::memory_order_acquire);
        }
        void BumpSparseStructuralCounter() noexcept
        {
            m_sparseStructuralCounter.fetch_add(1, std::memory_order_release);
        }

        // ---- Change-detection time (spec 2026-09-10 §3.1) ----
        // The one counter every stamp in this registry reads. Advanced by the
        // scheduler between system groups (SystemExecutor::BeginSystemGroup) or by
        // Registry::AdvanceTick for unscheduled use; NEVER advanced concurrently
        // with a running system (plain, non-atomic by contract). Starts at 1 so a
        // zero-initialised chunk/entity (tick 0 == "never") is older than any stamp.
        ASTRA_NODISCARD Tick CurrentTick() const noexcept { return m_tick; }
        Tick AdvanceTick() noexcept
        {
            if (++m_tick == 0) ASTRA_UNLIKELY
                m_tick = 1;   // skip "never" on wraparound
            return m_tick;
        }

        // Address of the change-detection counter, for stores that stamp outside a chunk
        // (ComponentStorage, spec 2026-10-01 s4). Stable for this manager's lifetime; a
        // Load builds a new manager, so the registry re-points its stores (LoadInternal).
        ASTRA_NODISCARD const Tick* TickSource() const noexcept { return &m_tick; }

        /**
         * Resets the manager to a freshly-constructed state IN PLACE: every
         * archetype (including the old root) is destroyed, the entity map,
         * archetype map, and edge-graph caches are emptied, and a brand-new
         * empty-mask root archetype is created and registered exactly as the
         * constructor does. The ComponentRegistry (weak_ptr) and the chunk
         * pool (and its configured chunk size) are left untouched so Clear()
         * keeps honoring the pool config the manager was constructed with.
         *
         * This is done in place - the ArchetypeManager object identity never
         * changes - so any View/Relations already holding a shared_ptr to
         * this manager keep pointing at a live, valid object instead of a
         * discarded one. Bumping both counters below signals those cached
         * views that everything changed AND that cached Archetype* pointers
         * are stale, so they fully re-collect (see View::EnsureArchetypes).
         */
        void Clear()
        {
            // The shared EntityRecord table is owned by EntityManager::Clear();
            // clearing it here would wipe the versions EntityManager owns. This
            // manager only resets its own archetypes/chunks. Cached transition
            // edges live inside each Archetype, so they are freed with them below.
            m_archetypeMap.Clear();
            m_archetypes.clear();  // destroys every archetype, incl. the old root

            auto rootArchetype = std::make_unique<Archetype>(ComponentMask{});
            m_rootArchetype = rootArchetype.get();
            m_rootArchetype->m_chunkPool = &m_chunkPool;
            m_rootArchetype->SetTickSource(&m_tick);
            m_rootArchetype->Initialize({});

            ArchetypeEntry entry;
            entry.archetype = std::move(rootArchetype);
            entry.creationGeneration = 0;  // Root archetype is generation 0
            m_archetypes.push_back(std::move(entry));

            m_generation = 1;  // matches the NSDMI a freshly constructed manager starts with

            m_structuralChangeCounter.fetch_add(1, std::memory_order_release);
            m_archetypeRemovalCounter.fetch_add(1, std::memory_order_release);
        }

        // Options for archetype defragmentation
        struct DefragmentOptions
        {
            size_t minArchetypesToKeep = 8;           // Keep at least this many archetypes
            size_t maxArchetypesToRemove = std::numeric_limits<size_t>::max();  // Max to remove in one call
            // Future: could add archetype merging threshold, reordering strategy, etc.
        };
        
        // Result of archetype defragmentation
        struct DefragmentResult
        {
            size_t emptyArchetypesRemoved = 0;
            size_t totalArchetypes = 0;
            // Future: could add merged archetypes count, reordered count, etc.
        };
        
        // Public defragmentation API - orchestrates archetype-level defragmentation
        // Overload instead of a default argument: gcc/clang reject a default argument
        // that needs DefragmentOptions' NSDMIs before the enclosing class is complete.
        DefragmentResult Defragment() { return Defragment(DefragmentOptions{}); }

        DefragmentResult Defragment(const DefragmentOptions& options)
        {
            DefragmentResult result;
            result.totalArchetypes = m_archetypes.size();
            
            // Currently only removes empty archetypes, but could be extended
            result.emptyArchetypesRemoved = CleanupEmptyArchetypes(options);
            
            return result;
        }
        
    private:
        // Remove empty archetypes based on options
        size_t CleanupEmptyArchetypes(const DefragmentOptions& options)
        {
            // Never remove root archetype
            if (m_archetypes.size() <= options.minArchetypesToKeep)
            {
                return 0;
            }
            
            // Identify candidates for removal
            SmallVector<size_t, 8> candidates;
            
            for (size_t i = 0; i < m_archetypes.size(); ++i)
            {
                const auto& entry = m_archetypes[i];
                
                // Skip root archetype
                if (entry.archetype.get() == m_rootArchetype)
                {
                    continue;
                }
                
                // Check if candidate for removal
                if (entry.archetype->GetEntityCount() == 0)
                {
                    candidates.push_back(i);
                }
            }
            
            // Ensure we keep minimum archetypes
            size_t maxCanRemove = m_archetypes.size() - options.minArchetypesToKeep;
            if (candidates.size() > maxCanRemove)
            {
                candidates.resize(maxCanRemove);
            }
            
            // Limit removals per call
            if (candidates.size() > options.maxArchetypesToRemove)
            {
                // Sort by creation generation (oldest first)
                std::partial_sort(
                    candidates.begin(),
                    candidates.begin() + options.maxArchetypesToRemove,
                    candidates.end(),
                    [this](size_t a, size_t b)
                    {
                        return m_archetypes[a].creationGeneration < m_archetypes[b].creationGeneration;
                    }
                );
                candidates.resize(options.maxArchetypesToRemove);
            }
            
            // Process removals: clean up references first, then batch remove
            size_t removed = candidates.size();
            
            // First pass: clean up all references
            for (size_t index : candidates)
            {
                ASTRA_ASSERT(index < m_archetypes.size(), "Invalid archetype index");
                Archetype* archetype = m_archetypes[index].archetype.get();

                // Remove from archetype map
                m_archetypeMap.Erase(archetype->GetMask());

                // Null any cached edge (in any surviving archetype) that points to
                // `archetype` before it is freed in the second pass below -- a
                // lingering edge would dangle (use-after-free). The doomed
                // archetype's OWN outgoing edges are freed with it when its
                // unique_ptr is reset, so only incoming edges need explicit nulling.
                for (auto& entry : m_archetypes)
                {
                    if (entry.archetype && entry.archetype.get() != archetype) ASTRA_LIKELY
                    {
                        entry.archetype->ClearEdgesTo(archetype);
                    }
                }
            }
            
            // Second pass: mark for removal by moving unique_ptr to release ownership
            // This ensures archetypes are destroyed before removal
            for (size_t index : candidates)
            {
                m_archetypes[index].archetype.reset();
            }
            
            // Third pass: batch remove all null entries in one go
            m_archetypes.erase(
                std::remove_if(m_archetypes.begin(), m_archetypes.end(),
                    [](const ArchetypeEntry& entry) { return !entry.archetype; }),
                m_archetypes.end()
            );

            if (removed > 0)
            {
                // Views cache raw Archetype*: signal both "something changed"
                // and "pointers may be stale" so they rebuild from scratch.
                m_structuralChangeCounter.fetch_add(1, std::memory_order_release);
                m_archetypeRemovalCounter.fetch_add(1, std::memory_order_release);
            }

            return removed;
        }
        
    public:
        void Serialize(BinaryWriter& writer) const
        {
            // Collect located entities (archetype != nullptr) up front so the count
            // written at the fixed metadata slot below matches exactly what the
            // entity-record loop emits. A record's stored version reconstructs the
            // full Entity handle that used to be the entity-map key.
            SmallVector<std::pair<Entity, EntityRecord>, 256> located;
            m_records->ForEachRecord([&](EntityTable::IDType id, const EntityRecord& rec)
            {
                if (rec.archetype)
                    located.push_back({ Entity(id, rec.version), rec });
            });

            // Write storage metadata
            writer.WriteCount32(m_archetypes.size());
            writer.WriteCount32(located.size());

            // Write each archetype, including the root (zero-component) archetype
            // at index 0 - its entities must round-trip through Save/Load just
            // like any other archetype's, or they become dangling entity-map
            // entries after Load (invisible to iteration, UB on later removal).
            for (size_t i = 0; i < m_archetypes.size(); ++i)
            {
                const auto& entry = m_archetypes[i];
                
                // Write archetype index for reference
                writer.WriteCount32(i);
                
                // Serialize the archetype
                entry.archetype->Serialize(writer);
                
                // Write metrics
                // Write entity count for validation
                writer(static_cast<uint64_t>(entry.archetype->GetEntityCount()));
            }
            
            // Write entity-to-archetype mappings
            for (const auto& [entity, rec] : located)
            {
                writer(entity);

                // Find archetype index
                uint32_t archetypeIndex = 0;
                for (size_t i = 0; i < m_archetypes.size(); ++i)
                {
                    if (m_archetypes[i].archetype.get() == rec.archetype)
                    {
                        archetypeIndex = static_cast<uint32_t>(i);
                        break;
                    }
                }

                writer(archetypeIndex);
                writer(rec.location.chunkIndex);
                writer(rec.location.entityIndex);
            }
        }

        bool Deserialize(BinaryReader& reader, const StorageLoadHooks* hooks = nullptr)
        {
            // Clear existing archetypes (except root)
            while (m_archetypes.size() > 1)
            {
                m_archetypes.pop_back();
            }
            m_archetypeMap.Clear();

            // Every non-root archetype was just freed, so the surviving root's cached
            // transition edges are all dangling -- null them before anything can follow one.
            // (v3 replaces index 0 below, making this a no-op there; v2 and earlier carry
            // the root over unchanged, where this is the actual fix for a latent UAF: a
            // post-load root AddComponent/RemoveComponent would otherwise follow a stale
            // edge into freed memory.) Only index 0 (the root) survives as a reused object;
            // every other archetype is re-created fresh below with null edges.
            if (!m_archetypes.empty() && m_archetypes[0].archetype)
                m_archetypes[0].archetype->ClearAllEdges();
            // Do NOT clear the shared record table: EntityManager::Deserialize has
            // already restored versions (and created the segments) into it; this
            // pass only writes archetype/location back into those same slots.

            // Read storage metadata
            uint32_t archetypeCount, entityCount;
            reader(archetypeCount)(entityCount);

            if (reader.HasError())
                return false;

            // Bound archetypeCount against the remaining buffer via the reader's
            // width-agnostic count-bound helper (archetypeCount is a uint32_t on
            // disk; Serialize above writes it via writer.WriteCount32(
            // m_archetypes.size()), which refuses a count above UINT32_MAX). Each archetype record's guaranteed fixed
            // prefix: a uint32_t index, the mask words (records older than
            // kArchetypeCountRecordVersion only), Archetype::Serialize's own
            // unconditional fixed fields (entityCount, entitiesPerChunk, chunkCount,
            // descriptorCount), and the trailing per-archetype entityCount written
            // after it; the chunks/descriptors themselves are variable-length.
            const bool legacyRecords = reader.GetVersion() < kArchetypeCountRecordVersion;
            const uint64_t legacyMaskBytes = legacyRecords ? kLegacyArchiveMaskWords * sizeof(uint64_t) : 0;

            // Every refusal of the archetype records is logged with the archive's version
            // (nothing read from the file goes into the message). A legacy record holds
            // the saving build's whole component mask, so its size follows that build's
            // component ceiling, which this build only knows from
            // ASTRA_LEGACY_ARCHIVE_MASK_WORDS; for those the log names the macro, since a
            // mis-set macro otherwise looks exactly like a corrupt file.
            const auto refuseRecords = [&reader, legacyRecords]
            {
                if (reader.LoadLimitExceeded())
                    return false;   // not a parse failure: Registry::Load logs the limit
                if (!legacyRecords)
                {
                    const std::string msg = "Astra: an archetype record of this format-v"
                        + std::to_string(reader.GetVersion())
                        + " archive does not parse; the archive is corrupt or was not written by a compatible build.";
                    ASTRA_LOG_ERROR(msg);
                }
                else
                {
                    const std::string msg = "Astra: an archetype record of this format-v"
                        + std::to_string(reader.GetVersion())
                        + " archive does not parse. Records older than format v"
                        + std::to_string(kArchetypeCountRecordVersion)
                        + " start with the saving build's component mask in ASTRA_LEGACY_ARCHIVE_MASK_WORDS"
                          " 64-bit words; this build reads "
                        + std::to_string(kLegacyArchiveMaskWords)
                        + ". If the archive came from a build with a different component ceiling, define"
                          " ASTRA_LEGACY_ARCHIVE_MASK_WORDS as that ceiling / 64; otherwise the archive is corrupt.";
                    ASTRA_LOG_ERROR(msg);
                }
                return false;
            };
            const uint64_t minBytesPerArchetype =
                sizeof(uint32_t) +                                        // archetype index
                legacyMaskBytes +                                         // mask (older records)
                sizeof(uint64_t) + sizeof(uint64_t) +                     // entityCount, entitiesPerChunk
                sizeof(uint32_t) + sizeof(uint32_t) +                     // chunkCount, descriptorCount
                sizeof(uint64_t);                                         // trailing per-archetype entity count
            if (reader.CountExceedsRemaining(archetypeCount, minBytesPerArchetype))
                return refuseRecords();

            // Same bound for entityCount, sized to an entity-map record's fixed
            // on-disk fields: entity + archetypeIndex(4) + chunkIndex(4) +
            // entityIndex(4), all written unconditionally per entity below.
            constexpr uint64_t kMinBytesPerEntityRecord = sizeof(Entity) + sizeof(uint32_t) * 3;
            if (reader.CountExceedsRemaining(entityCount, kMinBytesPerEntityRecord))
                return false;

            // Every record builds an Archetype, several kilobytes before it holds anything,
            // from a record as small as 36 bytes: the declared count is charged against the
            // load's archetype and byte caps before any is built. (A v2 archive declares the
            // root it does not write, so its count is the archetypes it can create too.)
            if (!reader.ChargeLoadArchetypes(archetypeCount, kArchetypeLoadBytes))
                return false;

            // Reserve space (archetypes only; the shared record table's sizing is
            // owned by EntityManager, which already restored/sized it above).
            m_archetypes.reserve(archetypeCount);

            // Get all registered component descriptors
            std::vector<ComponentDescriptor> registryDescriptors;
            auto registry = m_componentRegistry.lock();
            if (!registry) ASTRA_UNLIKELY
                return false;  // Registry destroyed
            registry->GetAllDescriptors(registryDescriptors);
            
            // Read each archetype, including the root (zero-component) archetype
            // written at index 0 (format v3+). The constructor already created a
            // fresh, empty root archetype (m_archetypes[0], pointed to by
            // m_rootArchetype) before Deserialize ran, so index 0 must repopulate
            // that EXISTING entry in place rather than push a second root -
            // m_rootArchetype and m_archetypeMap must keep referring to exactly
            // one root archetype.
            //
            // Version gate: archives written before v3 (format v2 and earlier)
            // do not contain a root-archetype record at all - their archetypeCount
            // covers only the non-root archetypes starting at index 1. Starting
            // the read loop at 1 for those archives reproduces the pre-v3 reader
            // exactly (root stays empty, same as when it was written), instead of
            // misreading the first non-root record's bytes as a root record.
            const uint32_t firstArchetypeIndex = (reader.GetVersion() >= 3) ? 0u : 1u;
            // v2 archives carry no root record, so index 0 is never re-read and the
            // m_archetypeMap.Clear() above left the surviving root unmapped. Re-map it
            // so the duplicate check below (and later empty-mask lookups) see it.
            if (firstArchetypeIndex == 1 && m_rootArchetype)
                m_archetypeMap[m_rootArchetype->GetMask()] = m_rootArchetype;
            std::vector<Archetype*> duplicates;   // s8.3 collapsed masks, merged below
            for (uint32_t i = firstArchetypeIndex; i < archetypeCount; ++i)
            {
                // The on-disk archetype index isn't otherwise used by this loop
                // (i drives it, and the root-vs-non-root branch below keys off
                // i == 0) -- read it only to stay in sync with the wire format
                // Archetype::Serialize's caller writes it against.
                uint32_t index;
                reader(index);

                // Deserialize the archetype
                auto archetypeResult = Archetype::Deserialize(reader, registryDescriptors, &m_chunkPool, &m_tick, hooks);
                if (archetypeResult.IsErr() || reader.HasError())
                {
                    return refuseRecords();
                }
                auto archetype = std::move(*archetypeResult.GetValue());

                // Read metrics
                // Read entity count for validation
                uint64_t entityCount;
                reader(entityCount);
                // S1 (2026-09-11): this count was read and discarded. It must agree
                // with the archetype just rebuilt (whose own count is now the chunk
                // sum, verified in Archetype::Deserialize); refuse the load otherwise.
                if (reader.HasError() || entityCount != archetype->GetEntityCount()) ASTRA_UNLIKELY
                {
                    return refuseRecords();
                }

                if (i == 0)
                {
                    // Record 0 is the root: the zero-component archetype every plain
                    // CreateEntity() is placed in. A root holding a component would
                    // hand it to every entity created after the load.
                    if (archetype->GetMask().Any()) ASTRA_UNLIKELY
                        return false;

                    // Repopulate the pre-existing root archetype entry instead of
                    // appending a new one.
                    m_archetypes[0].archetype = std::move(archetype);
                    m_rootArchetype = m_archetypes[0].archetype.get();
                    m_archetypeMap[m_rootArchetype->GetMask()] = m_rootArchetype;
                }
                else
                {
                    // Add to storage
                    ArchetypeEntry entry;
                    entry.archetype = std::move(archetype);
                    // s8.3: diverting a column out of an archived archetype can make
                    // its mask equal an earlier one's (or the root's). The map keeps
                    // the first; the duplicate is merged into it once every record
                    // is located (below).
                    if (m_archetypeMap.Find(entry.archetype->GetMask()) != m_archetypeMap.end())
                        duplicates.push_back(entry.archetype.get());
                    else
                        m_archetypeMap[entry.archetype->GetMask()] = entry.archetype.get();
                    m_archetypes.push_back(std::move(entry));
                }
            }
            
            // Read entity-to-archetype mappings
            for (uint32_t i = 0; i < entityCount; ++i)
            {
                Entity entity;
                uint32_t archetypeIndex;
                uint32_t chunkIndex;
                uint32_t entityIndex;
                
                reader(entity)(archetypeIndex)(chunkIndex)(entityIndex);

                if (reader.HasError())
                    return false;

                // By this point every archetype (and its chunks) from the loop
                // above already exists, so chunkIndex/entityIndex can be validated
                // against the real chunk layout instead of stored raw - a corrupt
                // index here would otherwise make a later GetComponent/iteration
                // index a chunk or slot out of bounds (OOB read/write). A bad
                // archetypeIndex used to be silently skipped; now it fails the
                // whole load like any other corrupted record.
                if (archetypeIndex >= m_archetypes.size())
                    return false;

                Archetype* arch = m_archetypes[archetypeIndex].archetype.get();
                if (chunkIndex >= arch->GetChunkCount() ||
                    entityIndex >= arch->GetChunkEntityCount(chunkIndex))
                    return false;

                // Wire entity ids are untrusted. EntityManager::Deserialize restored every
                // live entity's segment+version BEFORE this runs (see the invariant note
                // above), so a legitimate mapping's record must already exist AND carry the
                // same version. GetRecord is non-creating and allocation-free for ANY id --
                // GetSegment bounds-checks segIdx against the existing segment index
                // (EntityTable.hpp:577) -- so a crafted huge id (the 64-bit unbounded-resize
                // DoS) and a mapping to a dead/never-restored entity both fail the load
                // instead of allocating or silently corrupting (2026-07-27 review P0).
                EntityRecord* rec = m_records->GetRecord(entity.GetID());
                if (!rec || rec->version == 0 || rec->version != entity.GetVersion())
                    return false;

                // A row names the entity its slot holds (the map is checked against
                // the chunks as a whole after the loop).
                if (arch->GetChunks()[chunkIndex]->GetEntities()[entityIndex] != entity)
                    return false;
                SetRecordLocation(rec, arch, EntityLocation::Create(chunkIndex, entityIndex));
            }

            if (reader.HasError())
                return false;

            // The map must match the archive's chunk slots one to one: as many rows as
            // occupied slots, and every slot's entity located at that slot. Two rows on
            // one slot leave another slot unnamed, and an entity stored in two slots
            // can be located at only one; either way a slot is left that no record
            // points at, and the next move or destroy of its entity follows a null
            // record or underflows the chunk's count. A v2 archive has no root record:
            // the surviving root is not part of it.
            uint64_t occupiedSlots = 0;
            for (size_t a = firstArchetypeIndex; a < m_archetypes.size(); ++a)
                occupiedSlots += m_archetypes[a].archetype->GetEntityCount();
            if (occupiedSlots != entityCount)
                return false;
            for (size_t a = firstArchetypeIndex; a < m_archetypes.size(); ++a)
            {
                const Archetype* arch = m_archetypes[a].archetype.get();
                const auto& chunks = arch->GetChunks();
                for (size_t c = 0; c < chunks.size(); ++c)
                {
                    const auto& entities = chunks[c]->GetEntities();
                    for (size_t slot = 0; slot < chunks[c]->GetCount(); ++slot)
                    {
                        const EntityRecord* rec = m_records->GetRecord(entities[slot].GetID());
                        if (!rec || rec->version != entities[slot].GetVersion() || rec->archetype != arch ||
                            rec->location.chunkIndex != c || rec->location.entityIndex != slot)
                            return false;
                    }
                }
            }
            return duplicates.empty() || MergeDuplicateArchetypes(duplicates);
        }

        // Load-only (spec s8.3 bullet 2): moves values archived Sparse/Universal into
        // the Table columns this registry uses for them. Entities are grouped by
        // (source archetype, set of staged components); each group makes ONE batched
        // move per (source, destination) pair into source-mask | staged-mask, so no
        // intermediate archetype is ever created, and the staged values are
        // move-constructed into the new columns in the move's post-op. A staged
        // component the entity already holds as a Table column, or a stale entity,
        // refuses the load. Clears `staged` on success.
        //
        // The groups come from sorting: every structure here is sorted or scanned, never
        // searched per entity, so the work is O(n log n) in the staged values however many
        // groups the archive makes. Groups run in (source mask, staged mask) order, which
        // depends only on the archive, so a load builds the same registry every time. The
        // scratch buffers grow with the staged values and are charged to the load.
        bool ApplyMigratedTableComponents(std::vector<StagedTableColumn>& staged)
        {
            if (staged.empty())
                return true;

            struct Item { Entity entity; uint32_t column; uint32_t element; };
            using MaskWords = std::array<ComponentMask::Word, ComponentMask::WORD_COUNT>;
            struct Run { Entity entity; Archetype* src; MaskWords added; };
            using BatchEntry = std::pair<Entity, EntityLocation>;
            const auto wordsOf = [](const ComponentMask& mask)
            {
                MaskWords words;
                std::memcpy(words.data(), mask.Data(), sizeof(words));
                return words;
            };

            size_t stagedValues = 0;
            for (const StagedTableColumn& column : staged)
                stagedValues += column.Size();
            // Per staged value at most: its item, its entity's run, the move batch (which
            // may double as it grows), and the batch move's own entity and location arrays.
            const uint64_t scratchBytes = LoadChargeOf(stagedValues,
                sizeof(Item) + sizeof(Run) + 2 * sizeof(BatchEntry) + sizeof(Entity) + 3 * sizeof(EntityLocation));
            if (m_loadBudget && !m_loadBudget->ChargeBytes(scratchBytes))
                return false;
            struct ScratchCharge
            {
                LoadBudget* budget;
                uint64_t bytes;
                ~ScratchCharge() { if (budget) budget->ReleaseBytes(bytes); }
            };
            const ScratchCharge scratch{m_loadBudget, scratchBytes};

            std::vector<Item> items;
            items.reserve(stagedValues);
            for (size_t c = 0; c < staged.size(); ++c)
                for (size_t i = 0; i < staged[c].Size(); ++i)
                    items.push_back(Item{staged[c].EntityAt(i), static_cast<uint32_t>(c), static_cast<uint32_t>(i)});
            std::sort(items.begin(), items.end(), [](const Item& a, const Item& b)
            {
                return a.entity.GetID() != b.entity.GetID() ? a.entity.GetID() < b.entity.GetID() : a.column < b.column;
            });

            // One run per entity: where it lives now and the components staged for it.
            std::vector<Run> runs;
            runs.reserve(stagedValues);
            for (size_t b = 0; b < items.size();)
            {
                size_t e = b;
                while (e < items.size() && items[e].entity == items[b].entity) ++e;
                const Entity entity = items[b].entity;
                EntityRecord* rec = m_records->GetRecord(entity.GetID());
                if (!rec || rec->version != entity.GetVersion() || !rec->archetype)
                    return false;

                ComponentMask added;
                for (size_t k = b; k < e; ++k)
                {
                    const ComponentID id = staged[items[k].column].Descriptor().id;
                    if (rec->archetype->GetMask().Test(id) || added.Test(id))
                        return false;
                    added.Set(id);
                }
                runs.push_back(Run{entity, rec->archetype, wordsOf(added)});
                b = e;
            }
            std::sort(runs.begin(), runs.end(), [&](const Run& a, const Run& b)
            {
                if (a.src != b.src)
                {
                    const MaskWords srcA = wordsOf(a.src->GetMask());
                    const MaskWords srcB = wordsOf(b.src->GetMask());
                    if (srcA != srcB)
                        return srcA < srcB;
                }
                if (a.added != b.added)
                    return a.added < b.added;
                return a.entity.GetID() < b.entity.GetID();
            });

            // The staged values of `entity`: its run of `items`, found by binary search.
            const auto itemsOf = [&items](Entity entity)
            {
                const auto first = std::lower_bound(items.begin(), items.end(), entity.GetID(),
                    [](const Item& item, auto id) { return item.entity.GetID() < id; });
                auto last = first;
                while (last != items.end() && last->entity == entity) ++last;
                return std::pair<size_t, size_t>{static_cast<size_t>(first - items.begin()), static_cast<size_t>(last - items.begin())};
            };

            SmallVector<BatchEntry, 8> batch;
            for (size_t g = 0; g < runs.size();)
            {
                size_t groupEnd = g;
                while (groupEnd < runs.size() && runs[groupEnd].src == runs[g].src && runs[groupEnd].added == runs[g].added)
                    ++groupEnd;
                Archetype* const src = runs[g].src;
                ComponentMask added;
                std::memcpy(added.Data(), runs[g].added.data(), sizeof(MaskWords));

                // An earlier group's swap-removes may have moved these entities
                // inside the shared source archetype: read locations from the records now.
                batch.clear();
                for (size_t r = g; r < groupEnd; ++r)
                    batch.emplace_back(runs[r].entity, m_records->GetRecord(runs[r].entity.GetID())->location);
                g = groupEnd;

                // A destination this load has not seen is a new archetype: charged to the
                // load's caps like the archive's own records.
                const ComponentMask dstMask = src->GetMask() | added;
                if (m_loadBudget && m_archetypeMap.Find(dstMask) == m_archetypeMap.end()
                    && !m_loadBudget->ChargeArchetypes(1, kArchetypeLoadBytes))
                    return false;
                Archetype* dst = GetOrCreateArchetypeByMask(dstMask);
                if (!dst)
                    return false;

                const size_t moved = BatchMoveEntitiesInternal(src, dst, batch,
                    [&](Archetype* d, const std::vector<EntityLocation>& locations)
                    {
                        // BatchMoveEntitiesInternal sorted batch in place before
                        // the move, so locations[i] belongs to batch[i].
                        const ArchetypeColumnMeta& meta = d->GetColumnMeta();
                        for (size_t i = 0; i < locations.size(); ++i)
                        {
                            auto [chunk, index] = d->ResolveLocation(locations[i]);
                            const auto [begin, end] = itemsOf(batch[i].first);
                            for (size_t k = begin; k < end; ++k)
                            {
                                StagedTableColumn& column = staged[items[k].column];
                                const ComponentDescriptor& desc = column.Descriptor();
                                if (desc.size > 0)
                                    column.MoveOut(items[k].element, chunk->GetComponentPointer(desc.id, index));
                                const int c = meta.idToColumn[desc.id];
                                if (c >= 0 && column.IsDisabled(items[k].element))
                                    chunk->SetDisabled(c, index, true);
                            }
                        }
                    });
                if (moved != batch.size())
                    return false;
            }

            staged.clear();
            m_structuralChangeCounter.fetch_add(1, std::memory_order_release);
            return true;
        }

    private:
        struct ArchetypeEntry
        {
            std::unique_ptr<Archetype> archetype;
            uint32_t creationGeneration = 0;  // Generation when this archetype was created
        };

        // Records a fresh placement (create paths). Force-inlined so the typed AddEntity /
        // AddEntityWith keep their pre-helper code.
        ASTRA_FORCEINLINE void CommitPlacement(Entity entity, Archetype* archetype, EntityLocation location)
        {
            if (!location.IsValid()) ASTRA_UNLIKELY
            {
                return;
            }

            EntityRecord* rec = m_records->GetOrCreateRecord(entity.GetID());
            SetRecordLocation(rec, archetype, location);   // NEVER assign rec->version
        }

        // Batch twin. No table sizing here: the shared record table is owned and pre-sized
        // by EntityManager (these entities were already Created), and segments are created
        // on demand by GetOrCreateRecord.
        ASTRA_FORCEINLINE void CommitPlacements(std::span<const Entity> entities, Archetype* archetype, const std::vector<EntityLocation>& locations)
        {
            for (size_t i = 0; i < locations.size(); ++i)
            {
                EntityRecord* rec = m_records->GetOrCreateRecord(entities[i].GetID());
                SetRecordLocation(rec, archetype, locations[i]);   // NEVER assign rec->version
            }
        }

        // The archetype of a run-time Table mask: the root for the empty mask (the root is
        // not always in the mask map), else find-or-create without edges.
        Archetype* ArchetypeForMask(const ComponentMask& mask)
        {
            return mask.Any() ? GetOrCreateArchetypeByMask(mask) : m_rootArchetype;
        }

        template<Component... Components>
        ASTRA_NODISCARD Archetype* GetOrCreateArchetype()
        {
            auto registry = m_componentRegistry.lock();
            if (!registry) ASTRA_UNLIKELY
                return nullptr;
            (registry->RegisterComponent<Components>(), ...);
            ComponentMask mask = MakeComponentMask<Components...>();
            
            auto it = m_archetypeMap.Find(mask);
            if (it != m_archetypeMap.end()) ASTRA_LIKELY
            {
                return it->second;
            }

            return CreateArchetype(mask, *registry);
        }

        // The one archetype-creation body (cold path): builds, registers in the mask
        // map and the archetype list, and bumps the structural counter. Shared by
        // GetOrCreateArchetype, GetArchetypeWithModified and GetOrCreateArchetypeByMask.
        Archetype* CreateArchetype(const ComponentMask& mask, ComponentRegistry& registry)
        {
            auto archetype = std::make_unique<Archetype>(mask);
            Archetype* ptr = archetype.get();
            ptr->m_chunkPool = &m_chunkPool;
            ptr->SetTickSource(&m_tick);

            std::vector<ComponentDescriptor> componentDescriptors;

            for (ComponentID id = 0; id < MAX_COMPONENTS; ++id)
            {
                if (mask.Test(id)) ASTRA_UNLIKELY
                {
                    if (const auto* desc = registry.GetComponentDescriptor(id)) ASTRA_LIKELY
                    {
                        componentDescriptors.push_back(*desc);
                    }
                }
            }

            // Always initialize archetype, even with empty component list
            ptr->Initialize(componentDescriptors);
            m_archetypeMap[mask] = ptr;

            ArchetypeEntry entry;
            entry.archetype = std::move(archetype);
            entry.creationGeneration = ++m_generation;
            m_archetypes.push_back(std::move(entry));

            m_structuralChangeCounter.fetch_add(1, std::memory_order_release);

            return ptr;
        }

        // Find-or-create for an arbitrary mask (load-time staging, s8.3). Creates no
        // edges; the single-component edge paths stay untouched (S4).
        Archetype* GetOrCreateArchetypeByMask(const ComponentMask& mask)
        {
            auto it = m_archetypeMap.Find(mask);
            if (it != m_archetypeMap.end())
                return it->second;
            auto registry = m_componentRegistry.lock();
            if (!registry) ASTRA_UNLIKELY
                return nullptr;
            return CreateArchetype(mask, *registry);
        }

        template<typename GetEdgeFunc, typename SetEdgeFunc, typename MaskOp>
        Archetype* GetArchetypeWithModified(Archetype* from, ComponentID componentId, GetEdgeFunc&& getEdge, SetEdgeFunc&& setEdge, MaskOp&& maskOp)
        {
            if (Archetype* target = getEdge(from, componentId)) ASTRA_LIKELY
            {
                return target;
            }

            ComponentMask newMask = from->GetMask();
            maskOp(newMask, componentId);

            auto it = m_archetypeMap.Find(newMask);
            if (it != m_archetypeMap.end()) ASTRA_LIKELY
            {
                Archetype* to = it->second;
                setEdge(from, componentId, to);
                return to;
            }
            
            auto registry = m_componentRegistry.lock();
            if (!registry) ASTRA_UNLIKELY
            {
                return nullptr;
            }
            
            Archetype* to = CreateArchetype(newMask, *registry);

            // Cache edge on the source archetype (per-archetype array-indexed edge).
            setEdge(from, componentId, to);

            return to;
        }

        Archetype* GetArchetypeWithAdded(Archetype* from, ComponentID componentId)
        {
            return GetArchetypeWithModified(from, componentId,
                [](Archetype* f, ComponentID id) { return f->GetAddEdge(id); },
                [](Archetype* f, ComponentID id, Archetype* to) { f->SetAddEdge(id, to); },
                [](ComponentMask& mask, ComponentID id) { mask.Set(id); });
        }

        Archetype* GetArchetypeWithRemoved(Archetype* from, ComponentID componentId)
        {
            return GetArchetypeWithModified(from, componentId,
                [](Archetype* f, ComponentID id) { return f->GetRemoveEdge(id); },
                [](Archetype* f, ComponentID id, Archetype* to) { f->SetRemoveEdge(id, to); },
                [](ComponentMask& mask, ComponentID id) { mask.Reset(id); });
        }

        ASTRA_NODISCARD std::vector<Archetype*> GetArchetypesSince(uint32_t sinceGeneration) const
        {
            std::vector<Archetype*> result;
            for (const auto& entry : m_archetypes)
            {
                if (entry.creationGeneration > sinceGeneration)
                {
                    result.push_back(entry.archetype.get());
                }
            }
            return result;
        }

        template<typename MoveFunc>
        EntityLocation MoveEntityInternal(Entity entity, EntityRecord& oldLoc, Archetype* newArchetype, MoveFunc&& moveFunc)
        {
            EntityLocation newEntityLocation = newArchetype->AllocateEntitySlot(entity);
            if (!newEntityLocation.IsValid()) ASTRA_UNLIKELY
            {
                return newEntityLocation;
            }
            
            if (oldLoc.archetype->IsInitialized() && newArchetype->IsInitialized()) ASTRA_LIKELY
            {
                moveFunc(newEntityLocation, newArchetype);
            }
            
            // Capture the OLD archetype before oldLoc is reassigned: the swap-moved
            // entity stays in it, so its chunk must resolve against srcArchetype.
            Archetype* srcArchetype = oldLoc.archetype;
            if (auto movedEntity = srcArchetype->RemoveEntity(oldLoc.location)) ASTRA_LIKELY
            {
                EntityRecord* movedRec = m_records->GetRecord(movedEntity->GetID());
                ASTRA_ASSERT(movedRec, "swap-moved entity must be live and located");
                SetRecordLocation(movedRec, srcArchetype, oldLoc.location);
            }

            // oldLoc aliases the shared record for `entity`; writing it here IS the
            // record update (archetype/chunk/location only -- never version). Runs
            // AFTER the movedRec fixup, which resolves against the OLD archetype.
            SetRecordLocation(&oldLoc, newArchetype, newEntityLocation);

            return newEntityLocation;
        }

        EntityLocation MoveEntity(Entity entity, EntityRecord& oldLoc, Archetype* newArchetype)
        {
            return MoveEntityInternal(entity, oldLoc, newArchetype, [&](EntityLocation newLoc, Archetype* newArch)
            {
                newArch->MoveEntityFrom(newLoc, *oldLoc.archetype, oldLoc.location);
            });
        }

        template<Component T, typename... Args>
        EntityLocation MoveEntityWithComponent(Entity entity, EntityRecord& oldLoc, Archetype* newArchetype, Args&&... args)
        {
            return MoveEntityInternal(entity, oldLoc, newArchetype, [&](EntityLocation newLoc, Archetype* newArch)
            {
                MoveAndAdd<T>(newLoc, newArch, oldLoc.location, oldLoc.archetype, std::forward<Args>(args)...);
            });
        }

        template<Component T, typename... Args>
        void MoveAndAdd(EntityLocation dstEntityLocation, Archetype* dstArchetype, EntityLocation srcEntityLocation, Archetype* srcArchetype, Args&&... args)
        {
            // Get chunks
            auto [dstChunk, dstEntityIdx] = dstArchetype->ResolveLocation(dstEntityLocation);
            auto [srcChunk, srcEntityIdx] = srcArchetype->ResolveLocation(srcEntityLocation);

            const ArchetypeColumnMeta& dm = dstArchetype->GetColumnMeta();
            const ArchetypeColumnMeta& sm = srcArchetype->GetColumnMeta();
            const ComponentID newComponentId = TypeID<T>::Value();

            // Iterate the destination's storage columns; construct the new component in
            // place, move the shared ones from the source. (Tags carry no column.)
            for (uint16_t c = 0; c < dm.columnCount; ++c)
            {
                const ComponentID id = dm.columns[c].id;
                // dstEntityIdx is < the dst chunk's count: AllocateEntitySlot (invoked by
                // MoveEntityInternal before this runs) already bumped the destination slot's
                // count, so the count-asserting GetComponentPointer is safe on the destination.
                void* dstPtr = dstChunk->GetComponentPointer(id, dstEntityIdx);

                if (id == newComponentId) ASTRA_UNLIKELY
                {
                    // An enableable tag's bit-only column (stride 0) has no data: never
                    // placement-new into its base. Born enabled (fresh slot bits are zero).
                    if constexpr (std::is_empty_v<T>)
                        ((void)args, ...);
                    else
                        new (dstPtr) T(std::forward<Args>(args)...);
                }
                else
                {
                    const int sc = sm.idToColumn[id];
                    if (sc >= 0) ASTRA_LIKELY
                    {
                        // Carried-over (shared) column: move src -> dst. The per-column
                        // is_trivially_copyable check is the CORRECTNESS GATE, not a mere
                        // optimization -- memcpy of a move-only / lifetime-counting component
                        // would skip its move ctor and corrupt it. Must NOT be a blanket memcpy.
                        void* srcPtr = srcChunk->GetComponentPointer(id, srcEntityIdx);
                        const ComponentDescriptor& desc = *dm.columns[c].descriptor;
                        if (desc.is_trivially_copyable) std::memcpy(dstPtr, srcPtr, dm.columns[c].stride);
                        else                            desc.MoveConstruct(dstPtr, srcPtr);
                        // Disabled-bit carry (Task 2): shared enableable column keeps its
                        // state across the add transition. dst slot is freshly allocated
                        // (born enabled); the src bit is cleared by the caller's source
                        // swap-remove. The newly ADDED component (id == newComponentId)
                        // takes the born-enabled branch above -- no bit write.
                        if (desc.isEnableable) ASTRA_UNLIKELY
                            dstChunk->SetDisabled(c, dstEntityIdx, srcChunk->IsDisabled(sc, srcEntityIdx));
                        // Tick carry (Task 6): a shared tracked column keeps the entity's
                        // own {added, changed}. The newly ADDED component keeps the
                        // InitTicks(Now()) value AllocateEntitySlot gave it.
                        if (desc.isChangeTracked) ASTRA_UNLIKELY
                            dstChunk->CopyTicks(c, dstEntityIdx, *srcChunk, sc, srcEntityIdx);
                    }
                }
            }

            // Sparse presence carry (storage policies, spec s5.3). The added
            // component is a Table column (Sparse adds never move the entity).
            if (srcChunk->HasSparseBlocks()) ASTRA_UNLIKELY
                dstChunk->CarrySparseBits(*srcChunk, srcEntityIdx, dstEntityIdx);
        }

        template<typename Predicate>
        FlatMap<Archetype*, SmallVector<std::pair<Entity, EntityLocation>, 8>> GroupEntitiesByArchetype(std::span<Entity> entities, Predicate&& filter)
        {
            FlatMap<Archetype*, SmallVector<std::pair<Entity, EntityLocation>, 8>> batches;
            
            for (Entity entity : entities)
            {
                EntityRecord* rec = m_records->GetRecord(entity.GetID());
                if (!rec || rec->version != entity.GetVersion() || !rec->archetype) ASTRA_UNLIKELY
                {
                    continue;
                }

                if (filter(rec->archetype))
                {
                    batches[rec->archetype].emplace_back(entity, rec->location);
                }
            }

            return batches;
        }
        
        template<typename PostMoveOp>
        size_t BatchMoveEntitiesInternal(Archetype* srcArchetype, Archetype* dstArchetype, SmallVector<std::pair<Entity, EntityLocation>, 8>& entityBatch, PostMoveOp&& postMoveOp)
        {
            // Check if already sorted (common case for batch-created entities)
            bool needsSort = false;
            for (size_t i = 1; i < entityBatch.size(); ++i)
            {
                if (entityBatch[i].second < entityBatch[i-1].second)
                {
                    needsSort = true;
                    break;
                }
            }
            
            // Only sort if necessary
            if (needsSort)
            {
                std::sort(entityBatch.begin(), entityBatch.end(), [](const auto& a, const auto& b) { return a.second < b.second; });
            }
            
            // Extract entities and source locations
            SmallVector<Entity, 256> entitiesToAdd;
            SmallVector<EntityLocation, 256> srcLocations;
            entitiesToAdd.reserve(entityBatch.size());
            srcLocations.reserve(entityBatch.size());
            
            for (const auto& [entity, location] : entityBatch)
            {
                entitiesToAdd.push_back(entity);
                srcLocations.push_back(location);
            }
            
            // Use new batch move infrastructure
            std::vector<EntityLocation> newLocations = dstArchetype->BatchMoveEntitiesFrom(
                entitiesToAdd, *srcArchetype, srcLocations);

            // Check if the operation succeeded (non-empty result means success)
            if (newLocations.empty() && !entityBatch.empty())
            {
                // Chunk-pool exhaustion is a recoverable allocation failure, not an
                // invariant violation - it must not abort in any config (mirrors the
                // "if (!chunk) return ..." bails elsewhere in Archetype.hpp). At this
                // point BatchMoveEntitiesFrom has failed before mutating dstArchetype
                // (no entities placed, m_entityCount/m_chunks untouched) and
                // srcArchetype/the shared record table haven't been touched yet
                // either (the post-move op, record update, and RemoveEntities all
                // happen below) - so bailing here leaves entityBatch exactly as it
                // was before the call, and the batch simply remains in srcArchetype.
                return 0;
            }
            
            // Execute post-move operation (e.g., setting component)
            postMoveOp(dstArchetype, newLocations);
            
            // Batch update entity records (archetype/location only, never version)
            for (size_t i = 0; i < newLocations.size(); ++i)
            {
                EntityRecord* rec = m_records->GetOrCreateRecord(entityBatch[i].first.GetID());
                SetRecordLocation(rec, dstArchetype, newLocations[i]);
            }
            
            // Normally every entity is placed (dst chunks are pre-allocated to fit
            // the whole batch). If BatchMoveEntitiesFrom ever returns a short result,
            // remove ONLY the entities actually moved to dst -- removing all of
            // srcLocations would drop the un-moved entities from src without ever
            // placing them in dst (silent entity loss).
            if (!ASTRA_ENSURE(newLocations.size() == entityBatch.size(),
                              "BatchMoveEntitiesFrom placed fewer entities than requested")) ASTRA_UNLIKELY
            {
                // Diagnostic only; the prefix-limited removal below keeps the
                // un-moved entities valid in src.
            }

            // Batch remove from source (defer chunk cleanup to avoid invalidating locations)
            std::span<const EntityLocation> movedSrcLocations(srcLocations.data(), newLocations.size());
            auto movedEntities = srcArchetype->RemoveEntities(movedSrcLocations, true);

            // Update locations of entities moved during removal
            for (const auto& [movedEntity, newLocation] : movedEntities)
            {
                if (EntityRecord* rec = m_records->GetRecord(movedEntity.GetID())) ASTRA_LIKELY
                {
                    SetRecordLocation(rec, srcArchetype, newLocation);
                }
            }

            return newLocations.size();
        }

        template<Component T, typename... Args>
        size_t BatchMoveEntitiesWithComponent(Archetype* srcArchetype, Archetype* dstArchetype, SmallVector<std::pair<Entity, EntityLocation>, 8>& entityBatch, Args&&... args)
        {
            // Create component value upfront and capture by value to avoid dangling reference
            // The lambda may be invoked after args go out of scope in optimized builds
            T component{std::forward<Args>(args)...};
            return BatchMoveEntitiesInternal(srcArchetype, dstArchetype, entityBatch, [component](Archetype* dst, const std::vector<EntityLocation>& locs) { dst->SetComponents<T>(locs, component); });
        }

        size_t BatchMoveEntitiesWithoutComponent(Archetype* srcArchetype, Archetype* dstArchetype, SmallVector<std::pair<Entity, EntityLocation>, 8>& entityBatch)
        {
            return BatchMoveEntitiesInternal(srcArchetype, dstArchetype, entityBatch, [](Archetype*, const std::vector<EntityLocation>&) { /* No component operation needed for removal */ });
        }

        // Load-only (s8.3): every entity of a duplicate archetype moves, in ONE
        // batched move, into the mapped archetype with the same mask (all columns
        // shared: values, disabled bits and ticks carry), then the drained
        // duplicate is dropped. Records are already located, and
        // BatchMoveEntitiesInternal rewrites them. Nothing caches these archetypes
        // yet: no views exist, and freshly loaded edges are null.
        bool MergeDuplicateArchetypes(const std::vector<Archetype*>& duplicates)
        {
            for (Archetype* dup : duplicates)
            {
                auto it = m_archetypeMap.Find(dup->GetMask());
                if (it == m_archetypeMap.end() || it->second == dup)
                    return false;
                Archetype* canonical = it->second;

                SmallVector<std::pair<Entity, EntityLocation>, 8> batch;
                const auto& chunks = dup->GetChunks();
                for (size_t c = 0; c < chunks.size(); ++c)
                {
                    if (!chunks[c]) continue;
                    const auto& entities = chunks[c]->GetEntities();
                    for (size_t i = 0; i < chunks[c]->GetCount(); ++i)
                        batch.emplace_back(entities[i], EntityLocation::Create(c, i));
                }
                if (!batch.empty() && BatchMoveEntitiesWithoutComponent(dup, canonical, batch) != batch.size())
                    return false;
            }

            // Drop the drained duplicates in one pass. An archive can carry a duplicate
            // per record, so a search and erase per duplicate would be quadratic in the
            // record count.
            std::vector<const Archetype*> drained(duplicates.begin(), duplicates.end());
            std::sort(drained.begin(), drained.end());
            const size_t removed = std::erase_if(m_archetypes, [&](const ArchetypeEntry& e)
            {
                return std::binary_search(drained.begin(), drained.end(), e.archetype.get());
            });
            if (removed != drained.size())
                return false;
            m_structuralChangeCounter.fetch_add(1, std::memory_order_release);
            m_archetypeRemovalCounter.fetch_add(1, std::memory_order_release);
            return true;
        }

        /**
         * Type-erased version of MoveEntityWithComponent for CommandBuffer use.
         */
        EntityLocation MoveEntityWithComponentByID(Entity entity, EntityRecord& oldLoc, Archetype* newArchetype,
                                                   ComponentID componentId, const void* data, const ComponentDescriptor& desc)
        {
            // Allocate slot in new archetype
            EntityLocation newEntityLocation = newArchetype->AllocateEntitySlot(entity);
            if (!newEntityLocation.IsValid()) ASTRA_UNLIKELY
                return newEntityLocation;

            // Copy component data to new location
            if (oldLoc.archetype->IsInitialized() && newArchetype->IsInitialized()) ASTRA_LIKELY
                MoveAndAddByID(newEntityLocation, newArchetype, oldLoc.location, oldLoc.archetype, componentId, data, desc);

            // Remove from old archetype. Capture the OLD archetype before oldLoc is
            // reassigned: the swap-moved entity stays in it.
            Archetype* srcArchetype = oldLoc.archetype;
            if (auto movedEntity = srcArchetype->RemoveEntity(oldLoc.location)) ASTRA_LIKELY
            {
                EntityRecord* movedRec = m_records->GetRecord(movedEntity->GetID());
                ASTRA_ASSERT(movedRec, "swap-moved entity must be live and located");
                SetRecordLocation(movedRec, srcArchetype, oldLoc.location);
            }

            // Update entity record (oldLoc aliases the shared record for `entity`;
            // archetype/chunk/location only -- never version). Runs AFTER the movedRec
            // fixup, which resolves against the OLD archetype.
            SetRecordLocation(&oldLoc, newArchetype, newEntityLocation);

            return newEntityLocation;
        }

        /**
         * Type-erased version of MoveAndAdd for CommandBuffer use.
         */
        void MoveAndAddByID(EntityLocation dstEntityLocation, Archetype* dstArchetype,
                           EntityLocation srcEntityLocation, Archetype* srcArchetype,
                           ComponentID newComponentId, const void* componentData, const ComponentDescriptor& newDesc)
        {
            // Get chunks
            auto [dstChunk, dstEntityIdx] = dstArchetype->ResolveLocation(dstEntityLocation);
            auto [srcChunk, srcEntityIdx] = srcArchetype->ResolveLocation(srcEntityLocation);

            const ArchetypeColumnMeta& dm = dstArchetype->GetColumnMeta();
            const ArchetypeColumnMeta& sm = srcArchetype->GetColumnMeta();

            // Iterate the destination's storage columns; write the new component from
            // the type-erased data, move the shared ones from the source. (Tags carry
            // no column, so a tag being added has no storage to write -- matching the
            // old base==nullptr skip.)
            for (uint16_t c = 0; c < dm.columnCount; ++c)
            {
                const ComponentID id = dm.columns[c].id;
                // dstEntityIdx is < the dst chunk's count: AllocateEntitySlot (invoked by
                // MoveEntityWithComponentByID before this runs) already bumped the destination
                // slot's count, so the count-asserting GetComponentPointer is safe on the dst.
                void* dstPtr = dstChunk->GetComponentPointer(id, dstEntityIdx);

                if (id == newComponentId) ASTRA_UNLIKELY
                {
                    // Write the new component through the descriptor's ONE shared ladder
                    // (memcpy for trivially copyable / constructWith / copy / move-out-of-buffer
                    // for a move-only type / default). It writes nothing for size 0: an
                    // enableable tag's bit-only column has no data, and the by-id add path may
                    // pass componentData == nullptr for a tag.
                    newDesc.ConstructFromErased(dstPtr, componentData);
                }
                else
                {
                    const int sc = sm.idToColumn[id];
                    if (sc >= 0) ASTRA_LIKELY
                    {
                        // Carried-over (shared) column: move src -> dst. The per-column
                        // is_trivially_copyable check is the CORRECTNESS GATE, not a mere
                        // optimization -- memcpy of a move-only / lifetime-counting component
                        // would skip its move ctor and corrupt it. Must NOT be a blanket memcpy.
                        void* srcPtr = srcChunk->GetComponentPointer(id, srcEntityIdx);
                        const ComponentDescriptor& desc = *dm.columns[c].descriptor;
                        if (desc.is_trivially_copyable) std::memcpy(dstPtr, srcPtr, dm.columns[c].stride);
                        else                            desc.MoveConstruct(dstPtr, srcPtr);
                        // Disabled-bit carry (Task 2): mirror MoveAndAdd -- a shared
                        // enableable column keeps its state; the added component (handled
                        // in the id == newComponentId branch above) is born enabled.
                        if (desc.isEnableable) ASTRA_UNLIKELY
                            dstChunk->SetDisabled(c, dstEntityIdx, srcChunk->IsDisabled(sc, srcEntityIdx));
                        // Tick carry (Task 6): mirror MoveAndAdd -- shared tracked column
                        // keeps its ticks; the added component keeps AllocateEntitySlot's Now().
                        if (desc.isChangeTracked) ASTRA_UNLIKELY
                            dstChunk->CopyTicks(c, dstEntityIdx, *srcChunk, sc, srcEntityIdx);
                    }
                }
            }

            // Sparse presence carry (storage policies, spec s5.3). The added
            // component is a Table column (Sparse adds never move the entity).
            if (srcChunk->HasSparseBlocks()) ASTRA_UNLIKELY
                dstChunk->CarrySparseBits(*srcChunk, srcEntityIdx, dstEntityIdx);
        }

        // The ONLY sanctioned writers of a record's storage fields (archetype/chunk/
        // location). NEVER touch rec->version (EntityManager owns it). Spec 4.3.
        static void SetRecordLocation(EntityRecord* rec, Archetype* arch,
                                      ArchetypeChunk* chunk, EntityLocation loc) noexcept
        {
            ASTRA_ASSERT(arch && chunk && loc.IsValid(), "SetRecordLocation: incomplete location");
            rec->archetype = arch;
            rec->chunk     = chunk;
            rec->location  = loc;
        }

        // Resolving overload: the chunk is L1-hot at every call site (the move that
        // produced `loc` just wrote it), so this lookup is effectively free.
        static void SetRecordLocation(EntityRecord* rec, Archetype* arch, EntityLocation loc)
        {
            ASTRA_ASSERT(loc.IsValid() && loc.GetChunkIndex() < arch->GetChunks().size(),
                         "SetRecordLocation: location out of range");
            SetRecordLocation(rec, arch, arch->GetChunks()[loc.GetChunkIndex()].get(), loc);
        }

        static void ClearRecordLocation(EntityRecord* rec) noexcept
        {
            rec->archetype = nullptr;
            rec->chunk     = nullptr;
            rec->location  = EntityLocation{};
        }

        ArchetypeChunkPool m_chunkPool;
        LoadBudget* m_loadBudget = nullptr;   // set only while Registry::Load runs

        // What one archetype costs a load before it holds a chunk: the Archetype object
        // (its column tables are sized for every ComponentID), its list entry, and its
        // mask-map and duplicate-list slots.
        static constexpr uint64_t kArchetypeLoadBytes = sizeof(Archetype) + sizeof(ArchetypeEntry) + 2 * sizeof(ComponentMask) + 64;
        std::weak_ptr<ComponentRegistry> m_componentRegistry;
        std::vector<ArchetypeEntry> m_archetypes;
        FlatMap<ComponentMask, Archetype*, BitmapHash<MAX_COMPONENTS>> m_archetypeMap;
        // Shared paged EntityRecord table, owned by EntityManager and injected at
        // construction. This manager only ever writes archetype/location into a
        // record (via GetOrCreateRecord/GetRecord); versions belong to EntityManager.
        // Non-owning: the shared record table is owned by the Registry's EntityManager and
        // outlives this manager. Never retain an ArchetypeManager (or a View) past its Registry.
        EntityTable* m_records = nullptr;
        ComponentStorage* m_componentStorage = nullptr;   // non-owning; see SetComponentStorage

        Archetype* m_rootArchetype = nullptr;
        
        std::atomic<uint32_t> m_structuralChangeCounter{0};  // Fast path check
        std::atomic<uint32_t> m_archetypeRemovalCounter{0};  // Bumped when archetypes are deleted; views must fully re-collect
        // Storage policies (spec s7.2/s4.3): bumped by every Sparse membership change
        // (add, remove, destroy-walk erase, Clear). Sparse changes never touch the
        // archetype set, so m_structuralChangeCounter stays put (no view-cache
        // invalidation); this separate counter feeds the iteration-safety guard
        // (Task 25) for views that walk sparse dense arrays.
        std::atomic<uint32_t> m_sparseStructuralCounter{0};
        uint32_t m_generation = 1;  // Generation counter for new archetypes
        Tick m_tick = 1;   // change-detection time; see CurrentTick()

        template<typename... QueryArgs>
        friend class View;
    };
}
