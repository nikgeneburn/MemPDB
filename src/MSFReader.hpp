#pragma once

#include "Bytes.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace MemPDB::detail
{
    // Reads the streams of an MSF (PDB) file in place.
    //
    // A stream is a list of file blocks. Linkers lay them out almost entirely in
    // order, so even a stream of many MB is just a few contiguous runs. Streams
    // are therefore never assembled as a whole: callers get pointers into the
    // file, and only a range that crosses from one run into the next is copied.
    //
    // Memory handed out lives as long as both the reader and the file buffer,
    // and is followed by kNamePadding readable bytes.
    class MSFReader
    {
    public:
        explicit MSFReader(std::span<const std::byte> file);

        uint32_t StreamCount() const noexcept { return static_cast<uint32_t>(streams_.size()); }

        // Size in bytes; 0 if the stream is deleted, empty or does not exist.
        uint32_t StreamSize(uint32_t stream) const noexcept
        {
            return stream < streams_.size() ? streams_[stream].size : 0;
        }

        // Bytes [offset, offset + size) of a stream.
        std::span<const std::byte> Read(uint32_t stream, uint32_t offset, uint32_t size);

        // Copies bytes into zero-padded memory owned by the reader.
        std::span<const std::byte> Keep(std::span<const std::byte> bytes);

        // Calls fn(kind, payload) for each length-prefixed CodeView record in
        // [pos, end) of a stream, stopping at the first malformed one.
        template<typename Fn>
        void ForEachRecord(uint32_t stream, uint32_t pos, uint32_t end, Fn&& fn)
        {
            while (end - pos >= 4)
            {
                const std::span<const std::byte> run = RunAt(stream, pos, end);
                std::size_t at = 0;
                while (run.size() - at >= 4)
                {
                    // Hardware prefetchers do not look past the end of a 4 KB page.
                    Prefetch(run.data() + std::min<std::size_t>(at + 2048, run.size()));
                    const std::size_t len = Load<uint16_t>(run.data() + at);
                    if (len < 2) return;
                    if (len + 2 > run.size() - at) break;
                    fn(Load<uint16_t>(run.data() + at + 2), run.subspan(at + 4, len - 2));
                    at += len + 2;
                }
                pos += static_cast<uint32_t>(at);
                if (end - pos < 4) return;

                // The next record leaves this run.
                const uint32_t len = Load<uint16_t>(Read(stream, pos, 2).data());
                if (len < 2 || len + 2 > end - pos) return;
                const std::span<const std::byte> record = Read(stream, pos, len + 2);
                fn(Load<uint16_t>(record.data() + 2), record.subspan(4));
                pos += len + 2;
            }
        }

    private:
        struct Stream
        {
            uint32_t size;
            uint32_t blocks; // offset of its block list in directory_
        };

        std::span<const std::byte>                file_;
        std::span<const std::byte>                directory_;
        std::vector<std::byte>                    directoryCopy_; // used if its blocks are scattered
        std::vector<Stream>                       streams_;
        std::vector<std::unique_ptr<std::byte[]>> copies_;
        uint32_t                                  blockSize_  = 0;
        uint32_t                                  blockCount_ = 0;

        uint32_t   BlockOf(uint32_t stream, uint32_t index) const noexcept
        {
            return Load<uint32_t>(directory_.data() + streams_[stream].blocks
                                  + std::size_t(index) * sizeof(uint32_t));
        }
        std::byte* AllocateCopy(std::size_t size);

        // Longest contiguous piece of [offset, end) that starts at `offset`. May
        // be empty at the very end of the file, where the padding would be missing.
        std::span<const std::byte> RunAt(uint32_t stream, uint32_t offset, uint32_t end) const;
    };
}
