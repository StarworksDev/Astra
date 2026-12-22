#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <type_traits>
#include <vector>

#include <Astra/Core/Tick.hpp>
#include <Astra/Core/WorkScheduler.hpp>

// No gtest macro may appear here: AstraBenchmark includes this header and does not link gtest.
namespace Astra::Testing
{
    struct RecordedCall
    {
        size_t begin;
        size_t end;
        uint32_t worker;
    };

    // Wraps `inner`, or with no inner runs every sub-range inline on the calling thread:
    // [0,count) is cut into consecutive [k*minBatch, (k+1)*minBatch) pieces (minBatch 0 => 1),
    // run in order with worker id k % workers. Every fn call is recorded.
    class RecordingScheduler final : public IWorkScheduler
    {
    public:
        explicit RecordingScheduler(uint32_t workers, std::shared_ptr<IWorkScheduler> inner = nullptr)
            : m_workers(workers == 0 ? 1u : workers), m_inner(std::move(inner))
        {
        }

        void ParallelFor(size_t count, size_t minBatch,
                         Mosaic::FunctionRef<void(size_t, size_t, uint32_t)> fn) override
        {
            if (count == 0)
                return;
            if (minBatch == 0)
                minBatch = 1;
            {
                std::lock_guard lock(m_mutex);
                ++m_dispatches;
            }

            auto record = [&](size_t begin, size_t end, uint32_t worker)
            {
                {
                    std::lock_guard lock(m_mutex);
                    m_calls.push_back({begin, end, worker});
                }
                fn(begin, end, worker);
            };

            if (m_inner)
            {
                m_inner->ParallelFor(count, minBatch, record);
                return;
            }
            uint32_t k = 0;
            for (size_t begin = 0; begin < count; begin += minBatch, ++k)
                record(begin, std::min(begin + minBatch, count), k % m_workers);
        }

        ASTRA_NODISCARD uint32_t WorkerCount() const noexcept override
        {
            return m_inner ? m_inner->WorkerCount() : m_workers;
        }

        // Returns the recorded calls and clears them.
        std::vector<RecordedCall> TakeCalls()
        {
            std::lock_guard lock(m_mutex);
            std::vector<RecordedCall> out;
            out.swap(m_calls);
            return out;
        }

        // ParallelFor calls with count > 0.
        ASTRA_NODISCARD size_t DispatchCount() const
        {
            std::lock_guard lock(m_mutex);
            return m_dispatches;
        }

    private:
        uint32_t m_workers;
        std::shared_ptr<IWorkScheduler> m_inner;
        mutable std::mutex m_mutex;
        std::vector<RecordedCall> m_calls;
        size_t m_dispatches = 0;
    };

    struct WorkDistribution
    {
        size_t total = 0;                 // entities visited
        size_t units = 0;                 // ParallelFor sub-range calls (1 when the walk ran inline)
        size_t maxUnit = 0;               // entities in the largest unit
        double maxShare = 0.0;            // maxUnit / total
        double maxOverMean = 0.0;         // maxUnit / (total / units)
        std::vector<size_t> unitEntities; // per recorded call, in call order
        std::vector<size_t> itemEntities; // per flat work item (factory index)
        bool overflow = false;            // an item index reached maxItems; the numbers are incomplete
    };

    namespace Detail
    {
        using ItemCounter = std::atomic<uint32_t>;

        inline void BumpIfCounter(ItemCounter* counter) noexcept
        {
            counter->fetch_add(1, std::memory_order_relaxed);
        }

        template<typename T>
        void BumpIfCounter(T&&) noexcept {}
    }

    // Runs view.ParallelForEachWithContext(since, factory, body) once. The factory returns a
    // pointer to the item's counter; the body increments it. Unit totals are the sums of the
    // items in each recorded call. An item index >= maxItems is not counted and sets
    // `overflow` (the caller checks it).
    template<typename ViewT>
    WorkDistribution MeasureWorkDistribution(ViewT& view, RecordingScheduler& sched,
                                             Astra::Tick since = 0, size_t maxItems = 1u << 16)
    {
        std::vector<Detail::ItemCounter> counters(maxItems);
        for (auto& c : counters)
            c.store(0, std::memory_order_relaxed);
        Detail::ItemCounter sink{0};
        std::atomic<bool> overflow{false};

        (void)sched.TakeCalls();
        const size_t dispatchesBefore = sched.DispatchCount();

        const size_t items = view.ParallelForEachWithContext(
            since,
            [&](uint32_t w) -> Detail::ItemCounter*
            {
                if (w >= maxItems)
                {
                    overflow.store(true, std::memory_order_relaxed);
                    return &sink;
                }
                return &counters[w];
            },
            [](Astra::Entity, auto&&... args) { (Detail::BumpIfCounter(args), ...); });

        WorkDistribution d;
        d.overflow = overflow.load();
        const size_t counted = std::min(items, maxItems);
        d.itemEntities.resize(counted);
        for (size_t i = 0; i < counted; ++i)
        {
            d.itemEntities[i] = counters[i].load(std::memory_order_relaxed);
            d.total += d.itemEntities[i];
        }

        const std::vector<RecordedCall> calls = sched.TakeCalls();
        if (sched.DispatchCount() == dispatchesBefore || calls.empty())
        {
            d.unitEntities.push_back(d.total);
        }
        else
        {
            for (const RecordedCall& call : calls)
            {
                size_t sum = 0;
                for (size_t i = call.begin; i < std::min(call.end, counted); ++i)
                    sum += d.itemEntities[i];
                d.unitEntities.push_back(sum);
            }
        }

        d.units = d.unitEntities.size();
        d.maxUnit = *std::max_element(d.unitEntities.begin(), d.unitEntities.end());
        if (d.total > 0)
        {
            d.maxShare = static_cast<double>(d.maxUnit) / static_cast<double>(d.total);
            d.maxOverMean = static_cast<double>(d.maxUnit) * static_cast<double>(d.units) /
                            static_cast<double>(d.total);
        }
        return d;
    }
}
