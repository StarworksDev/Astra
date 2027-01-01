#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <concepts>
#include <vector>
#include <span>
#include <bit>  // C++20 std::endian

#include "../Core/Base.hpp"
#include "../Entity/Entity.hpp"
#include "../Core/Result.hpp"
#include "../Core/Simd.hpp"
#include "SerializationError.hpp"

namespace Astra
{
    /**
     * CRC32 checksum utilities using SIMD when available
     */
    namespace Checksum
    {
        /**
         * Calculate CRC32 for a buffer
         * Uses hardware CRC32 instructions when available
         */
        inline uint32_t CRC32(const void* data, size_t size, uint32_t crc = 0)
        {
            const uint8_t* bytes = static_cast<const uint8_t*>(data);
            uint64_t result = crc;
            
            // Process 8 bytes at a time when possible
            while (size >= 8)
            {
                uint64_t value;
                std::memcpy(&value, bytes, sizeof(uint64_t));
                result = Simd::Ops::HashCombine(result, value);
                bytes += 8;
                size -= 8;
            }
            
            // Process remaining bytes
            if (size > 0)
            {
                uint64_t value = 0;
                std::memcpy(&value, bytes, size);
                result = Simd::Ops::HashCombine(result, value);
            }
            
            return static_cast<uint32_t>(result);
        }

        // ISA-independent checksum for archive format v2+. CRC32 above is kept
        // ONLY to verify v1 archives written by the same ISA.
        inline uint32_t Portable(const void* data, size_t size, uint32_t crc = 0)
        {
            const uint8_t* bytes = static_cast<const uint8_t*>(data);
            uint64_t result = crc;

            while (size >= 8)
            {
                uint64_t value;
                std::memcpy(&value, bytes, sizeof(uint64_t));
                result = Simd::Ops::PortableHashCombine(result, value);
                bytes += 8;
                size -= 8;
            }
            if (size > 0)
            {
                uint64_t value = 0;
                std::memcpy(&value, bytes, size);
                result = Simd::Ops::PortableHashCombine(result, value);
            }
            return static_cast<uint32_t>(result);
        }
    }

    /**
     * Binary format version history:
     * v1: Initial format (ISA-dependent checksum; size_t container sizes)
     * v2: Portable checksum; explicit uint64 container sizes; resource block
     * v3: Adds the root (zero-component) archetype record; v2 archives (which
     *     lack this record) remain readable via version-gated deserialize
     * v4: Persists per-chunk disabled-bit state (disabledCount + words) for
     *     each ASTRA_ENABLEABLE column, written immediately after that
     *     column's component array (Archetype::Serialize/Deserialize).
     *     Non-enableable columns write nothing (zero-cost, invariant 1).
     *     Pre-v4 archives never wrote this section; Deserialize skips reading
     *     it for them, so every enableable component loads enabled (chunks
     *     are already zero-init/all-enabled from construction).
     * v5: Per-column block compression when the header's compressionMode is
     *     LZ4 (each chunk-column becomes a WriteCompressedBlock/ReadCompressedBlock
     *     frame), orthogonal to per-element versioning. v5 archives written with
     *     compressionMode == None are layout-identical to v4 (inline per-element
     *     columns, uncompressed).
     * v6: ComponentStorage block between the archetype records and the
     *     relationship graph (storage policies, spec 2026-10-01 s8): one entry
     *     per non-empty Sparse set / Universal column, sorted by type hash --
     *     {hash, version, kind, flags, count} then entities (ascending id),
     *     values (per-element serializeVersioned), disabled bitmap; the payload
     *     is one WriteCompressedBlock frame per component under LZ4. Archetype
     *     records are unchanged. Loads are storage-agnostic: v5 and older
     *     archives (no block, every component a Table column) load unchanged.
     * v7: Every per-chunk column payload and every ComponentStorage entry
     *     payload is prefixed with a u64 byte length (under LZ4, the byte size
     *     of the whole WriteCompressedBlock frame, its two uint32 sizes
     *     included); the reader verifies it. v6 and older bodies are unchanged.
     *     The archetype record carries no mask words (their number depended on
     *     the saving build's component ceiling); v6 and older records keep them.
     */
    inline constexpr uint16_t BINARY_FORMAT_VERSION = 7;

    // Mask words per archetype record in archives older than kArchetypeCountRecordVersion.
    // Those records hold the saving build's whole component mask, so the count is that
    // build's ceiling divided by 64: 2 for the shipped 128-id build. A consumer whose old
    // archives came from a build with a raised ceiling defines its word count here.
    #ifndef ASTRA_LEGACY_ARCHIVE_MASK_WORDS
        #define ASTRA_LEGACY_ARCHIVE_MASK_WORDS 2u
    #endif

    // First format whose archetype record carries no mask words.
    inline constexpr uint16_t kArchetypeCountRecordVersion = 7;
    // Mask words an archetype record holds in an archive older than kArchetypeCountRecordVersion.
    inline constexpr std::size_t kLegacyArchiveMaskWords = ASTRA_LEGACY_ARCHIVE_MASK_WORDS;
    static_assert(kLegacyArchiveMaskWords >= 1 && kLegacyArchiveMaskWords <= 4,
                  "ASTRA_LEGACY_ARCHIVE_MASK_WORDS must be 1..4 (ids 0..255)");
    static_assert(kArchetypeCountRecordVersion <= BINARY_FORMAT_VERSION);
    inline constexpr char BINARY_MAGIC[6] = "ASTRA";
    
    /**
     * Compression modes for binary archives
     * Value of 0 means no compression, any other value indicates
     * both that compression is enabled and which algorithm to use
     */
    enum class CompressionMode : uint8_t
    {
        None = 0,      // No compression
        LZ4 = 1,       // LZ4 compression
        // Reserved for future algorithms (2 = zstd, etc.)
    };
    
    /**
     * Entity handle widths in bits. v7+ archives record the saving build's widths in
     * the header; v6 and older predate the field and are by definition 32/8/0.
     */
    struct EntityWidths
    {
        uint8_t entity;
        uint8_t version;
        uint8_t tag;
    };

    inline constexpr EntityWidths kBuildEntityWidths{
        static_cast<uint8_t>(ASTRA_ENTITY_BITS), static_cast<uint8_t>(ASTRA_ENTITY_VERSION_BITS), 0};
    inline constexpr EntityWidths kLegacyEntityWidths{32, 8, 0};

    /**
     * Header structure for binary archives
     * Aligned to 32 bytes for cache efficiency and future expansion
     */
    ASTRA_PACK_BEGIN
    struct BinaryHeader
    {
        char magic[5];               // "ASTRA" - 5 bytes
        uint16_t version;            // Format version - 2 bytes
        uint8_t endianness;          // 0 = little, 1 = big - 1 byte
        uint32_t archetypeCount;     // Number of archetypes - 4 bytes
        uint32_t entityCount;        // Total entity count - 4 bytes
        uint32_t dataChecksum;       // CRC32 of data after header - 4 bytes
        uint8_t compressionMode;     // CompressionMode enum - 1 byte
        uint8_t reserved[11];        // [0..2] = v7 entity/version/tag width triple; [3..10] reserved - 11 bytes
        // Total: 5 + 2 + 1 + 4 + 4 + 4 + 1 + 11 = 32 bytes
        
        BinaryHeader() noexcept
        {
            std::memcpy(magic, BINARY_MAGIC, 5);
            version = BINARY_FORMAT_VERSION;
            endianness = IsLittleEndian() ? 0 : 1;
            archetypeCount = 0;
            entityCount = 0;
            dataChecksum = 0;
            compressionMode = static_cast<uint8_t>(CompressionMode::None);
            std::memset(reserved, 0, sizeof(reserved));
            SetWidths(kBuildEntityWidths.entity, kBuildEntityWidths.version, kBuildEntityWidths.tag);
        }

        // reserved[0..2] = entity / version / tag bits of the saving build (v7+).
        [[nodiscard]] uint8_t EntityBits() const noexcept { return reserved[0]; }
        [[nodiscard]] uint8_t VersionBits() const noexcept { return reserved[1]; }
        [[nodiscard]] uint8_t TagBits() const noexcept { return reserved[2]; }
        void SetWidths(uint8_t e, uint8_t v, uint8_t t) noexcept { reserved[0] = e; reserved[1] = v; reserved[2] = t; }

        // The widths this archive was written with: the stamped ones from v7, 32/8/0 before.
        [[nodiscard]] EntityWidths ArchiveWidths() const noexcept
        {
            return version >= 7 ? EntityWidths{EntityBits(), VersionBits(), TagBits()} : kLegacyEntityWidths;
        }
        
        [[nodiscard]] bool IsValid() const noexcept
        {
            return std::memcmp(magic, BINARY_MAGIC, 5) == 0;
        }
        
        [[nodiscard]] bool IsVersionSupported() const noexcept
        {
            return version <= BINARY_FORMAT_VERSION;
        }
        
        [[nodiscard]] bool IsEndianCompatible() const noexcept
        {
            return endianness == (IsLittleEndian() ? 0 : 1);
        }
        
        [[nodiscard]] bool IsCompressed() const noexcept
        {
            return compressionMode != static_cast<uint8_t>(CompressionMode::None);
        }
        
        [[nodiscard]] CompressionMode GetCompressionMode() const noexcept
        {
            return static_cast<CompressionMode>(compressionMode);
        }
        
    private:
        [[nodiscard]] static constexpr bool IsLittleEndian() noexcept
        {
            // C++20 compliant endianness detection - no UB
            return std::endian::native == std::endian::little;
        }
    };
    ASTRA_PACK_END
    
    static_assert(sizeof(BinaryHeader) == 32, "BinaryHeader must be exactly 32 bytes");
    
    /**
     * Type trait to detect if a type has a Serialize method
     */
    template<typename T, typename Archive>
    concept HasSerializeMethod = requires(T& t, const T& ct, Archive& ar)
    {
        { t.Serialize(ar) } -> std::same_as<void>;
    } || requires(const T& ct, Archive& ar)
    {
        { ct.Serialize(ar) } -> std::same_as<void>;
    };
    
    /**
     * Base class for binary archive operations
     * Provides common functionality for both reading and writing
     */
    class BinaryArchive
    {
    public:
        BinaryArchive() = default;
        virtual ~BinaryArchive() = default;
        
        BinaryArchive(const BinaryArchive&) = delete;
        BinaryArchive& operator=(const BinaryArchive&) = delete;
        BinaryArchive(BinaryArchive&&) = default;
        BinaryArchive& operator=(BinaryArchive&&) = default;
        
        /**
         * Get the current archive version
         */
        [[nodiscard]] uint16_t GetVersion() const noexcept { return m_version; }
        
        /**
         * Check if we're in loading mode
         */
        [[nodiscard]] virtual bool IsLoading() const noexcept = 0;
        
        /**
         * Check if we're in saving mode
         */
        [[nodiscard]] bool IsSaving() const noexcept { return !IsLoading(); }
        
    protected:
        uint16_t m_version = BINARY_FORMAT_VERSION;
    };
    
    /**
     * Serialization traits for automatic type handling
     * Users can specialize this for their types to provide:
     * - Component version number
     * - Custom serialization logic
     * - Migration from old versions
     */
    template<typename T>
    struct SerializationTraits
    {
        // Type characteristics
        static constexpr bool IsTrivial = std::is_trivially_copyable_v<T>;
        static constexpr bool HasCustomSerializer = false;
        
        // Component version - increment when format changes
        static constexpr uint32_t Version = 1;
        
        // Minimum supported version for backward compatibility
        static constexpr uint32_t MinVersion = 1;
        
        // Default implementation for POD types
        template<typename Archive>
        static void Serialize(Archive& ar, T& value)
        {
            if constexpr (IsTrivial)
            {
                if (ar.IsLoading())
                {
                    ar.ReadBytes(&value, sizeof(T));
                }
                else
                {
                    ar.WriteBytes(&value, sizeof(T));
                }
            }
            else
            {
                static_assert(HasCustomSerializer, "Non-trivial type requires custom serialization");
            }
        }
    };
}
