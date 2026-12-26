#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#if defined(_MSC_VER)
#include <stdlib.h> // _byteswap_uint64
#if defined(_M_X64) || defined(_M_IX86)
#include <xmmintrin.h> // _mm_prefetch
#endif
#define MEMPDB_FORCEINLINE __forceinline
#else
#define MEMPDB_FORCEINLINE inline __attribute__((always_inline))
#endif

namespace MemPDB::detail
{
    template<typename T>
    inline T Load(const void* p) noexcept
    {
        static_assert(std::is_trivially_copyable_v<T>);
        T v;
        std::memcpy(&v, p, sizeof(T));
        return v;
    }

    // Hints that p is about to be read. Visiting names in sorted order jumps all
    // over the PDB, and on large files waiting for memory dwarfs everything else.
    inline void Prefetch(const void* p) noexcept
    {
#if defined(__GNUC__) || defined(__clang__)
        __builtin_prefetch(p);
#elif defined(_M_X64) || defined(_M_IX86)
        _mm_prefetch(static_cast<const char*>(p), _MM_HINT_T0);
#else
        (void)p;
#endif
    }

    // ---- names, one 8-byte word at a time ----
    // These load whole words, so a name must be followed by kNamePadding
    // readable bytes. MSFReader and the name arenas guarantee that.
    inline constexpr std::size_t kNamePadding = 16;

    // Sets 0x80 in the zero bytes of a word. Only the lowest mark is reliable,
    // which is the one that matters: the first NUL of a little-endian load.
    inline uint64_t ZeroBytes(uint64_t v) noexcept
    {
        return (v - 0x0101010101010101ull) & ~v & 0x8080808080808080ull;
    }

    // The first `count` (0 to 8) bytes of a little-endian word.
    inline uint64_t FirstBytes(uint64_t v, std::size_t count) noexcept
    {
        return count >= 8 ? v : v & ((1ull << (8 * count)) - 1);
    }

    inline uint64_t ByteSwap(uint64_t v) noexcept
    {
#if defined(_MSC_VER)
        return _byteswap_uint64(v);
#else
        return __builtin_bswap64(v);
#endif
    }

    // strnlen.
    inline std::size_t NameLength(const char* s, std::size_t max) noexcept
    {
        for (std::size_t i = 0; i < max; i += 8)
        {
            if (const uint64_t zero = ZeroBytes(Load<uint64_t>(s + i)))
            {
                const std::size_t n = i + static_cast<std::size_t>(std::countr_zero(zero)) / 8;
                return n < max ? n : max;
            }
        }
        return max;
    }

    // Keeps the bytes of v below its first zero byte, given zero = ZeroBytes(v).
    inline uint64_t BeforeZero(uint64_t v, uint64_t zero) noexcept
    {
        return v & (((zero & (0 - zero)) >> 7) - 1); // all ones if there is none
    }

    struct NameHash
    {
        uint64_t    hash;
        std::size_t length;
    };

    // Hash over the words of a name, the last of which is padded with zeros. Every
    // name has such a last word, even if it is all padding.
    inline uint64_t MixName(uint64_t h, uint64_t word) noexcept
    {
        return (std::rotl(h, 23) ^ word) * 0x9E3779B97F4A7C15ull;
    }
    inline uint64_t FinishHash(uint64_t h) noexcept
    {
        h = (h ^ (h >> 32)) * 0x9E3779B97F4A7C15ull;
        return h ^ (h >> 32);
    }

    // strnlen and hash in a single pass. Runs once per struct member and proc,
    // where the call would cost a good part of what the work does.
    MEMPDB_FORCEINLINE NameHash HashName(const char* s, std::size_t max) noexcept
    {
        uint64_t h = 0;
        for (std::size_t i = 0;; i += 8)
        {
            const uint64_t word = FirstBytes(Load<uint64_t>(s + i), max - i);
            const uint64_t zero = ZeroBytes(word);
            h = MixName(h, BeforeZero(word, zero));
            if (zero)
                return { FinishHash(h), i + static_cast<std::size_t>(std::countr_zero(zero)) / 8 };
        }
    }

    inline bool SameBytes(const char* a, const char* b, std::size_t length) noexcept
    {
        for (; length > 8; a += 8, b += 8, length -= 8)
            if (Load<uint64_t>(a) != Load<uint64_t>(b)) return false;
        return FirstBytes(Load<uint64_t>(a) ^ Load<uint64_t>(b), length) == 0;
    }

    // First 8 bytes of a name as a big-endian integer, so that integer order is
    // lexicographic order. Bytes past the end of the name read as zero.
    inline uint64_t NameChunk(const char* s) noexcept // NUL-terminated
    {
        const uint64_t v = Load<uint64_t>(s);
        return ByteSwap(BeforeZero(v, ZeroBytes(v)));
    }
    inline uint64_t NameChunk(const char* s, std::size_t length) noexcept
    {
        return ByteSwap(FirstBytes(Load<uint64_t>(s), length));
    }

    // Copies a NUL-terminated name without its terminator and returns the end of
    // the copy. Up to 8 bytes past that end are overwritten.
    inline char* CopyName(char* dst, const char* src) noexcept
    {
        for (;; src += 8, dst += 8)
        {
            const uint64_t v = Load<uint64_t>(src);
            std::memcpy(dst, &v, sizeof(v));
            if (const uint64_t zero = ZeroBytes(v))
                return dst + std::countr_zero(zero) / 8;
        }
    }

    // The same, and hashes the name like HashName does.
    inline char* CopyName(char* dst, const char* src, uint64_t& hash) noexcept
    {
        uint64_t h = 0;
        for (;; src += 8, dst += 8)
        {
            const uint64_t v = Load<uint64_t>(src);
            std::memcpy(dst, &v, sizeof(v));
            const uint64_t zero = ZeroBytes(v);
            h = MixName(h, BeforeZero(v, zero));
            if (zero)
            {
                hash = FinishHash(h);
                return dst + std::countr_zero(zero) / 8;
            }
        }
    }
}
