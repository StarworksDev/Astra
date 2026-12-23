#pragma once

#include <atomic>
#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <mutex>
#include <shared_mutex>
#include <vector>

#include "../Container/FlatMap.hpp"
#include "../Container/FlatSet.hpp"
#include "../Container/SmallVector.hpp"
#include "../Core/Base.hpp"
#include "../Core/Result.hpp"
#include "../Entity/Entity.hpp"
#include "../Entity/EntityTable.hpp"
#include "../Serialization/BinaryReader.hpp"
#include "../Serialization/BinaryWriter.hpp"
#include "../Serialization/SerializationError.hpp"

namespace Astra
{
    template<typename... QueryArgs>
    class Relations;

    class RelationshipGraph
    {
    public:
        // Places a handle in the relationship tables by its id alone; FlatMap mixes the
        // bits. Registry::Load takes every entity's version from the archive, so a
        // placement that read the version would let an archive steer any number of live
        // handles into one probe chain. Ids it cannot pick without paying for a live entity
        // each, under the load's limits. Equality still compares the whole handle.
        struct KeyHash
        {
            ASTRA_NODISCARD std::size_t operator()(const Entity& entity) const noexcept
            {
                return static_cast<std::size_t>(entity.GetID());
            }
        };
        using ChildrenContainer = SmallVector<Entity, 4>;
        using LinksContainer = SmallVector<Entity, 8>;
        
        // Combined entry for better cache locality
        struct TraversalEntry
        {
            Entity entity;
            uint16_t depth;
            uint16_t padding;  // Align to 8 bytes
            
            TraversalEntry() = default;
            TraversalEntry(Entity e, uint16_t d) : entity(e), depth(d), padding(0) {}
        };
        
        // Traversal cache for improved performance
        struct alignas(SIMD_ALIGNMENT) TraversalCache
        {
            std::vector<TraversalEntry> entries;  // Combined entity+depth for better locality
            uint32_t version = 0;                 // Version when cache was built
            
            bool IsValid(uint32_t currentVersion) const noexcept
            {
                return version == currentVersion && version != 0;
            }
            
            void Clear()
            {
                entries.clear();
                version = 0;
            }
            
            void Reserve(size_t capacity)
            {
                entries.reserve(capacity);
            }
            
            size_t Size() const noexcept
            {
                return entries.size();
            }
        };
        
        // Default constructor
        RelationshipGraph() = default;
        
        // Copy constructor
        RelationshipGraph(const RelationshipGraph& other) :
            m_parents(other.m_parents),
            m_children(other.m_children),
            m_links(other.m_links),
            m_structureVersion(other.m_structureVersion.load())
        {
            // Don't copy caches - they'll be rebuilt on demand
        }
        
        // Move constructor
        RelationshipGraph(RelationshipGraph&& other) noexcept :
            m_parents(std::move(other.m_parents)),
            m_children(std::move(other.m_children)),
            m_links(std::move(other.m_links)),
            m_descendantCaches(std::move(other.m_descendantCaches)),
            m_ancestorCaches(std::move(other.m_ancestorCaches)),
            m_cacheMutex(),  // shared_mutex is not movable, create new one
            m_structureVersion(other.m_structureVersion.load())
        {
            other.m_structureVersion = 1;
        }
        
        // Copy assignment operator
        RelationshipGraph& operator=(const RelationshipGraph& other)
        {
            if (this != &other)
            {
                m_parents = other.m_parents;
                m_children = other.m_children;
                m_links = other.m_links;
                m_descendantCaches.Clear();  // Clear caches - they'll be rebuilt
                m_ancestorCaches.Clear();
                m_structureVersion = other.m_structureVersion.load();
            }
            return *this;
        }
        
        // Move assignment operator
        RelationshipGraph& operator=(RelationshipGraph&& other) noexcept
        {
            if (this != &other)
            {
                m_parents = std::move(other.m_parents);
                m_children = std::move(other.m_children);
                m_links = std::move(other.m_links);
                m_descendantCaches = std::move(other.m_descendantCaches);
                m_ancestorCaches = std::move(other.m_ancestorCaches);
                m_structureVersion = other.m_structureVersion.load();
                other.m_structureVersion = 1;
            }
            return *this;
        }

        Entity GetParent(Entity child) const
        {
            auto it = m_parents.Find(child);
            return (it != m_parents.end()) ? it->second : Entity::Invalid();
        }

        /**
         * Check if 'ancestor' is an ancestor of 'entity' in the parent hierarchy.
         * Used to detect cycles before setting a parent relationship.
         *
         * Cycle-safe by construction: SetParent() normally can't create a cycle
         * (it calls this function first and refuses if one would result), but a
         * corrupt/crafted save loads m_parents directly via Deserialize() with no
         * cycle check, so a cyclic map (e.g. A->B->A) can reach this traversal at
         * runtime. The step cap below bounds the walk to at most m_parents.Size()
         * hops: a valid (acyclic) chain can't revisit a node, so it can't exceed
         * the number of parent entries, meaning the cap never rejects a real
         * ancestor query -- it only terminates a walk that has cycled past every
         * possible entry, which is impossible without a cycle.
         */
        bool IsAncestorOf(Entity ancestor, Entity entity) const
        {
            Entity current = GetParent(entity);
            size_t steps = 0;
            const size_t limit = m_parents.Size();
            while (current.IsValid())
            {
                if (current == ancestor)
                    return true;
                if (++steps > limit)
                    return false;   // cycle in the parent map -- bail with a defined result
                current = GetParent(current);
            }
            return false;
        }

        // SetParent's `index` sentinel: append (and, for the current parent, "no move").
        static constexpr std::size_t npos = static_cast<std::size_t>(-1);

        // Ordered children (Astra "now" batch, 2026-09-30). `index` is a
        // position in the parent's child list AFTER `child` is removed from it,
        // clamped to that list's size. npos appends.
        //   - same parent + npos: a no-op -> false, with no version bump (the
        //     old code re-appended, silently moving the child last);
        //   - same parent + index: a reorder -> true, with a version bump;
        //   - every rejection (invalid, self, cycle) -> false, with no change.
        // Caller-recoverable inputs are rejected gracefully in ALL configs.
        // Asserts are reserved for internal invariants.
        bool SetParent(Entity child, Entity parent, std::size_t index = npos)
        {
            if (!child.IsValid() || !parent.IsValid() || child == parent)
                return false;

            // Rejecting a cycle: if child is an ancestor of parent, setting
            // parent as child's parent would create a cycle.
            if (IsAncestorOf(child, parent))
                return false;

            if (GetParent(child) == parent)
            {
                if (index == npos)
                    return false;
                // Normally present. operator[] re-creates the entry only for a
                // graph loaded inconsistent (Deserialize does not cross-check).
                auto& children = m_children[parent];
                if (auto pos = std::find(children.begin(), children.end(), child); pos != children.end())
                    children.erase(pos);
                InsertChildAt(children, child, index);
                IncrementVersion();
                return true;
            }

            RemoveParent(child);
            m_parents[child] = parent;
            InsertChildAt(m_children[parent], child, index);
            IncrementVersion();
            return true;
        }

        void RemoveParent(Entity child)
        {
            auto it = m_parents.Find(child);
            if (it == m_parents.end())
                return;

            const Entity parent = it->second;
            m_parents.Erase(it);

            // Order-preserving erase: the siblings keep their order (the old
            // swap-and-pop moved the last sibling into the hole). Find, not
            // operator[], so a parent with no children entry gets none inserted.
            if (auto cit = m_children.Find(parent); cit != m_children.end())
            {
                auto& children = cit->second;
                if (auto pos = std::find(children.begin(), children.end(), child); pos != children.end())
                    children.erase(pos);
                if (children.empty())
                    m_children.Erase(cit);
            }

            // Invalidate caches
            IncrementVersion();
        }

        bool HasParent(Entity child) const
        {
            return m_parents.Contains(child);
        }

        const ChildrenContainer& GetChildren(Entity parent) const
        {
            auto it = m_children.Find(parent);
            return (it != m_children.end()) ? it->second : s_emptyChildren;
        }

        bool HasChildren(Entity parent) const
        {
            auto it = m_children.Find(parent);
            return it != m_children.end() && !it->second.empty();
        }
        
        size_t GetChildCount(Entity parent) const
        {
            auto it = m_children.Find(parent);
            return (it != m_children.end()) ? it->second.size() : 0;
        }

        // Position of `child` in its parent's child list, or nullopt for a root
        // (or an entity the graph does not know). O(siblings).
        ASTRA_NODISCARD std::optional<std::size_t> GetChildIndex(Entity child) const
        {
            const auto pit = m_parents.Find(child);
            if (pit == m_parents.end())
                return std::nullopt;
            const auto cit = m_children.Find(pit->second);
            if (cit == m_children.end())
                return std::nullopt;
            const auto& children = cit->second;
            const auto pos = std::find(children.begin(), children.end(), child);
            if (pos == children.end())
                return std::nullopt;
            return static_cast<std::size_t>(pos - children.begin());
        }
        
        void AddLink(Entity a, Entity b)
        {
            // Caller-recoverable inputs: rejected gracefully in ALL configs.
            if (!a.IsValid() || !b.IsValid() || a == b)
                return;
            
            // Add bidirectional link
            auto& linksA = m_links[a];
            if (std::find(linksA.begin(), linksA.end(), b) == linksA.end())
            {
                linksA.push_back(b);
            }
            
            auto& linksB = m_links[b];
            if (std::find(linksB.begin(), linksB.end(), a) == linksB.end())
            {
                linksB.push_back(a);
            }
            
            // Note: Links don't affect hierarchy traversal caches
            // Only increment version if we decide to cache link traversals
        }
        
        void RemoveLink(Entity a, Entity b)
        {
            auto removeFromLinks = [this](Entity from, Entity to)
            {
                auto it = m_links.Find(from);
                if (it != m_links.end())
                {
                    auto& links = it->second;
                    links.erase(std::remove(links.begin(), links.end(), to), links.end());
                    
                    if (links.empty())
                    {
                        m_links.Erase(it);
                    }
                }
            };
            
            removeFromLinks(a, b);
            removeFromLinks(b, a);
            
            // Note: Links don't affect hierarchy traversal caches
        }

        const LinksContainer& GetLinks(Entity entity) const
        {
            auto it = m_links.Find(entity);
            return (it != m_links.end()) ? it->second : s_emptyLinks;
        }

        bool AreLinked(Entity a, Entity b) const
        {
            auto it = m_links.Find(a);
            if (it != m_links.end())
            {
                const auto& links = it->second;
                return std::find(links.begin(), links.end(), b) != links.end();
            }
            return false;
        }

        bool HasLinks(Entity entity) const
        {
            auto it = m_links.Find(entity);
            return it != m_links.end() && !it->second.empty();
        }
        
        void OnEntityDestroyed(Entity entity)
        {
            bool hadParent = m_parents.Contains(entity);
            
            // Remove as child from parent (this calls IncrementVersion)
            if (hadParent)
            {
                RemoveParent(entity);
            }
            
            // Remove all children (they become orphaned)
            auto childrenIt = m_children.Find(entity);
            if (childrenIt != m_children.end())
            {
                // Clear parent references for all children
                for (Entity child : childrenIt->second)
                {
                    m_parents.Erase(child);
                }
                m_children.Erase(childrenIt);
                
                // Only increment version if we didn't already via RemoveParent
                if (!hadParent)
                {
                    IncrementVersion();
                }
            }
            
            // Remove all links
            auto linksIt = m_links.Find(entity);
            if (linksIt != m_links.end())
            {
                // Remove this entity from all linked entities
                for (Entity linked : linksIt->second)
                {
                    auto otherIt = m_links.Find(linked);
                    if (otherIt != m_links.end())
                    {
                        auto& otherLinks = otherIt->second;
                        otherLinks.erase(std::remove(otherLinks.begin(), otherLinks.end(), entity), otherLinks.end());
                        
                        if (otherLinks.empty())
                        {
                            m_links.Erase(otherIt);
                        }
                    }
                }
                m_links.Erase(linksIt);
            }
            
            // Remove entity's caches
            m_descendantCaches.Erase(entity);
            m_ancestorCaches.Erase(entity);
        }
        
        size_t GetParentChildCount() const { return m_parents.Size(); }
        size_t GetParentCount() const { return m_children.Size(); }
        size_t GetLinkedEntityCount() const { return m_links.Size(); }

        // True when the graph has never held (or no longer holds) any relationship
        // of any kind -- the destroy fast path skips OnEntityDestroyed entirely.
        // The traversal caches count as per-entity graph state too: a cache-populating
        // query (e.g. ForEachAncestor/ForEachDescendant) can insert a cache entry for an
        // entity with zero relations, and OnEntityDestroyed is the only place that erases
        // it. If Empty() ignored the caches, that entry would be orphaned forever once the
        // destroy fast path skips OnEntityDestroyed for such an entity.
        ASTRA_NODISCARD bool Empty() const noexcept
        {
            return m_parents.Empty() && m_children.Empty() && m_links.Empty() &&
                m_descendantCaches.Empty() && m_ancestorCaches.Empty();
        }
        
        void Clear()
        {
            m_parents.Clear();
            m_children.Clear();
            m_links.Clear();
            m_descendantCaches.Clear();
            m_ancestorCaches.Clear();
            IncrementVersion();
        }
        
        // Cache statistics for monitoring
        struct CacheStats
        {
            size_t descendantCacheCount = 0;
            size_t ancestorCacheCount = 0;
            size_t totalCachedEntities = 0;
            size_t approximateMemoryBytes = 0;
        };
        
        CacheStats GetCacheStats() const
        {
            CacheStats stats;
            stats.descendantCacheCount = m_descendantCaches.Size();
            stats.ancestorCacheCount = m_ancestorCaches.Size();
            
            for (const auto& [entity, cache] : m_descendantCaches)
            {
                stats.totalCachedEntities += cache.entries.size();
                stats.approximateMemoryBytes += cache.entries.capacity() * sizeof(TraversalEntry);
            }
            
            for (const auto& [entity, cache] : m_ancestorCaches)
            {
                stats.totalCachedEntities += cache.entries.size();
                stats.approximateMemoryBytes += cache.entries.capacity() * sizeof(TraversalEntry);
            }
            
            return stats;
        }
        
        // Clear all caches (useful for memory management)
        void ClearCaches()
        {
            m_descendantCaches.Clear();
            m_ancestorCaches.Clear();
        }

        // Monotonic counter bumped on any structural change (attach, detach,
        // reparent, entity destroy that removes a parent/child edge) and
        // stable across component mutation and pure reads -- the same
        // counter this class uses internally (see BuildDescendantCache /
        // BuildAncestorCache / IncrementVersion below) to invalidate its own
        // traversal caches. Lets a consumer memoize data derived from
        // GetDescendantsCached/GetAncestorsCached and skip recomputing it
        // unless the hierarchy actually changed since it last checked.
        ASTRA_NODISCARD std::uint32_t StructureVersion() const noexcept
        {
            return m_structureVersion.load(std::memory_order_acquire);
        }

        void Serialize(BinaryWriter& writer) const
        {
            // Write parent-child relationships
            // Write parent count
            writer.WriteCount32(m_parents.Size());
            
            // Write each parent-child pair
            for (const auto& [child, parent] : m_parents)
            {
                writer(child.GetValue());
                writer(parent.GetValue());
            }
            
            // Write children mappings
            // Note: We can reconstruct this from parents, but storing it is faster
            writer.WriteCount32(m_children.Size());
            
            for (const auto& [parent, children] : m_children)
            {
                writer(parent.GetValue());
                writer.WriteCount32(children.size());
                
                for (Entity child : children)
                {
                    writer(child.GetValue());
                }
            }
            
            // Write link relationships
            writer.WriteCount32(m_links.Size());
            
            for (const auto& [entity, links] : m_links)
            {
                writer(entity.GetValue());
                writer.WriteCount32(links.size());
                
                for (Entity linked : links)
                {
                    writer(linked.GetValue());
                }
            }
        }
        
        // With `liveEntities` (Registry::Load passes the entity table it just restored),
        // every handle the block names, as key or value, must be a live entity at its exact
        // version: Registry's relationship calls take only live handles and its destroy
        // paths remove an entity's edges, so a save never names any other. Without it the
        // handles are taken as they are.
        static Result<RelationshipGraph, SerializationError> Deserialize(BinaryReader& reader, const EntityTable* liveEntities = nullptr)
        {
            RelationshipGraph graph;
            const auto isLive = [liveEntities](Entity e)
            {
                return liveEntities == nullptr
                    || (e.GetVersion() != 0 && e.GetID() < Entity::ID_MASK && liveEntities->GetVersion(e.GetID()) == e.GetVersion());
            };
            
            // Read parent-child relationships
            uint32_t parentCount;
            reader(parentCount);

            if (reader.HasError())
            {
                return Result<RelationshipGraph, SerializationError>::Err(reader.GetError());
            }

            // Bound parentCount against the remaining buffer via the reader's
            // width-agnostic count-bound helper (parentCount is a uint32_t on
            // disk; Serialize above writes it via writer.WriteCount32(
            // m_parents.Size()), which refuses a count above UINT32_MAX). Each parent-child pair's fixed on-disk
            // footprint is child.GetValue() + parent.GetValue(), both
            // Entity::StorageType, written unconditionally per pair below.
            constexpr uint64_t kMinBytesPerParentRecord = sizeof(Entity::StorageType) * 2;
            if (reader.CountExceedsRemaining(parentCount, kMinBytesPerParentRecord))
            {
                return Result<RelationshipGraph, SerializationError>::Err(SerializationError::CorruptedData);
            }

            // Hash-map slots are charged twice over: the table keeps spare capacity.
            if (!reader.ChargeLoad(LoadChargeOf(parentCount, 2 * (sizeof(Entity) * 2 + 1))))
            {
                return Result<RelationshipGraph, SerializationError>::Err(reader.GetError());
            }
            graph.m_parents.Reserve(parentCount);
            
            for (uint32_t i = 0; i < parentCount; ++i)
            {
                Entity::StorageType childValue, parentValue;
                reader(childValue);
                reader(parentValue);
                
                if (reader.HasError())
                {
                    return Result<RelationshipGraph, SerializationError>::Err(reader.GetError());
                }
                
                // Each key appears once in a save; a repeat would grow or overwrite the
                // entry past what the block's counts were charged for.
                Entity child(childValue);
                Entity parent(parentValue);
                if (!isLive(child) || !isLive(parent) || !graph.m_parents.Emplace(child, parent).second)
                {
                    return Result<RelationshipGraph, SerializationError>::Err(SerializationError::CorruptedData);
                }
            }
            
            // Read children mappings
            uint32_t parentWithChildrenCount;
            reader(parentWithChildrenCount);

            if (reader.HasError())
            {
                return Result<RelationshipGraph, SerializationError>::Err(reader.GetError());
            }

            // Bound parentWithChildrenCount against the remaining buffer using the
            // same helper; it is a uint32_t on disk (Serialize writes
            // writer.WriteCount32(m_children.Size())). Each entry's guaranteed
            // fixed prefix is parent.GetValue() (Entity::StorageType) + childCount
            // (uint32_t); the children themselves are variable-length (including
            // possibly zero).
            constexpr uint64_t kMinBytesPerChildrenRecord = sizeof(Entity::StorageType) + sizeof(uint32_t);
            if (reader.CountExceedsRemaining(parentWithChildrenCount, kMinBytesPerChildrenRecord))
            {
                return Result<RelationshipGraph, SerializationError>::Err(SerializationError::CorruptedData);
            }

            if (!reader.ChargeLoad(LoadChargeOf(parentWithChildrenCount, 2 * (sizeof(Entity) + sizeof(ChildrenContainer) + 1))))
            {
                return Result<RelationshipGraph, SerializationError>::Err(reader.GetError());
            }
            graph.m_children.Reserve(parentWithChildrenCount);
            
            for (uint32_t i = 0; i < parentWithChildrenCount; ++i)
            {
                Entity::StorageType parentValue;
                reader(parentValue);
                
                uint32_t childCount;
                reader(childCount);

                if (reader.HasError())
                {
                    return Result<RelationshipGraph, SerializationError>::Err(reader.GetError());
                }

                // Bound childCount against the remaining buffer using the same
                // helper; it is a uint32_t on disk (Serialize writes
                // writer.WriteCount32(children.size())). Each child's fixed
                // on-disk footprint is child.GetValue() (Entity::StorageType),
                // written unconditionally per child in the loop below.
                constexpr uint64_t kMinBytesPerChild = sizeof(Entity::StorageType);
                if (reader.CountExceedsRemaining(childCount, kMinBytesPerChild))
                {
                    return Result<RelationshipGraph, SerializationError>::Err(SerializationError::CorruptedData);
                }

                if (!reader.ChargeLoad(LoadChargeOf(childCount, sizeof(Entity))))
                {
                    return Result<RelationshipGraph, SerializationError>::Err(reader.GetError());
                }
                Entity parent(parentValue);
                if (!isLive(parent))
                {
                    return Result<RelationshipGraph, SerializationError>::Err(SerializationError::CorruptedData);
                }
                auto [childrenEntry, newParent] = graph.m_children.Emplace(parent);
                if (!newParent)
                {
                    return Result<RelationshipGraph, SerializationError>::Err(SerializationError::CorruptedData);
                }
                auto& children = childrenEntry->second;
                children.reserve(childCount);
                
                for (uint32_t j = 0; j < childCount; ++j)
                {
                    Entity::StorageType childValue;
                    reader(childValue);
                    
                    if (reader.HasError())
                    {
                        return Result<RelationshipGraph, SerializationError>::Err(reader.GetError());
                    }
                    
                    if (!isLive(Entity(childValue)))
                    {
                        return Result<RelationshipGraph, SerializationError>::Err(SerializationError::CorruptedData);
                    }
                    children.push_back(Entity(childValue));
                }
            }
            
            // Read link relationships
            uint32_t linkedEntityCount;
            reader(linkedEntityCount);

            if (reader.HasError())
            {
                return Result<RelationshipGraph, SerializationError>::Err(reader.GetError());
            }

            // Bound linkedEntityCount against the remaining buffer using the same
            // helper; it is a uint32_t on disk (Serialize writes
            // writer.WriteCount32(m_links.Size())). Each entry's guaranteed
            // fixed prefix is entity.GetValue() (Entity::StorageType) + linkCount
            // (uint32_t); the links themselves are variable-length (including
            // possibly zero).
            constexpr uint64_t kMinBytesPerLinkedEntityRecord = sizeof(Entity::StorageType) + sizeof(uint32_t);
            if (reader.CountExceedsRemaining(linkedEntityCount, kMinBytesPerLinkedEntityRecord))
            {
                return Result<RelationshipGraph, SerializationError>::Err(SerializationError::CorruptedData);
            }

            if (!reader.ChargeLoad(LoadChargeOf(linkedEntityCount, 2 * (sizeof(Entity) + sizeof(LinksContainer) + 1))))
            {
                return Result<RelationshipGraph, SerializationError>::Err(reader.GetError());
            }
            graph.m_links.Reserve(linkedEntityCount);
            
            for (uint32_t i = 0; i < linkedEntityCount; ++i)
            {
                Entity::StorageType entityValue;
                reader(entityValue);
                
                uint32_t linkCount;
                reader(linkCount);

                if (reader.HasError())
                {
                    return Result<RelationshipGraph, SerializationError>::Err(reader.GetError());
                }

                // Bound linkCount against the remaining buffer using the same
                // helper; it is a uint32_t on disk (Serialize writes
                // writer.WriteCount32(links.size())). Each link's fixed
                // on-disk footprint is linked.GetValue() (Entity::StorageType),
                // written unconditionally per link in the loop below.
                constexpr uint64_t kMinBytesPerLink = sizeof(Entity::StorageType);
                if (reader.CountExceedsRemaining(linkCount, kMinBytesPerLink))
                {
                    return Result<RelationshipGraph, SerializationError>::Err(SerializationError::CorruptedData);
                }

                Entity entity(entityValue);
                if (!reader.ChargeLoad(LoadChargeOf(linkCount, sizeof(Entity))))
                {
                    return Result<RelationshipGraph, SerializationError>::Err(reader.GetError());
                }
                if (!isLive(entity))
                {
                    return Result<RelationshipGraph, SerializationError>::Err(SerializationError::CorruptedData);
                }
                auto [linksEntry, newEntity] = graph.m_links.Emplace(entity);
                if (!newEntity)
                {
                    return Result<RelationshipGraph, SerializationError>::Err(SerializationError::CorruptedData);
                }
                auto& links = linksEntry->second;
                links.reserve(linkCount);
                
                for (uint32_t j = 0; j < linkCount; ++j)
                {
                    Entity::StorageType linkedValue;
                    reader(linkedValue);
                    
                    if (reader.HasError())
                    {
                        return Result<RelationshipGraph, SerializationError>::Err(reader.GetError());
                    }
                    
                    if (!isLive(Entity(linkedValue)))
                    {
                        return Result<RelationshipGraph, SerializationError>::Err(SerializationError::CorruptedData);
                    }
                    links.push_back(Entity(linkedValue));
                }
            }
            
            return Result<RelationshipGraph, SerializationError>::Ok(std::move(graph));
        }

    private:
        // Build descendant cache for an entity
        void BuildDescendantCache(Entity root, TraversalCache& cache) const
        {
            cache.Clear();
            
            // Early exit if root has no children
            auto childrenIt = m_children.Find(root);
            if (childrenIt == m_children.end() || childrenIt->second.empty())
            {
                cache.version = m_structureVersion.load(std::memory_order_acquire);
                return;
            }
            
            // Estimate based on typical tree fanout (4 children per node)
            size_t estimatedSize = std::min(childrenIt->second.size() * 8, size_t(1024));
            cache.Reserve(estimatedSize);
            
            // Use SmallVector as queue to avoid heap allocations
            SmallVector<TraversalEntry, 64> queue;
            size_t readIdx = 0;
            
            FlatSet<Entity, KeyHash> visited;
            visited.Reserve(estimatedSize);
            visited.Insert(root);
            
            // Add immediate children
            for (Entity child : childrenIt->second)
            {
                queue.emplace_back(child, 1);
                visited.Insert(child);
            }
            
            // BFS traversal using ring buffer approach
            while (readIdx < queue.size())
            {
                TraversalEntry current = queue[readIdx++];
                
                cache.entries.push_back(current);
                
                // Add this entity's children
                auto entityChildrenIt = m_children.Find(current.entity);
                if (entityChildrenIt != m_children.end())
                {
                    for (Entity child : entityChildrenIt->second)
                    {
                        if (visited.Insert(child).second)
                        {
                            // Limit depth to prevent overflow (uint16_t max)
                            if (current.depth < std::numeric_limits<uint16_t>::max())
                            {
                                queue.emplace_back(child, static_cast<uint16_t>(current.depth + 1));
                            }
                        }
                    }
                }
            }
            
            cache.version = m_structureVersion.load(std::memory_order_acquire);
        }
        
        // Build ancestor cache for an entity
        void BuildAncestorCache(Entity entity, TraversalCache& cache) const
        {
            cache.Clear();
            
            Entity current = entity;
            uint16_t depth = 0;
            FlatSet<Entity, KeyHash> visited;
            visited.Reserve(16);  // Most hierarchies are shallow
            visited.Insert(entity);
            
            // Walk up the parent chain
            auto it = m_parents.Find(current);
            while (it != m_parents.end())
            {
                current = it->second;

                // Cycle detection. A corrupt save can install a cyclic parent map (Deserialize
                // writes it directly, unlike SetParent which rejects cycles), so this is a
                // recoverable condition, not a fatal invariant: report once, then bail gracefully.
                if (!ASTRA_ENSURE(visited.Insert(current).second, "Cycle detected in parent-child relationships"))
                {
                    break;
                }
                
                depth++;
                cache.entries.emplace_back(current, depth);
                
                // Limit depth to prevent overflow
                if (depth >= std::numeric_limits<uint16_t>::max())
                {
                    break;
                }
                
                it = m_parents.Find(current);
            }
            
            cache.version = m_structureVersion.load(std::memory_order_acquire);
        }

        // Get cached descendants for a root entity.
        // Returns a value snapshot copied under m_cacheMutex, never a reference into
        // the live cache map: the caches live in a non-pointer-stable FlatMap, so a
        // concurrent caller that inserts a new entry can rehash and dangle any
        // reference that escaped the lock (IM-5). Copying the TraversalCache (and its
        // owned entries vector) under the lock keeps the returned snapshot immune.
        TraversalCache GetDescendantsCached(Entity root) const
        {
            uint32_t currentVersion = m_structureVersion.load(std::memory_order_acquire);

            // First check with shared lock (allows concurrent reads)
            {
                std::shared_lock<std::shared_mutex> readLock(m_cacheMutex);
                auto it = m_descendantCaches.Find(root);
                if (it != m_descendantCaches.end() && it->second.IsValid(currentVersion))
                {
                    return it->second;  // copied under the shared lock
                }
            }

            // Need to rebuild - acquire exclusive lock
            {
                std::unique_lock<std::shared_mutex> writeLock(m_cacheMutex);
                // Double-check after acquiring write lock (another thread may have built it)
                auto& cache = m_descendantCaches[root];
                if (!cache.IsValid(currentVersion))
                {
                    BuildDescendantCache(root, cache);
                }
                return cache;  // copied under the exclusive lock
            }
        }

        // Get cached ancestors for an entity.
        // Returns a value snapshot copied under m_cacheMutex - see
        // GetDescendantsCached for why a reference must never escape the lock (IM-5).
        TraversalCache GetAncestorsCached(Entity entity) const
        {
            uint32_t currentVersion = m_structureVersion.load(std::memory_order_acquire);

            // First check with shared lock (allows concurrent reads)
            {
                std::shared_lock<std::shared_mutex> readLock(m_cacheMutex);
                auto it = m_ancestorCaches.Find(entity);
                if (it != m_ancestorCaches.end() && it->second.IsValid(currentVersion))
                {
                    return it->second;  // copied under the shared lock
                }
            }

            // Need to rebuild - acquire exclusive lock
            {
                std::unique_lock<std::shared_mutex> writeLock(m_cacheMutex);
                // Double-check after acquiring write lock (another thread may have built it)
                auto& cache = m_ancestorCaches[entity];
                if (!cache.IsValid(currentVersion))
                {
                    BuildAncestorCache(entity, cache);
                }
                return cache;  // copied under the exclusive lock
            }
        }
        
        static void InsertChildAt(ChildrenContainer& children, Entity child, std::size_t index)
        {
            const std::size_t at = std::min<std::size_t>(index, children.size());
            children.insert(children.begin() + static_cast<std::ptrdiff_t>(at), child);
        }
        // Increment version to invalidate all caches
        void IncrementVersion()
        {
            m_structureVersion.fetch_add(1, std::memory_order_release);
        }
    
        // Relationship management
        FlatMap<Entity, Entity, KeyHash> m_parents;              // child -> parent
        FlatMap<Entity, ChildrenContainer, KeyHash> m_children;  // parent -> children
        FlatMap<Entity, LinksContainer, KeyHash> m_links;        // entity -> linked entities
        
        // Traversal caches
        mutable FlatMap<Entity, TraversalCache, KeyHash> m_descendantCaches;
        mutable FlatMap<Entity, TraversalCache, KeyHash> m_ancestorCaches;

        // Mutex for thread-safe cache access (shared_mutex allows concurrent reads)
        mutable std::shared_mutex m_cacheMutex;

        // Version tracking for cache invalidation
        std::atomic<uint32_t> m_structureVersion{1};
        
        // Empty containers for const references
        static inline const ChildrenContainer s_emptyChildren{};
        static inline const LinksContainer s_emptyLinks{};

        template<typename... QueryArgs>
        friend class Relations;
    };
}