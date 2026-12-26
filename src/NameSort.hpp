#pragma once

#include "Bytes.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

namespace MemPDB::detail
{
    // Sorting symbols with std::sort spends nearly all of its time in string
    // comparisons that chase two pointers and then walk a long shared prefix
    // ("??_C@_0...", "std::_Compressed_pair<..."). Here every item caches the 8
    // name bytes at the current depth as an integer: a range is sorted on that
    // integer alone, and only items that are still tied load their next 8 bytes.
    //
    // T is trivially copyable and has
    //     uint64_t    prefix;  // scratch for the sort, initially NameChunk(name)
    //     const char* name;    // NUL-terminated, kNamePadding readable bytes after

    template<typename T>
    void InsertionSortByPrefix(T* a, std::size_t n) noexcept
    {
        for (std::size_t i = 1; i < n; ++i)
        {
            if (a[i - 1].prefix <= a[i].prefix) continue;
            const T item = a[i];
            std::size_t j = i;
            do a[j] = a[j - 1];
            while (--j > 0 && item.prefix < a[j - 1].prefix);
            a[j] = item;
        }
    }

    // Stable LSD radix sort, one pass per prefix byte that actually varies.
    template<typename T>
    void RadixSortByPrefix(T* a, T* scratch, std::size_t n) noexcept
    {
        uint32_t counts[8][256] = {};
        for (std::size_t i = 0; i < n; ++i)
            for (unsigned b = 0; b < 8; ++b)
                ++counts[b][(a[i].prefix >> (8 * b)) & 0xFF];

        T* src = a;
        T* dst = scratch;
        for (unsigned b = 0; b < 8; ++b)
        {
            uint32_t* const count = counts[b];
            if (count[(src[0].prefix >> (8 * b)) & 0xFF] == n) continue;

            uint32_t next = 0;
            for (unsigned v = 0; v < 256; ++v) next += std::exchange(count[v], next);
            for (std::size_t i = 0; i < n; ++i)
                dst[count[(src[i].prefix >> (8 * b)) & 0xFF]++] = src[i];
            std::swap(src, dst);
        }
        if (src != a) std::memcpy(a, src, n * sizeof(T));
    }

    // Compares two names that agree in their first `depth` bytes.
    inline bool NameLess(const char* a, const char* b, std::size_t depth) noexcept
    {
        for (;; depth += 8)
        {
            const uint64_t ka = NameChunk(a + depth);
            const uint64_t kb = NameChunk(b + depth);
            if (ka != kb) return ka < kb;
            if ((ka & 0xFF) == 0) return false; // a zero byte means the names ended
        }
    }

    template<typename T>
    void InsertionSortByName(T* a, std::size_t n, std::size_t depth) noexcept
    {
        for (std::size_t i = 1; i < n; ++i)
        {
            const T item = a[i];
            std::size_t j = i;
            for (; j > 0 && NameLess(item.name, a[j - 1].name, depth); --j) a[j] = a[j - 1];
            a[j] = item;
        }
    }

    // Loads the next chunk of a run of names that agree in their first `depth`
    // bytes, skipping chunks that all of them share. Returns the depth of the
    // chunk that tells them apart, or 0 if the names are equal.
    template<typename T>
    std::size_t LoadDistinctChunk(T* a, std::size_t n, std::size_t depth) noexcept
    {
        constexpr std::size_t kAhead = 16;
        for (;; depth += 8)
        {
            const uint64_t first = NameChunk(a[0].name + depth);
            uint64_t differing = 0;
            for (std::size_t i = 0; i < n; ++i)
            {
                if (i + kAhead < n) Prefetch(a[i + kAhead].name + depth);
                a[i].prefix = NameChunk(a[i].name + depth);
                differing |= a[i].prefix ^ first;
            }
            if (differing) return depth;
            if ((first & 0xFF) == 0) return 0; // all ended
        }
    }

    // Stable: items with equal names keep their relative order.
    template<typename T>
    void SortByName(std::vector<T>& items)
    {
        constexpr std::size_t kInsertionMax = 96; // below this, radix setup dominates
        constexpr std::size_t kCompareMax   = 4;  // most ties are this short; just compare them
        constexpr std::size_t kAhead        = 24;

        struct Range { std::size_t begin, end, depth; };

        if (items.size() < 2) return;
        const std::unique_ptr<T[]> scratch(items.size() > kInsertionMax ? new T[items.size()] : nullptr);

        // Explicit stack: names can be 64 KB long, too deep for recursion.
        std::vector<Range> pending{ { 0, items.size(), 0 } };
        while (!pending.empty())
        {
            const Range range = pending.back();
            pending.pop_back();

            T* const          a = items.data() + range.begin;
            const std::size_t n = range.end - range.begin;
            if (n <= kInsertionMax) InsertionSortByPrefix(a, n);
            else                    RadixSortByPrefix(a, scratch.get(), n);

            for (std::size_t i = 0, j; i < n; i = j)
            {
                if (i + kAhead < n) Prefetch(a[i + kAhead].name + range.depth + 8);
                const uint64_t prefix = a[i].prefix;
                for (j = i + 1; j < n && a[j].prefix == prefix; ++j) {}
                if (j - i == 1 || (prefix & 0xFF) == 0) continue; // unique, or ended: duplicates

                if (j - i <= kCompareMax)
                    InsertionSortByName(a + i, j - i, range.depth + 8);
                else if (const std::size_t depth = LoadDistinctChunk(a + i, j - i, range.depth + 8))
                    pending.push_back({ range.begin + i, range.begin + j, depth });
            }
        }
    }
}
