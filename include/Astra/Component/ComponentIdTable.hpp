#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <utility>

#include "../Core/Base.hpp"
#include "../Core/Assert.hpp"
#include "Component.hpp"

namespace Astra
{
    // An id-indexed table with a fast hot page and lazily allocated cold pages.
    //
    // Slots never move: a pointer to a slot stays valid until the table is destroyed or
    // cleared. Ids below kHotComponentThreshold index the inline hot page; every higher
    // id lives in a page of kPageSize slots, allocated by the first GetOrCreate that
    // reaches it and published through an atomic pointer.
    //
    // Threading: Find may run on any thread while one other thread calls GetOrCreate
    // under the owner's lock (a page is fully constructed before its pointer is
    // published with release order, and Find loads it with acquire order). GetOrCreate,
    // Clear, the moves and the destructor must be serialized by the owner. The table
    // only publishes pages; what a slot's T holds, and how readers see writes to it, is
    // the owner's business.
    template<typename T>
    class ComponentIdTable
    {
    public:
        static constexpr std::size_t kPageSize = kHotComponentThreshold;
        // Cold pages cover ids kPageSize .. 65535; INVALID_COMPONENT's slot exists in the
        // last page but Find and GetOrCreate never hand it out.
        static constexpr std::size_t kPageCount = (std::size_t(INVALID_COMPONENT) + 1) / kPageSize - 1;
        static_assert((std::size_t(INVALID_COMPONENT) + 1) % kPageSize == 0,
                      "the cold pages must tile the id space exactly");

        ComponentIdTable() = default;

        ~ComponentIdTable() { DeletePages(); }

        ComponentIdTable(const ComponentIdTable&) = delete;
        ComponentIdTable& operator=(const ComponentIdTable&) = delete;

        // Moves the hot slots and steals the cold pages; the source keeps value-initialized
        // hot slots and no pages. Single-threaded.
        ComponentIdTable(ComponentIdTable&& other) noexcept
        {
            StealFrom(other);
        }

        ComponentIdTable& operator=(ComponentIdTable&& other) noexcept
        {
            if (this != &other)
            {
                DeletePages();
                StealFrom(other);
            }
            return *this;
        }

        // The slot of `id`, or nullptr for INVALID_COMPONENT and for a cold id whose page
        // was never allocated. A hot id always has a slot.
        ASTRA_NODISCARD ASTRA_FORCEINLINE T* Find(ComponentID id) noexcept
        {
            if (id < kPageSize) ASTRA_LIKELY
                return &m_hot[id];
            return FindCold(id);
        }

        ASTRA_NODISCARD ASTRA_FORCEINLINE const T* Find(ComponentID id) const noexcept
        {
            if (id < kPageSize) ASTRA_LIKELY
                return &m_hot[id];
            return const_cast<ComponentIdTable*>(this)->FindCold(id);
        }

        // The slot of `id`, allocating its page if needed. `id` must not be
        // INVALID_COMPONENT. Serialized by the owner.
        T& GetOrCreate(ComponentID id)
        {
            ASTRA_ASSERT(id != INVALID_COMPONENT, "ComponentIdTable::GetOrCreate(INVALID_COMPONENT)");
            if (id < kPageSize) ASTRA_LIKELY
                return m_hot[id];
            return CreateCold(id);
        }

        // fn(ComponentID, T&) for every slot that exists, in ascending id order: the hot
        // page, then each allocated cold page. INVALID_COMPONENT is skipped.
        template<typename Fn>
        void ForEachAllocated(Fn&& fn)
        {
            ForEachImpl(*this, fn);
        }

        template<typename Fn>
        void ForEachAllocated(Fn&& fn) const
        {
            ForEachImpl(*this, fn);
        }

        // Value-initializes every hot slot again and deletes every cold page.
        // Single-threaded: no reader may hold a slot pointer across it.
        void Clear()
        {
            for (std::size_t i = 0; i < kPageSize; ++i)
            {
                std::destroy_at(&m_hot[i]);
                std::construct_at(&m_hot[i]);
            }
            DeletePages();
        }

        ASTRA_NODISCARD std::size_t AllocatedColdPages() const noexcept
        {
            std::size_t n = 0;
            for (const auto& page : m_pages)
            {
                if (page.load(std::memory_order_relaxed) != nullptr)
                    ++n;
            }
            return n;
        }

    private:
        static constexpr std::size_t PageOf(ComponentID id) noexcept { return std::size_t(id) / kPageSize - 1; }

        ASTRA_NOINLINE T* FindCold(ComponentID id) noexcept
        {
            if (id == INVALID_COMPONENT) ASTRA_UNLIKELY
                return nullptr;
            T* page = m_pages[PageOf(id)].load(std::memory_order_acquire);
            return page != nullptr ? &page[std::size_t(id) % kPageSize] : nullptr;
        }

        ASTRA_NOINLINE T& CreateCold(ComponentID id)
        {
            std::atomic<T*>& slot = m_pages[PageOf(id)];
            T* page = slot.load(std::memory_order_relaxed);
            if (page == nullptr)
            {
                page = new T[kPageSize]();
                slot.store(page, std::memory_order_release);
            }
            return page[std::size_t(id) % kPageSize];
        }

        template<typename Self, typename Fn>
        static void ForEachImpl(Self& self, Fn& fn)
        {
            for (std::size_t i = 0; i < kPageSize; ++i)
                fn(static_cast<ComponentID>(i), self.m_hot[i]);
            for (std::size_t p = 0; p < kPageCount; ++p)
            {
                auto* page = self.m_pages[p].load(std::memory_order_acquire);
                if (page == nullptr)
                    continue;
                const std::size_t base = (p + 1) * kPageSize;
                for (std::size_t i = 0; i < kPageSize; ++i)
                {
                    const std::size_t id = base + i;
                    if (id == std::size_t(INVALID_COMPONENT))
                        break;
                    fn(static_cast<ComponentID>(id), page[i]);
                }
            }
        }

        void DeletePages() noexcept
        {
            for (auto& page : m_pages)
            {
                delete[] page.load(std::memory_order_relaxed);
                page.store(nullptr, std::memory_order_relaxed);
            }
        }

        void StealFrom(ComponentIdTable& other) noexcept
        {
            for (std::size_t i = 0; i < kPageSize; ++i)
                m_hot[i] = std::move(other.m_hot[i]);
            for (std::size_t p = 0; p < kPageCount; ++p)
            {
                m_pages[p].store(other.m_pages[p].load(std::memory_order_relaxed), std::memory_order_relaxed);
                other.m_pages[p].store(nullptr, std::memory_order_relaxed);
            }
            other.Clear();
        }

        T m_hot[kPageSize]{};
        std::atomic<T*> m_pages[kPageCount]{};   // page p holds ids [kPageSize * (p + 1), kPageSize * (p + 2))
    };
}
