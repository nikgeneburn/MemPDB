#pragma once

#include <MemPDB/MemPDB.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace MemPDB::detail
{
    // Exactly sized character storage, left uninitialized.
    struct NameArena
    {
        std::unique_ptr<char[]> data;
        std::size_t             size = 0;

        NameArena() = default;
        explicit NameArena(std::size_t bytes) : data(new char[bytes]), size(bytes) {}
    };

    // Function or global. Names are stored back to back in table order, so a
    // record only says where its name starts: it ends where the next one begins.
    // Every non-empty table therefore ends with a sentinel record.
    struct SymbolRecord
    {
        uint32_t name; // offset into ParseResult::symbolNames
        uint32_t rva;
    };

    struct StructRecord
    {
        uint32_t name;       // offset into ParseResult::structNames; shared by duplicates
        uint32_t size;       // total size in bytes
        uint32_t firstField; // its fields end where those of the next record begin
        uint16_t nameLength; // a PDB record, and so any name in it, is below 64 KB
    };

    // Lookups binary search a guide first: the leading 8 characters of every
    // kGuideStep-th name, as an integer. It is small and contiguous, so finding the
    // right few records does not touch the names themselves.
    inline constexpr std::size_t kGuideStep = 16;

    struct ParseResult
    {
        std::vector<SymbolRecord>              functions;     // by name, plus sentinel
        std::vector<uint32_t>                  functionSizes; // empty if none is known
        std::vector<uint32_t>                  firstArgument; // per function, plus sentinel; empty if no arguments
        std::vector<Argument>                  arguments;
        std::vector<SymbolRecord>              globals;       // by name, plus sentinel
        std::vector<SymbolKind>                globalKinds;
        std::array<uint32_t, kSymbolKindCount> globalKindCounts{};
        std::vector<StructRecord>              structs;       // by name, plus sentinel
        std::vector<Field>                     fields;
        std::vector<uint64_t>                  functionGuide, globalGuide, structGuide;
        NameArena                              symbolNames;   // functions, then globals; padded, see Bytes.hpp
        NameArena                              structNames;   // padded as well
        NameArena                              memberStrings; // argument, field and type names, each stored once
        MemPDB::ParseInfo                      timing;

        std::size_t FunctionCount() const noexcept { return functions.empty() ? 0 : functions.size() - 1; }
        std::size_t GlobalCount()   const noexcept { return globals.empty()   ? 0 : globals.size() - 1; }
        std::size_t StructCount()   const noexcept { return structs.empty()   ? 0 : structs.size() - 1; }

        std::string_view FunctionName(std::size_t i) const noexcept { return SymbolName(functions, i); }
        std::string_view GlobalName(std::size_t i)   const noexcept { return SymbolName(globals, i); }
        std::string_view StructName(std::size_t i)   const noexcept
        {
            return { structNames.data.get() + structs[i].name, structs[i].nameLength };
        }

    private:
        std::string_view SymbolName(const std::vector<SymbolRecord>& table, std::size_t i) const noexcept
        {
            return { symbolNames.data.get() + table[i].name, table[i + 1].name - table[i].name };
        }
    };

    // The result owns all of its strings; rawPDB is not referenced afterwards.
    ParseResult ParsePDB(std::span<const std::byte> rawPDB,
                         const MemPDB::ParseOptions& options);
}
