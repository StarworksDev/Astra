#pragma once

#include <cstdint>

namespace Astra
{
    /**
     * Caps on what Registry::Load may build from one archive. Load treats archive bytes as
     * untrusted: every allocation it makes for the archive's content is checked against
     * these caps BEFORE it is made, and an archive that would pass one is refused with
     * SerializationError::LimitExceeded.
     *
     * Set through Registry::Config::loadLimits; the Load overloads without a Config use the
     * defaults below. Raise them for a trusted archive that legitimately needs more, lower
     * them to bound a load harder. The defaults are sized for untrusted input, not for the
     * largest world a program may hold: a caller that restores its own trusted data larger
     * than them (an engine's hot-reload restore of a big scene, for example) must set the
     * limits explicitly. A refused load logs which field to raise and the least value that
     * gets the load past the point where it stopped.
     */
    struct LoadLimits
    {
        // Archetypes the archive may create, the root included. A registry built with the
        // default ArchetypeChunkPool::Config holds at most maxChunks (4096) chunks, and every
        // archetype keeps at least one, so no archive saved from such a registry names more
        // than about 4096 archetypes; 16384 leaves four times that. Each archetype costs
        // several kilobytes before it holds an entity (its column table is sized for every
        // ComponentID), which is what lets a file of tiny empty archetype records amplify:
        // this cap bounds that cost to tens of megabytes.
        uint64_t maxArchetypes = 16384;

        // Bytes Load may hold at once for the archive's content: entity record segments,
        // archetypes, chunks, sparse and universal store pages, staged values, relationship
        // tables, values read into strings and containers, and the decompressed or copied
        // column payloads while they are decoded. A loaded world needs about its own
        // in-memory size, plus the largest payload being decoded at a time. 1 GiB loads any
        // archive the tests and benchmarks write with room to spare, and is a bound a game
        // can afford to lose to a hostile save; a larger world raises it.
        uint64_t maxBytes = uint64_t{1} << 30;
    };

    /**
     * The running account of one Load against its LoadLimits. Every allocation the load
     * makes for archive content is charged before it is made; a charge that would pass a
     * cap is refused, records which cap it hit, and every later charge is refused too, so a
     * refused load cannot creep forward. Memory released during the load (a decoded payload,
     * a discarded chunk) is credited back, so the account tracks what the load holds now.
     */
    class LoadBudget
    {
    public:
        enum class Cap : uint8_t { None, Bytes, Archetypes };

        explicit LoadBudget(const LoadLimits& limits) noexcept : m_limits(limits) {}

        LoadBudget(const LoadBudget&) = delete;
        LoadBudget& operator=(const LoadBudget&) = delete;

        // Records `bytes` more held memory. False, recording nothing, if that would pass
        // maxBytes or a cap was already hit.
        [[nodiscard]] bool ChargeBytes(uint64_t bytes) noexcept
        {
            if (m_exceeded != Cap::None)
                return false;
            if (bytes > m_limits.maxBytes - m_bytes)
                return Refuse(Cap::Bytes, bytes);
            m_bytes += bytes;
            if (m_bytes > m_peakBytes)
                m_peakBytes = m_bytes;
            return true;
        }

        // Credits back memory the load has freed. Never below zero: a release of memory
        // charged before an earlier refusal, or never charged, is clamped.
        void ReleaseBytes(uint64_t bytes) noexcept
        {
            m_bytes = bytes > m_bytes ? 0 : m_bytes - bytes;
        }

        // Records `count` more archetypes, each also charged `bytesEach` held bytes.
        [[nodiscard]] bool ChargeArchetypes(uint64_t count, uint64_t bytesEach) noexcept
        {
            if (m_exceeded != Cap::None)
                return false;
            if (count > m_limits.maxArchetypes - m_archetypes)
                return Refuse(Cap::Archetypes, count);
            // count <= maxArchetypes here; a product past UINT64_MAX cannot fit maxBytes either.
            const uint64_t bytes = bytesEach != 0 && count > UINT64_MAX / bytesEach ? UINT64_MAX : count * bytesEach;
            if (!ChargeBytes(bytes))
                return false;
            m_archetypes += count;
            return true;
        }

        // True if `bytes` more could be charged now. Charges nothing: for refusing a
        // declared count early, before the work that would charge it piece by piece.
        [[nodiscard]] bool CanCharge(uint64_t bytes) const noexcept
        {
            return m_exceeded == Cap::None && bytes <= m_limits.maxBytes - m_bytes;
        }

        [[nodiscard]] bool Exceeded() const noexcept { return m_exceeded != Cap::None; }
        [[nodiscard]] Cap ExceededCap() const noexcept { return m_exceeded; }
        // The charge that was refused (bytes, or an archetype count), for the error log.
        [[nodiscard]] uint64_t RefusedRequest() const noexcept { return m_refusedRequest; }
        // What the refused charge would have brought the exceeded cap's account to, at the
        // moment it was refused: bytes held at once, or archetypes created. The load stops
        // at that charge, so this is a lower bound on its need: the least value of the cap
        // that lets it get further. (Memory released while the refused load unwinds does
        // not lower it.)
        [[nodiscard]] uint64_t NeededAtLeast() const noexcept { return m_neededAtLeast; }
        [[nodiscard]] uint64_t HeldBytes() const noexcept { return m_bytes; }
        [[nodiscard]] uint64_t PeakBytes() const noexcept { return m_peakBytes; }
        [[nodiscard]] uint64_t Archetypes() const noexcept { return m_archetypes; }
        [[nodiscard]] const LoadLimits& Limits() const noexcept { return m_limits; }

    private:
        bool Refuse(Cap cap, uint64_t request) noexcept
        {
            const uint64_t counted = cap == Cap::Archetypes ? m_archetypes : m_bytes;
            m_exceeded = cap;
            m_refusedRequest = request;
            m_neededAtLeast = request > UINT64_MAX - counted ? UINT64_MAX : counted + request;
            return false;
        }

        LoadLimits m_limits;
        uint64_t m_bytes = 0;
        uint64_t m_peakBytes = 0;
        uint64_t m_archetypes = 0;
        uint64_t m_refusedRequest = 0;
        uint64_t m_neededAtLeast = 0;
        Cap m_exceeded = Cap::None;
    };

    // Saturating a * b + c for charge sizes computed from archive counts: a product that
    // overflows can never fit a budget, so it saturates to a value every budget refuses.
    [[nodiscard]] constexpr uint64_t LoadChargeOf(uint64_t a, uint64_t b, uint64_t c = 0) noexcept
    {
        if (b != 0 && a > (UINT64_MAX - c) / b)
            return UINT64_MAX;
        return a * b + c;
    }
}
