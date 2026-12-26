#include "MSFReader.hpp"
#include "PDBFormat.hpp"

#include <MemPDB/MemPDB.hpp>

#include <algorithm>
#include <cstring>

namespace MemPDB::detail
{
    MSFReader::MSFReader(std::span<const std::byte> file)
        : file_(file)
    {
        if (file.size() < sizeof(MSFSuperBlock))
            throw Error("MSF: file too small for superblock");

        const auto sb = Load<MSFSuperBlock>(file.data());
        if (std::memcmp(sb.Magic, kMSFMagic, sizeof(kMSFMagic)) != 0)
            throw Error("MSF: invalid magic");
        if (sb.BlockSize == 0 || (sb.BlockSize & (sb.BlockSize - 1)) != 0)
            throw Error("MSF: invalid block size");
        if (uint64_t(sb.NumBlocks) * sb.BlockSize > file.size())
            throw Error("MSF: NumBlocks exceeds file size");
        blockSize_  = sb.BlockSize;
        blockCount_ = sb.NumBlocks;

        // ---- stream directory: itself scattered over the blocks in the block map ----
        if (sb.NumDirectoryBytes < sizeof(uint32_t) || sb.NumDirectoryBytes > file.size())
            throw Error("MSF: invalid stream directory size");
        const std::size_t dirBlocks =
            (std::size_t(sb.NumDirectoryBytes) + blockSize_ - 1) / blockSize_;
        if (sb.BlockMapAddr >= blockCount_)
            throw Error("MSF: block index out of range");
        if (dirBlocks * sizeof(uint32_t) > blockSize_)
            throw Error("MSF: block map block too small");

        const std::byte* blockMap = file.data() + std::size_t(sb.BlockMapAddr) * blockSize_;
        auto dirBlock = [&](std::size_t i)
        {
            const auto block = Load<uint32_t>(blockMap + i * sizeof(uint32_t));
            if (block >= blockCount_) throw Error("MSF: block index out of range");
            return block;
        };

        bool contiguous = true;
        for (std::size_t i = 0; i < dirBlocks; ++i)
            contiguous &= dirBlock(i) == dirBlock(0) + i;
        if (contiguous)
        {
            directory_ = file.subspan(std::size_t(dirBlock(0)) * blockSize_, sb.NumDirectoryBytes);
        }
        else
        {
            directoryCopy_.reserve(dirBlocks * blockSize_);
            for (std::size_t i = 0; i < dirBlocks; ++i)
            {
                const auto block = file.subspan(std::size_t(dirBlock(i)) * blockSize_, blockSize_);
                directoryCopy_.insert(directoryCopy_.end(), block.begin(), block.end());
            }
            directory_ = std::span<const std::byte>(directoryCopy_).first(sb.NumDirectoryBytes);
        }

        // ---- { count, sizes[count], blocks of stream 0, blocks of stream 1, ... } ----
        const auto count = Load<uint32_t>(directory_.data());
        if (count > directory_.size() / sizeof(uint32_t) - 1)
            throw Error("MSF: stream directory truncated");

        streams_.reserve(count);
        uint64_t blocks = (uint64_t(count) + 1) * sizeof(uint32_t);
        for (uint32_t i = 0; i < count; ++i)
        {
            auto size = Load<uint32_t>(directory_.data() + (std::size_t(i) + 1) * sizeof(uint32_t));
            if (size == kStreamDeleted) size = 0;
            if (size > file.size()) // listing blocks repeatedly would make a small file expand to GBs
                throw Error("MSF: stream larger than the file");
            streams_.push_back({ size, static_cast<uint32_t>(blocks) });

            blocks += (uint64_t(size) + blockSize_ - 1) / blockSize_ * sizeof(uint32_t);
            if (blocks > directory_.size())
                throw Error("MSF: stream directory truncated");
        }
    }

    std::span<const std::byte> MSFReader::RunAt(uint32_t stream, uint32_t offset, uint32_t end) const
    {
        const uint32_t firstIndex = offset / blockSize_;
        const uint32_t lastIndex  = (end - 1) / blockSize_;
        const uint32_t first      = BlockOf(stream, firstIndex);
        if (first >= blockCount_)
            throw Error("MSF: stream block index out of range");

        uint32_t blocks = 1;
        while (firstIndex + blocks <= lastIndex && first + blocks < blockCount_ &&
               BlockOf(stream, firstIndex + blocks) == first + blocks)
            ++blocks;

        const std::size_t skip     = offset % blockSize_;
        const std::size_t begin    = std::size_t(first) * blockSize_ + skip;
        const std::size_t readable = file_.size() - kNamePadding; // file >= superblock > padding
        if (begin >= readable) return {};
        return file_.subspan(begin, std::min({ std::size_t(end - offset),
                                               std::size_t(blocks) * blockSize_ - skip,
                                               readable - begin }));
    }

    std::byte* MSFReader::AllocateCopy(std::size_t size)
    {
        copies_.emplace_back(new std::byte[size + kNamePadding]);
        std::memset(copies_.back().get() + size, 0, kNamePadding);
        return copies_.back().get();
    }

    std::span<const std::byte> MSFReader::Keep(std::span<const std::byte> bytes)
    {
        std::byte* copy = AllocateCopy(bytes.size());
        std::memcpy(copy, bytes.data(), bytes.size());
        return { copy, bytes.size() };
    }

    std::span<const std::byte> MSFReader::Read(uint32_t stream, uint32_t offset, uint32_t size)
    {
        if (size == 0) return {};
        const uint32_t streamSize = StreamSize(stream);
        if (offset > streamSize || size > streamSize - offset)
            throw Error("MSF: read past end of stream");

        const std::span<const std::byte> run = RunAt(stream, offset, offset + size);
        if (run.size() == size) return run;

        std::byte* copy = AllocateCopy(size);
        for (uint32_t done = 0; done < size;)
        {
            const uint32_t block = BlockOf(stream, (offset + done) / blockSize_);
            if (block >= blockCount_)
                throw Error("MSF: stream block index out of range");
            const uint32_t skip  = (offset + done) % blockSize_;
            const uint32_t chunk = std::min(blockSize_ - skip, size - done);
            std::memcpy(copy + done, file_.data() + std::size_t(block) * blockSize_ + skip, chunk);
            done += chunk;
        }
        return { copy, size };
    }
}
