#include "PDBParser.hpp"
#include "Bytes.hpp"
#include "MSFReader.hpp"
#include "NameSort.hpp"
#include "PDBFormat.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace MemPDB::detail
{
    namespace
    {
        using Clock = std::chrono::high_resolution_clock;

        constexpr uint32_t kTPIStream = 2;
        constexpr uint32_t kDBIStream = 3;
        constexpr uint32_t kIPIStream = 4;

        // Run f(0..n-1). When parallel is requested and worthwhile, fan out across
        // hardware threads with an atomic work counter; otherwise run inline.
        template<typename F>
        void ParallelFor(std::size_t n, bool parallel, F&& f)
        {
            const unsigned hw = std::thread::hardware_concurrency();
            if (!parallel || hw <= 1 || n <= 1)
            {
                for (std::size_t i = 0; i < n; ++i) f(i);
                return;
            }

            const unsigned workers =
                std::min<unsigned>(hw, static_cast<unsigned>(n));
            std::atomic<std::size_t> next{ 0 };
            auto run = [&]
            {
                for (;;)
                {
                    const std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
                    if (i >= n) break;
                    f(i);
                }
            };

            std::vector<std::thread> pool;
            pool.reserve(workers - 1);
            for (unsigned k = 1; k < workers; ++k) pool.emplace_back(run);
            run();
            for (auto& t : pool) t.join();
        }

        // Categorize a data symbol from its MSVC decorated name. This is a few
        // byte comparisons -- run once per data symbol inside the symbol scan,
        // so it adds no pass and no allocation.
        //   ??_7 vftable   ??_8 vbtable   ??_C string   ??_R0..R4 RTTI
        //   ?name@@3..      global variable (trailing B/D => const-qualified)
        inline MemPDB::SymbolKind ClassifyGlobal(std::string_view n) noexcept
        {
            const std::size_t sz = n.size();
            if (sz >= 4 && n[0] == '?' && n[1] == '?' && n[2] == '_')
            {
                switch (n[3])
                {
                case '7': return MemPDB::SymbolKind::Vtable;
                case '8': return MemPDB::SymbolKind::VbTable;
                case 'C': return MemPDB::SymbolKind::StringLiteral;
                case 'R': return MemPDB::SymbolKind::Rtti;
                default:  return MemPDB::SymbolKind::Unknown;
                }
            }
            if (sz >= 1 && n[0] == '?')
            {
                // ?name@@3<type><cv>: the final char is the variable's own cv
                // class (A none, B const, C volatile, D const volatile).
                const char last = n[sz - 1];
                if (last == 'B' || last == 'D') return MemPDB::SymbolKind::Constant;
                return MemPDB::SymbolKind::Variable;
            }
            return MemPDB::SymbolKind::Variable; // undecorated / C symbol
        }

        // CodeView numeric leaf: a u16 below 0x8000 is the value itself, anything
        // else tags the number that follows it. Returns false if truncated.
        bool ReadNumeric(const std::byte*& p, const std::byte* end, uint64_t& value) noexcept
        {
            if (end - p < 2) return false;
            const uint16_t tag = Load<uint16_t>(p);
            p += 2;
            value = tag;
            if (tag < kLF_NUMERIC_START) return true;

            // char, short, ushort, long, ulong, real32/64/80/128, quad, uquad
            static constexpr uint8_t kSizes[] = { 1, 2, 2, 4, 4, 4, 8, 10, 16, 8, 8 };
            value = 0;
            const std::size_t type = tag - kLF_NUMERIC_START;
            if (type >= std::size(kSizes)) return true;
            if (static_cast<std::size_t>(end - p) < kSizes[type]) return false;
            switch (type)
            {
            case 0:           value = static_cast<uint64_t>(Load<int8_t>(p)); break;
            case 1: case 2:   value = Load<uint16_t>(p); break;
            case 3: case 4:   value = Load<uint32_t>(p); break;
            case 9: case 10:  value = Load<uint64_t>(p); break;
            default:          break; // floating point
            }
            p += kSizes[type];
            return true;
        }

        // NUL-terminated name; an unterminated one ends with its record.
        std::string_view ReadName(const std::byte*& p, const std::byte* end) noexcept
        {
            const auto*       s   = reinterpret_cast<const char*>(p);
            const std::size_t max = p < end ? static_cast<std::size_t>(end - p) : 0;
            const std::size_t n   = NameLength(s, max);
            p += std::min(n + 1, max);
            return { s, n };
        }

        // ---- sections ---------------------------------------------------------

        struct SectionTable
        {
            std::vector<uint32_t> rvaBase;

            uint32_t Resolve(uint16_t seg, uint32_t off) const noexcept
            {
                if (seg == 0 || seg > rvaBase.size()) return 0;
                return rvaBase[seg - 1] + off;
            }
        };

        SectionTable LoadSections(MSFReader& msf, const DBIStreamHeader& dbi)
        {
            // The DBI stream ends with a list of optional debug streams; the 6th
            // one holds the image's section headers.
            const int64_t entry = int64_t(sizeof(DBIStreamHeader)) + dbi.ModInfoSize
                                + dbi.SectionContributionSize + dbi.SectionMapSize
                                + dbi.SourceInfoSize + dbi.TypeServerMapSize
                                + dbi.ECSubstreamSize + 5 * int64_t(sizeof(uint16_t));

            SectionTable table;
            if (dbi.OptionalDbgHeaderSize < static_cast<int32_t>(sizeof(uint16_t) * 6) ||
                entry < 0 || entry + 2 > int64_t(msf.StreamSize(kDBIStream)))
                return table;

            const auto stream =
                Load<uint16_t>(msf.Read(kDBIStream, static_cast<uint32_t>(entry), 2).data());
            if (stream == 0xFFFF) return table; // not present
            const auto headers = msf.Read(stream, 0, msf.StreamSize(stream));
            const std::size_t count = headers.size() / sizeof(SectionHeader);
            table.rvaBase.reserve(count);
            for (std::size_t i = 0; i < count; ++i)
                table.rvaBase.push_back(
                    Load<SectionHeader>(headers.data() + i * sizeof(SectionHeader)).VirtualAddress);
            return table;
        }

        template<typename NameAt>
        std::vector<uint64_t> BuildGuide(std::size_t count, NameAt nameAt)
        {
            std::vector<uint64_t> guide;
            guide.reserve((count + kGuideStep - 1) / kGuideStep);
            for (std::size_t i = 0; i < count; i += kGuideStep)
            {
                const std::string_view name = nameAt(i);
                guide.push_back(NameChunk(name.data(), name.size()));
            }
            return guide;
        }

        // ---- public symbols ---------------------------------------------------

        struct SymbolKey
        {
            uint64_t    prefix;
            const char* name; // inside its S_PUB32 record, right after the fixed fields

            PublicSym32Payload Symbol() const noexcept
            {
                return Load<PublicSym32Payload>(name - sizeof(PublicSym32Payload));
            }
        };

        struct PublicSymbols
        {
            std::vector<SymbolKey> keys;
            std::size_t            functionCount     = 0;
            std::size_t            functionNameBytes = 0; // both exact for well-formed records,
            std::size_t            globalNameBytes   = 0; // and never too low
        };

        // Length of the name that fills the last `max` bytes of a symbol record.
        // Records are padded to 4 bytes, so its terminator is in the last word and
        // there is no need to read the rest. The result is `max` if there is none,
        // and too high if a malformed name has a NUL further up.
        std::size_t SymbolNameLength(const char* name, std::size_t max) noexcept
        {
            if (max >= 4)
            {
                const auto     tail = Load<uint32_t>(name + max - 4);
                const uint32_t zero = (tail - 0x01010101u) & ~tail & 0x80808080u;
                if (zero) return max - 4 + static_cast<std::size_t>(std::countr_zero(zero)) / 8;
            }
            return NameLength(name, max);
        }

        // Each S_PUB32 record carries a PublicSymFlags field:
        //   fFunction (0x2) set   -> callable function -> function table
        //   fFunction (0x2) clear -> data symbol       -> global table
        PublicSymbols ScanPublics(MSFReader& msf, const DBIStreamHeader& dbi,
                                  const SectionTable& sections,
                                  const MemPDB::ParseOptions& opts, std::size_t& seen)
        {
            PublicSymbols out;
            const uint32_t bytes = msf.StreamSize(dbi.SymRecordStream);

            // The publics stream has a u32 per public symbol in its address map,
            // whose byte size is the second header field. The record stream mixes
            // in other symbol kinds, so its size says little about the count.
            if (msf.StreamSize(dbi.PublicStreamIndex) >= 8)
            {
                try
                {
                    const auto addressMap = Load<uint32_t>(msf.Read(dbi.PublicStreamIndex, 4, 4).data());
                    const auto minRecord  = static_cast<uint32_t>(4 + sizeof(PublicSym32Payload));
                    out.keys.reserve(std::min(addressMap / 4, bytes / minRecord));
                }
                catch (const Error&) { /* damaged, but nothing else in it is needed */ }
            }

            msf.ForEachRecord(dbi.SymRecordStream, 0, bytes,
                [&](uint16_t kind, std::span<const std::byte> payload)
                {
                    if (kind != kS_PUB32) return;
                    if (payload.size() < sizeof(PublicSym32Payload) + 1) return;
                    ++seen;

                    const auto sym = Load<PublicSym32Payload>(payload.data());
                    if (sections.Resolve(sym.Segment, sym.Offset) == 0) return;
                    const bool isFunction = (sym.PublicSymFlags & kPubSymFlag_Function) != 0;
                    if (isFunction ? !opts.ResolveFunctions : !opts.ResolveGlobals) return;

                    const std::size_t max = payload.size() - sizeof(PublicSym32Payload);
                    const char* name =
                        reinterpret_cast<const char*>(payload.data()) + sizeof(PublicSym32Payload);
                    const std::size_t length = SymbolNameLength(name, max);
                    if (length == max) // unterminated: the padding of a copy ends it
                        name = reinterpret_cast<const char*>(msf.Keep(payload).data())
                             + sizeof(PublicSym32Payload);

                    if (isFunction)
                    {
                        ++out.functionCount;
                        out.functionNameBytes += length;
                    }
                    else
                    {
                        const MemPDB::SymbolKind symbolKind = ClassifyGlobal({ name, length });
                        if (!(opts.GlobalKindMask & KindBit(symbolKind))) return;
                        out.globalNameBytes += length;
                    }
                    out.keys.push_back({ NameChunk(name), name });
                });
            return out;
        }

        // Splits the sorted symbols into the function and global tables and copies
        // their names next to each other.
        void BuildSymbolTables(const PublicSymbols& symbols, const SectionTable& sections,
                               uint32_t kindMask, ParseResult& out)
        {
            const std::size_t globalCount = symbols.keys.size() - symbols.functionCount;
            if (symbols.functionCount) out.functions.reserve(symbols.functionCount + 1);
            if (globalCount)
            {
                out.globals.reserve(globalCount + 1);
                out.globalKinds.reserve(globalCount);
            }
            if (symbols.keys.empty()) return;

            // CopyName overshoots, so the last function name must not run into the
            // first global one. All offsets fit: the names come from one stream.
            const std::size_t globalNames = symbols.functionNameBytes + kNamePadding;
            out.symbolNames = NameArena(globalNames + symbols.globalNameBytes + kNamePadding);

            char* const base     = out.symbolNames.data.get();
            char*       function = base;
            char*       global   = base + globalNames;
            constexpr std::size_t kAhead = 16;
            for (std::size_t i = 0; i < symbols.keys.size(); ++i)
            {
                if (i + kAhead < symbols.keys.size())
                {
                    Prefetch(symbols.keys[i + kAhead].name);
                    Prefetch(symbols.keys[i + kAhead].name + 64);
                }
                const SymbolKey&         key = symbols.keys[i];
                const PublicSym32Payload sym = key.Symbol();
                const uint32_t rva = sections.Resolve(sym.Segment, sym.Offset);
                if (sym.PublicSymFlags & kPubSymFlag_Function)
                {
                    out.functions.push_back({ static_cast<uint32_t>(function - base), rva });
                    function = CopyName(function, key.name);
                }
                else
                {
                    char* const end = CopyName(global, key.name);
                    const MemPDB::SymbolKind kind =
                        ClassifyGlobal({ global, static_cast<std::size_t>(end - global) });
                    if (!(kindMask & KindBit(kind))) continue; // the scan misjudged a malformed name
                    out.globals.push_back({ static_cast<uint32_t>(global - base), rva });
                    out.globalKinds.push_back(kind);
                    ++out.globalKindCounts[static_cast<unsigned>(kind)];
                    global = end;
                }
            }
            if (symbols.functionCount) out.functions.push_back({ static_cast<uint32_t>(function - base), 0 });
            if (globalCount)           out.globals.push_back({ static_cast<uint32_t>(global - base), 0 });
            out.functionGuide = BuildGuide(out.FunctionCount(), [&](std::size_t i) { return out.FunctionName(i); });
            out.globalGuide   = BuildGuide(out.GlobalCount(),   [&](std::size_t i) { return out.GlobalName(i); });
        }

        // ---- module streams ---------------------------------------------------

        // Finds functions by address, to match them with the procs in the module
        // streams. Those have undecorated names, so for C++ the names do not match.
        // Several functions can be at one address: aliases, and functions that the
        // linker folded into one because their code is the same.
        class FunctionsByAddress
        {
        public:
            static constexpr uint32_t kNone = ~0u;

            explicit FunctionsByAddress(const ParseResult& tables)
                : first_(tables.FunctionCount()),
                  slots_(std::bit_ceil(first_.size() + first_.size() / 2 + 2)),
                  shift_(32 - std::countr_zero(slots_.size()))
            {
                for (std::size_t i = 0; i < first_.size(); ++i)
                {
                    const uint32_t rva  = tables.functions[i].rva;
                    Slot&          slot = slots_[SlotOf(rva)];
                    if (slot.rva == 0) slot = { rva, static_cast<uint32_t>(i) };
                    first_[i] = slot.function;
                }
            }

            // The first function at an address, or kNone.
            uint32_t Find(uint32_t rva) const noexcept { return slots_[SlotOf(rva)].function; }

            // The first function at the address of the given one.
            uint32_t First(std::size_t function) const noexcept { return first_[function]; }

        private:
            struct Slot
            {
                uint32_t rva      = 0; // no function is at 0, so that marks an empty slot
                uint32_t function = kNone;
            };

            // The slot of an address, or the empty one where it belongs.
            std::size_t SlotOf(uint32_t rva) const noexcept
            {
                std::size_t slot = (rva * 0x9E3779B1u) >> shift_;
                while (slots_[slot].rva != rva && slots_[slot].rva != 0) slot = (slot + 1) & (slots_.size() - 1);
                return slot;
            }

            std::vector<uint32_t> first_;
            std::vector<Slot>     slots_; // power of two, always with an empty slot
            int                   shift_;
        };

        struct ProcMatch
        {
            const std::byte* record;   // the proc's symbol record
            const std::byte* end;      // its end record; right after `record` if that is not known
            uint32_t         function; // the first one at its address
            uint32_t         size;

            uint16_t         Kind() const noexcept { return Load<uint16_t>(record + 2); }
            ProcSym32Payload Proc() const noexcept { return Load<ProcSym32Payload>(record + 4); }
            std::string_view Name() const noexcept
            {
                const auto* name = reinterpret_cast<const char*>(record + 4 + sizeof(ProcSym32Payload));
                return { name, NameLength(name, Load<uint16_t>(record) - 2 - sizeof(ProcSym32Payload)) };
            }
        };

        struct ProcMatches
        {
            std::vector<ProcMatch> procs;           // in module order
            bool                   typed   = false; // stripped PDBs have procs without a type
            bool                   usesIds = false; // whether a type is given by an IPI record
        };

        bool IsIdProc(uint16_t kind) noexcept { return kind == kS_GPROC32_ID || kind == kS_LPROC32_ID; }
        bool IsProc(uint16_t kind) noexcept { return kind == kS_GPROC32 || kind == kS_LPROC32 || IsIdProc(kind); }
        bool IsScopeEnd(uint16_t kind) noexcept { return kind == kS_END || kind == kS_ENDPROC; }

        // Collects the procs in a module's symbols that are at the address of a
        // function; returns the number of procs seen.
        std::size_t ScanProcs(std::span<const std::byte> symbols, const SectionTable& sections,
                              const FunctionsByAddress& functions, ProcMatches& matches)
        {
            if (symbols.size() < 4) return 0;
            const std::byte* const begin = symbols.data();
            const std::byte* const end   = begin + symbols.size();

            std::size_t procs = 0;
            for (const std::byte* p = begin + 4; end - p >= 4;) // skip the signature
            {
                const std::size_t len = Load<uint16_t>(p);
                if (len < 2 || len + 2 > static_cast<std::size_t>(end - p)) break;
                const std::byte* next = p + len + 2;

                const uint16_t kind = Load<uint16_t>(p + 2);
                if (IsProc(kind) && len - 2 > sizeof(ProcSym32Payload))
                {
                    ++procs;
                    // Locals, blocks and inline sites are ~90% of the bytes. The
                    // proc says where its end record is, so skip them -- unless
                    // that is not where it points, then just keep walking.
                    const auto        proc     = Load<ProcSym32Payload>(p + 4);
                    const std::size_t scopeEnd = proc.End;
                    const bool        skip     = scopeEnd > static_cast<std::size_t>(p - begin) &&
                                                 scopeEnd <= symbols.size() - 4;
                    if (skip) Prefetch(begin + scopeEnd);
                    const uint32_t function = functions.Find(sections.Resolve(proc.Segment, proc.Offset));
                    if (skip && IsScopeEnd(Load<uint16_t>(begin + scopeEnd + 2)))
                        next = begin + scopeEnd;

                    if (function != FunctionsByAddress::kNone)
                    {
                        matches.procs.push_back({ p, next, function, proc.ProcLen });
                        matches.typed   |= proc.TypeIndex != 0;
                        matches.usesIds |= IsIdProc(kind);
                    }
                }
                p = next;
            }
            return procs;
        }

        struct ModuleStream
        {
            uint16_t stream;
            uint32_t symbolBytes; // S_* records at the front of the stream
        };

        std::vector<ModuleStream> ListModules(MSFReader& msf, const DBIStreamHeader& dbi)
        {
            const auto     header = static_cast<uint32_t>(sizeof(DBIStreamHeader));
            const uint32_t size   = std::min(msf.StreamSize(kDBIStream) - header,
                                             static_cast<uint32_t>(std::max(0, dbi.ModInfoSize)));
            const std::span<const std::byte> data = msf.Read(kDBIStream, header, size);

            // Each entry is a fixed struct followed by two NUL-terminated names,
            // padded to 4 bytes.
            std::vector<ModuleStream> modules;
            std::size_t pos = 0;
            while (pos < data.size() && data.size() - pos >= sizeof(ModuleInfoEntry))
            {
                const auto entry = Load<ModuleInfoEntry>(data.data() + pos);
                pos += sizeof(ModuleInfoEntry);
                if (entry.ModuleSymStream != 0xFFFF)
                    modules.push_back({ entry.ModuleSymStream, entry.SymByteSize });

                for (int names = 0; names < 2 && pos < data.size(); ++names)
                {
                    const void* nul = std::memchr(data.data() + pos, 0, data.size() - pos);
                    pos = nul ? static_cast<std::size_t>(static_cast<const std::byte*>(nul) - data.data()) + 1
                              : data.size();
                }
                pos = (pos + 3) & ~std::size_t(3);
            }
            return modules;
        }

        // All procs at the address of a function.
        ProcMatches MatchProcs(MSFReader& msf, const DBIStreamHeader& dbi, const SectionTable& sections,
                               const FunctionsByAddress& functions, bool parallel, MemPDB::ParseInfo& info)
        {
            const std::vector<ModuleStream> modules = ListModules(msf, dbi);
            info.moduleCount = modules.size();

            // A module stream is [u32 sig][symbols][C11 lines][C13 lines][refs];
            // only the SymByteSize prefix holds S_* records, so read just that.
            // Single-threaded, because the reader may have to make copies.
            std::vector<std::span<const std::byte>> symbols;
            symbols.reserve(modules.size());
            for (const ModuleStream& m : modules)
            {
                const uint32_t size = msf.StreamSize(m.stream);
                if (size == 0) continue;
                const bool valid = m.symbolBytes >= 4 && m.symbolBytes <= size;
                symbols.push_back(msf.Read(m.stream, 0, valid ? m.symbolBytes : size));
                info.moduleBytes += symbols.back().size();
            }

            // Starting threads costs ~0.5 ms on Windows, which only amortizes once
            // there is enough symbol data to decode.
            constexpr std::size_t kParallelByteThreshold = 6u * 1024 * 1024;
            const bool goParallel = parallel && info.moduleBytes >= kParallelByteThreshold;

            // Several modules per chunk; keeping one list per chunk preserves the
            // module order, so that the result does not depend on the threads.
            struct Chunk
            {
                ProcMatches matches;
                std::size_t procs = 0;
            };
            std::vector<Chunk> chunks(
                goParallel ? std::min<std::size_t>(symbols.size(), 128) : 1);
            ParallelFor(chunks.size(), goParallel, [&](std::size_t c)
            {
                Chunk chunk; // local, so that threads do not share its cache line
                const std::size_t last = symbols.size() * (c + 1) / chunks.size();
                for (std::size_t i = symbols.size() * c / chunks.size(); i < last; ++i)
                    chunk.procs += ScanProcs(symbols[i], sections, functions, chunk.matches);
                chunks[c] = std::move(chunk);
            });

            ProcMatches matches = std::move(chunks[0].matches);
            info.procsParsed = chunks[0].procs;
            for (std::size_t c = 1; c < chunks.size(); ++c)
            {
                const ProcMatches& more = chunks[c].matches;
                matches.procs.insert(matches.procs.end(), more.procs.begin(), more.procs.end());
                matches.typed   |= more.typed;
                matches.usesIds |= more.usesIds;
                info.procsParsed += chunks[c].procs;
            }
            info.procMatches = matches.procs.size();
            return matches;
        }

        // ---- types --------------------------------------------------------------

        struct TypeRecord
        {
            uint16_t                   kind = 0; // 0 if there is no such type
            std::span<const std::byte> payload;
        };

        // The records of the TPI or IPI stream by type index.
        struct TypeTable
        {
            uint32_t                      begin = 0;
            std::vector<const std::byte*> records;

            TypeRecord Get(uint32_t index) const noexcept
            {
                if (index < begin || index - begin >= records.size()) return {};
                const std::byte* record = records[index - begin];
                return { Load<uint16_t>(record + 2),
                         { record + 4, static_cast<std::size_t>(Load<uint16_t>(record)) - 2 } };
            }

            void Prefetch(uint32_t index) const noexcept
            {
                if (index >= begin && index - begin < records.size())
                    detail::Prefetch(records[index - begin]);
            }
        };

        struct StructDef
        {
            uint64_t    prefix;
            const char* name;
            uint32_t    nameLength;
            uint32_t    size;
            uint32_t    fields;     // type index of its field list; once decoded, its first Member
            uint32_t    fieldCount; // upper bound; once decoded, the number of Members
        };

        // Picks up struct/class/union definitions; forward references are skipped.
        void CollectStruct(uint16_t kind, std::span<const std::byte> payload, MSFReader& msf,
                           std::vector<StructDef>& out)
        {
            // { u16 count; u16 property; u32 fieldList; [u32 derived; u32 vshape;] size; name }
            const std::size_t fixed = kind == kLF_UNION ? 8 : 16;
            if (payload.size() < fixed) return;
            if (Load<uint16_t>(payload.data() + 2) & kCV_PROP_FWDREF) return;
            const uint32_t fieldList = Load<uint32_t>(payload.data() + 4);

            const std::byte*       p   = payload.data() + fixed;
            const std::byte* const end = payload.data() + payload.size();
            uint64_t size;
            if (fieldList == 0 || !ReadNumeric(p, end, size)) return;
            const std::string_view name = ReadName(p, end);
            if (name.empty()) return;

            const char* text = name.data();
            if (text + name.size() == reinterpret_cast<const char*>(end)) // unterminated
                text = reinterpret_cast<const char*>(msf.Keep(std::as_bytes(std::span(name))).data());
            out.push_back({ NameChunk(text), text, static_cast<uint32_t>(name.size()),
                            static_cast<uint32_t>(size), fieldList, Load<uint16_t>(payload.data()) });
        }

        // Indexes a type stream and, if `structs` is given, collects the struct
        // definitions in it along the way.
        TypeTable IndexTypes(MSFReader& msf, uint32_t stream, std::vector<StructDef>* structs)
        {
            TypeTable table;
            const uint32_t size = msf.StreamSize(stream);
            if (size < sizeof(TPIStreamHeader)) return table;

            const auto hdr = Load<TPIStreamHeader>(msf.Read(stream, 0, sizeof(TPIStreamHeader)).data());
            if (hdr.TypeRecordBytes == 0 || hdr.HeaderSize > size) return table;

            const uint32_t bytes = std::min(hdr.TypeRecordBytes, size - hdr.HeaderSize);
            const uint32_t count = hdr.TypeIndexEnd > hdr.TypeIndexBegin
                ? hdr.TypeIndexEnd - hdr.TypeIndexBegin : 0;
            table.begin = hdr.TypeIndexBegin;
            table.records.reserve(std::min(count, bytes / 4)); // a record is at least 4 bytes
            if (structs) structs->reserve(table.records.capacity() / 6); // 5 to 16% in real PDBs

            msf.ForEachRecord(stream, hdr.HeaderSize, hdr.HeaderSize + bytes,
                [&](uint16_t kind, std::span<const std::byte> payload)
                {
                    table.records.push_back(payload.data() - 4);
                    if ((kind == kLF_STRUCTURE || kind == kLF_CLASS || kind == kLF_UNION) && structs)
                        CollectStruct(kind, payload, msf, *structs);
                });
            return table;
        }

        // Base name of a primitive (ignoring pointer mode in bits 8-10).
        std::string_view GetPrimitiveName(uint32_t typeIdx) noexcept
        {
            switch (typeIdx & 0xFF)
            {
            case 0x00: case 0x03: return "void";
            case 0x08: return "HRESULT";
            case 0x10: return "char";
            case 0x20: return "unsigned char";
            case 0x11: return "short";
            case 0x21: return "unsigned short";
            case 0x12: return "long";
            case 0x22: return "unsigned long";
            case 0x13: return "__int64";          // T_QUAD
            case 0x23: return "unsigned __int64";  // T_UQUAD
            case 0x30: return "bool";
            case 0x40: return "float";
            case 0x41: return "double";
            case 0x70: return "char";
            case 0x71: return "wchar_t";
            case 0x72: return "short";
            case 0x73: return "unsigned short";
            case 0x74: return "int";
            case 0x75: return "unsigned int";
            case 0x76: return "__int64";
            case 0x77: return "unsigned __int64";
            case 0x7A: return "char16_t";
            case 0x7B: return "char32_t";
            case 0x7C: return "char8_t";
            default:   return "int";
            }
        }

        // Size in bytes of a primitive type index (x64 pointer model).
        uint32_t PrimitiveSize(uint32_t t) noexcept
        {
            if (((t >> 8) & 0x7) != 0) return 8; // any pointer-mode primitive
            switch (t & 0xFF)
            {
            case 0x00: case 0x03: return 0;  // void
            case 0x10: case 0x20: case 0x30: case 0x70: case 0x7C: return 1;
            case 0x11: case 0x21: case 0x71: case 0x72: case 0x73: case 0x7A: return 2;
            case 0x08: case 0x12: case 0x22: case 0x40: case 0x74: case 0x75: case 0x7B: return 4;
            case 0x13: case 0x23: case 0x41: case 0x76: case 0x77: return 8;
            default:   return 0;
            }
        }

        struct StringRef
        {
            uint32_t offset = 0;
            uint32_t length = 0;
        };

        // Append-only string storage that reuses equal strings. It remembers just
        // one string per hash slot, which finds most of the repeats ("Flags",
        // "unsigned long") for much less than a full hash table costs.
        class StringPool
        {
        public:
            explicit StringPool(std::size_t expectedBytes) : slots_(kSlots) { Grow(expectedBytes); }

            // `s` ends at a NUL or after `max` bytes, and has kNamePadding
            // readable bytes after that.
            StringRef Intern(const char* s, std::size_t max)
            {
                const auto [hash, length] = HashName(s, max);
                Slot& slot = slots_[static_cast<std::size_t>(hash) % kSlots];
                if (slot.tag == static_cast<uint32_t>(hash >> 32) && slot.ref.length == length &&
                    SameBytes(bytes_.data.get() + slot.ref.offset, s, length))
                    return slot.ref;

                if (length > UINT32_MAX - size_) throw Error("PDB: type names exceed 4 GB");
                if (bytes_.size < size_ + length + kNamePadding) Grow(size_ + length);
                char* const dst = bytes_.data.get() + size_;
                for (std::size_t i = 0; i < length; i += 8) std::memcpy(dst + i, s + i, 8);
                slot = { { static_cast<uint32_t>(size_), static_cast<uint32_t>(length) },
                         static_cast<uint32_t>(hash >> 32) };
                size_ += length;
                return slot.ref;
            }

            bool Equal(StringRef a, StringRef b) const noexcept
            {
                const char* const bytes = bytes_.data.get();
                return a.length == b.length && SameBytes(bytes + a.offset, bytes + b.offset, a.length);
            }

            // The final strings, without the spare capacity.
            NameArena Finish() const
            {
                NameArena arena(size_);
                std::memcpy(arena.data.get(), bytes_.data.get(), size_);
                return arena;
            }

        private:
            static constexpr std::size_t kSlots = 2048;

            struct Slot
            {
                StringRef ref;
                uint32_t  tag = 0;
            };

            void Grow(std::size_t needed)
            {
                NameArena grown(std::max(needed + kNamePadding, bytes_.size * 2));
                if (size_) std::memcpy(grown.data.get(), bytes_.data.get(), size_);
                bytes_ = std::move(grown);
            }

            NameArena         bytes_;
            std::size_t       size_ = 0;
            std::vector<Slot> slots_;
        };

        struct ResolvedType
        {
            StringRef name;
            uint32_t  size; // 0 if unknown
        };

        // Human-readable name and size of a type, worked out once per type index.
        class TypeResolver
        {
        public:
            TypeResolver(const TypeTable& types, StringPool& strings, std::vector<ResolvedType>& resolved)
                : types_(types), strings_(strings), resolved_(resolved),
                  ids_(kFirstRecord + types.records.size()) {}

            // Returns the type's index in `resolved`.
            uint32_t Resolve(uint32_t typeIdx)
            {
                const std::size_t slot = typeIdx < kFirstRecord
                    ? typeIdx : std::size_t(kFirstRecord) + (typeIdx - types_.begin);
                if (slot < ids_.size() && ids_[slot]) return ids_[slot] - 1;

                const uint32_t id = ResolveNew(typeIdx);
                if (slot < ids_.size()) ids_[slot] = id + 1;
                return id;
            }

        private:
            static constexpr uint32_t kFirstRecord = 0x1000; // below: primitives
            static constexpr int      kMaxDepth    = 8;

            uint32_t ResolveNew(uint32_t typeIdx)
            {
                // A bitfield looks like the type it is made of. There is one per
                // width and position, all with the same few names.
                const TypeRecord rec = types_.Get(typeIdx);
                if (typeIdx >= kFirstRecord && rec.kind == kLF_BITFIELD && rec.payload.size() >= 4)
                {
                    const auto base = Load<uint32_t>(rec.payload.data());
                    if (types_.Get(base).kind != kLF_BITFIELD) return Resolve(base);
                }
                resolved_.push_back({ Name(typeIdx), Size(typeIdx) });
                return static_cast<uint32_t>(resolved_.size() - 1);
            }

            // Pointers, modifiers, arrays and bitfields each wrap one other type, so
            // a name is a chain of decorations around a leaf: "const " + "Foo" + "*".
            StringRef Name(uint32_t typeIdx)
            {
                const char*      suffixes[kMaxDepth + 2]; // outermost first
                int              suffixCount = 0;
                std::string_view leaf = "...";
                text_.clear();

                for (int depth = 0; depth <= kMaxDepth; ++depth)
                {
                    if (typeIdx < kFirstRecord)
                    {
                        // The last parameter of a variadic function has no type.
                        if (typeIdx == 0 && depth == 0) break;
                        // Bits 8-10 are the pointer mode; non-zero means the
                        // primitive is itself a pointer (e.g. void* == 0x0603).
                        leaf = GetPrimitiveName(typeIdx);
                        if (((typeIdx >> 8) & 0x7) != 0) suffixes[suffixCount++] = "*";
                        break;
                    }

                    const TypeRecord rec = types_.Get(typeIdx);
                    if (rec.kind == kLF_POINTER && rec.payload.size() >= 4)
                    {
                        suffixes[suffixCount++] = "*";
                    }
                    else if (rec.kind == kLF_MODIFIER && rec.payload.size() >= 6)
                    {
                        const auto attr = Load<uint16_t>(rec.payload.data() + 4);
                        if (attr & 0x1) text_ += "const ";
                        if (attr & 0x2) text_ += "volatile ";
                    }
                    else if (rec.kind == kLF_ARRAY && rec.payload.size() >= 8)
                    {
                        suffixes[suffixCount++] = "[]";
                    }
                    else if (rec.kind != kLF_BITFIELD || rec.payload.size() < 4)
                    {
                        leaf = LeafName(rec);
                        break;
                    }
                    typeIdx = Load<uint32_t>(rec.payload.data());
                }

                text_ += leaf;
                while (suffixCount) text_ += suffixes[--suffixCount];
                const std::size_t length = text_.size();
                text_.append(kNamePadding, '\0');
                return strings_.Intern(text_.data(), length);
            }

            static std::string_view LeafName(const TypeRecord& rec) noexcept
            {
                const std::byte*       p   = rec.payload.data();
                const std::byte* const end = p + rec.payload.size();
                uint64_t size;
                switch (rec.kind)
                {
                case kLF_POINTER: return "void*";
                case kLF_ARRAY:   return "unknown[]";
                case kLF_CLASS:
                case kLF_STRUCTURE:
                    if (rec.payload.size() < 17 || !ReadNumeric(p += 16, end, size)) return "struct";
                    return ReadName(p, end);
                case kLF_UNION:
                    if (rec.payload.size() < 9 || !ReadNumeric(p += 8, end, size)) return "union";
                    return ReadName(p, end);
                case kLF_ENUM:
                    if (rec.payload.size() < 13) return "enum";
                    return ReadName(p += 12, end);
                default:
                    return "unknown";
                }
            }

            // Best-effort byte size (0 if it cannot be determined).
            uint32_t Size(uint32_t typeIdx) const noexcept
            {
                for (int depth = 0; depth <= kMaxDepth; ++depth)
                {
                    if (typeIdx < kFirstRecord) return PrimitiveSize(typeIdx);

                    const TypeRecord rec = types_.Get(typeIdx);
                    std::size_t sizeOffset;
                    switch (rec.kind)
                    {
                    case kLF_POINTER:   return 8;
                    case kLF_ENUM:      return 4;
                    case kLF_MODIFIER:
                    case kLF_BITFIELD:
                        if (rec.payload.size() < 4) return 0;
                        typeIdx = Load<uint32_t>(rec.payload.data());
                        continue;
                    case kLF_CLASS:
                    case kLF_STRUCTURE: sizeOffset = 16; break;
                    case kLF_UNION:
                    case kLF_ARRAY:     sizeOffset = 8;  break;
                    default:            return 0;
                    }

                    if (rec.payload.size() < sizeOffset) return 0;
                    const std::byte* p    = rec.payload.data() + sizeOffset;
                    uint64_t         size = 0;
                    ReadNumeric(p, rec.payload.data() + rec.payload.size(), size);
                    return static_cast<uint32_t>(size);
                }
                return 0;
            }

            const TypeTable&           types_;
            StringPool&                strings_;
            std::vector<ResolvedType>& resolved_;
            std::vector<uint32_t>      ids_; // per type: index in resolved_ + 1, or 0
            std::string                text_;
        };

        // An argument or field whose strings do not have their final address yet.
        struct Member
        {
            StringRef name;
            uint32_t  type; // index of its ResolvedType
            uint32_t  offset;
        };

        // Interns the name at p, which ends at a NUL or with the record.
        StringRef InternName(StringPool& strings, const std::byte* p, const std::byte* end)
        {
            return p < end ? strings.Intern(reinterpret_cast<const char*>(p), static_cast<std::size_t>(end - p))
                           : StringRef{};
        }

        // ---- arguments ----------------------------------------------------------

        struct ArgumentList
        {
            static constexpr uint32_t kUnknown = ~0u;

            uint32_t first = kUnknown; // index of its first Member
            uint32_t count = 0;
        };

        // Calls f(kind, payload) for the records directly inside a proc, so not for
        // those of nested blocks and inlined functions, until it returns false.
        template<typename F>
        void ForEachInProc(const ProcMatch& match, F&& f)
        {
            const std::byte* p = match.record + 2 + Load<uint16_t>(match.record);
            while (match.end - p >= 4)
            {
                const std::size_t len = Load<uint16_t>(p);
                if (len < 2 || len + 2 > static_cast<std::size_t>(match.end - p)) return;
                const auto                       kind = Load<uint16_t>(p + 2);
                const std::span<const std::byte> payload(p + 4, len - 2);
                p += len + 2;

                if (kind == kS_BLOCK32 || kind == kS_INLINESITE || kind == kS_INLINESITE2)
                {
                    if (payload.size() < sizeof(ScopeSymPayload)) return;
                    const uint32_t scopeEnd = Load<ScopeSymPayload>(payload.data()).End;
                    const uint32_t procEnd  = match.Proc().End; // the offset of match.end
                    if (scopeEnd >= procEnd || procEnd - scopeEnd > static_cast<std::size_t>(match.end - p)) return;
                    p = match.end - (procEnd - scopeEnd);
                }
                else if (!f(kind, payload)) return;
            }
        }

        // Names a proc's parameters after its variables, which are listed in the order
        // of declaration: `this`, the parameters, the locals. For optimized code MSVC
        // precedes that list with one of S_LOCAL records, where parameters that were
        // optimized away are missing or come last. Clang only has S_LOCAL records. They
        // are in order, but can only be assigned if there is one for every parameter.
        void NameParameters(const ProcMatch& match, bool hasThis, std::span<Member> params, StringPool& strings)
        {
            if (params.empty()) return;

            // Goes by the list of either kind and returns whether there is one.
            auto assign = [&](bool useLocals)
            {
                bool        isPresent = false;
                std::size_t count     = 0;
                ForEachInProc(match, [&](uint16_t kind, std::span<const std::byte> payload)
                {
                    std::size_t nameAt;
                    switch (kind)
                    {
                    case kS_REGREL32: nameAt = sizeof(RegRelSym32Payload); break;
                    case kS_BPREL32:  nameAt = sizeof(BPRelSym32Payload);  break;
                    case kS_REGISTER: nameAt = sizeof(RegisterSymPayload); break;
                    case kS_LOCAL:    nameAt = sizeof(LocalSymPayload);    break;
                    default:          return true;
                    }
                    if ((kind == kS_LOCAL) != useLocals || payload.size() <= nameAt) return true;
                    if (useLocals && !(Load<LocalSymPayload>(payload.data()).Flags & kLocalFlag_Parameter)) return true;

                    isPresent = true;
                    const std::byte* const name = payload.data() + nameAt;
                    if (hasThis && std::strncmp(reinterpret_cast<const char*>(name), "this", 5) == 0) return true;
                    if (count < params.size())
                    {
                        params[count].name = InternName(strings, name, payload.data() + payload.size());
                        if (kind == kS_REGREL32 || kind == kS_BPREL32)
                            params[count].offset = Load<uint32_t>(payload.data()); // first field of both
                    }
                    ++count;
                    return useLocals || count < params.size();
                });
                if (useLocals && count != params.size())
                    for (Member& param : params) param.name = {};
                return isPresent;
            };
            if (!assign(false)) assign(true);
        }

        // The arguments of a proc, unknown if its type is.
        ArgumentList ReadArguments(const ProcMatch& match, const TypeTable& types, const TypeTable& ids,
                                   TypeResolver& resolver, StringPool& strings, std::vector<Member>& members)
        {
            // For *_ID procs the type index points into the IPI at an
            // LF_FUNC_ID/LF_MFUNC_ID whose 2nd dword is the real TPI type.
            uint32_t index = match.Proc().TypeIndex;
            if (IsIdProc(match.Kind()))
            {
                const TypeRecord id = ids.Get(index);
                if ((id.kind != kLF_FUNC_ID && id.kind != kLF_MFUNC_ID) || id.payload.size() < 8) return {};
                index = Load<uint32_t>(id.payload.data() + 4);
            }

            const TypeRecord function = types.Get(index);
            uint32_t arguments;
            bool     hasThis = false;
            if (function.kind == kLF_PROCEDURE && function.payload.size() >= 12)
                arguments = Load<uint32_t>(function.payload.data() + 8);
            else if (function.kind == kLF_MFUNCTION && function.payload.size() >= 24)
            {
                arguments = Load<uint32_t>(function.payload.data() + 16);
                hasThis   = Load<uint32_t>(function.payload.data() + 8) != 0; // its type, if not static
            }
            else return {};

            const TypeRecord list = types.Get(arguments);
            if (list.kind != kLF_ARGLIST || list.payload.size() < 4) return {};
            const std::size_t count = std::min<std::size_t>(Load<uint32_t>(list.payload.data()),
                                                            list.payload.size() / 4 - 1);

            const std::size_t first = members.size();
            uint32_t          type  = 0;
            for (std::size_t i = 1; i <= count; ++i)
            {
                type = Load<uint32_t>(list.payload.data() + i * 4);
                members.push_back({ {}, resolver.Resolve(type), 0 });
            }
            const bool isVariadic = count > 0 && type == 0; // and the last one is no variable
            NameParameters(match, hasThis, std::span(members).subspan(first, count - isVariadic), strings);
            return { static_cast<uint32_t>(first), static_cast<uint32_t>(count) };
        }

        // Hash of the identifier in a name, 0 if it has none. It leaves out scopes,
        // template arguments and decoration, which takes little work and still tells
        // most functions at one address apart:
        //   ?Swap@List@@QEAAXXZ or List::Swap,  ??$Swap@H@@YAXXZ or Swap<int>
        uint32_t HashIdentifier(std::string_view identifier) noexcept
        {
            return identifier.empty() ? 0
                : static_cast<uint32_t>(HashName(identifier.data(), identifier.size()).hash);
        }
        uint32_t FunctionIdentifier(std::string_view name) noexcept
        {
            name.remove_prefix(std::min(name.find_first_not_of("?$01_@"), name.size()));
            return HashIdentifier(name.substr(0, name.find('@')));
        }
        uint32_t ProcIdentifier(std::string_view name) noexcept
        {
            if (name.ends_with('>'))
            {
                std::size_t depth = 0;
                for (std::size_t i = name.size(); i-- > 0;)
                {
                    if (name[i] == '>') ++depth;
                    if (name[i] != '<' || --depth > 0) continue;
                    name = name.substr(0, i);
                    break;
                }
            }
            name.remove_prefix(name.rfind(':') + 1); // 0 if there is none
            name.remove_prefix(std::min(name.find_first_not_of("~_"), name.size()));
            return HashIdentifier(name);
        }

        // Reduces a list to what it has in common with another: nothing if the types
        // differ, and only the names that are the same. An unknown one becomes a copy.
        void Intersect(ArgumentList& list, const ArgumentList& other, const std::vector<ResolvedType>& types,
                       const StringPool& strings, std::vector<Member>& members)
        {
            if (list.first == ArgumentList::kUnknown)
            {
                list = { static_cast<uint32_t>(members.size()), other.count };
                members.resize(members.size() + other.count);
                std::copy_n(members.begin() + other.first, other.count, members.begin() + list.first);
                return;
            }
            if (list.count != other.count) list.count = 0;
            for (uint32_t i = 0; i < list.count; ++i)
            {
                Member&       member = members[list.first + i];
                const Member& same   = members[other.first + i];
                if (!strings.Equal(types[member.type].name, types[same.type].name)) list.count = 0;
                if (!strings.Equal(member.name, same.name)) member.name = {};
                if (member.offset != same.offset)           member.offset = 0;
            }
        }

        // The arguments of every function. A proc has those of the function at its
        // address, but the linker can fold any functions with the same code into one.
        // Among several procs, those with the identifier of the function count, or all
        // if there are none, and only as far as they agree.
        std::vector<ArgumentList> ResolveArguments(const std::vector<ProcMatch>& procs,
                                                   const FunctionsByAddress& addresses,
                                                   const ParseResult& tables,
                                                   const TypeTable& types, const TypeTable& ids,
                                                   TypeResolver& resolver,
                                                   const std::vector<ResolvedType>& resolved,
                                                   StringPool& strings, std::vector<Member>& members)
        {
            std::vector<uint8_t> procsAt(tables.FunctionCount()); // counts up to 2
            for (const ProcMatch& match : procs)
                if (uint8_t& count = procsAt[match.function]; count < 2) ++count;

            // First just for the first function at each address, whose list is that of
            // all procs there; `named` has the lists by identifier where that matters.
            std::vector<ArgumentList>                  lists(tables.FunctionCount());
            std::unordered_map<uint64_t, ArgumentList> named;
            auto key = [](uint32_t function, uint32_t identifier) { return uint64_t(function) << 32 | identifier; };
            constexpr std::size_t kAhead = 8;
            for (std::size_t i = 0; i < procs.size(); ++i)
            {
                if (i + 2 * kAhead < procs.size()) Prefetch(procs[i + 2 * kAhead].record);
                if (i + kAhead < procs.size())     types.Prefetch(procs[i + kAhead].Proc().TypeIndex);

                const ProcMatch&   match = procs[i];
                const ArgumentList list  = ReadArguments(match, types, ids, resolver, strings, members);
                if (list.first == ArgumentList::kUnknown) continue;
                if (procsAt[match.function] == 1)
                {
                    lists[match.function] = list;
                    continue;
                }
                Intersect(lists[match.function], list, resolved, strings, members);
                if (const uint32_t identifier = ProcIdentifier(match.Name()))
                    Intersect(named[key(match.function, identifier)], list, resolved, strings, members);
            }

            // Backwards, so that the first function at an address is the last to change.
            for (std::size_t i = lists.size(); i-- > 0;)
            {
                const uint32_t first = addresses.First(i);
                lists[i] = lists[first];
                if (procsAt[first] < 2) continue;
                const auto own = named.find(key(first, FunctionIdentifier(tables.FunctionName(i))));
                if (own != named.end()) lists[i] = own->second;
            }
            return lists;
        }

        // ---- structs --------------------------------------------------------------

        // Appends the data members in an LF_FIELDLIST and its continuations. Other
        // sub-leaves are skipped by their exact size to stay in sync; an unknown one
        // ends the walk. Returns false if a sub-leaf is truncated.
        bool CollectMembers(uint32_t fieldList, const TypeTable& types, TypeResolver& resolver,
                            StringPool& strings, std::vector<Member>& out)
        {
            for (int depth = 0; depth <= 8; ++depth)
            {
                const TypeRecord list = types.Get(fieldList);
                if (list.kind != kLF_FIELDLIST) return true;

                const std::byte*       p   = list.payload.data();
                const std::byte* const end = p + list.payload.size();
                bool continued = false;
                while (!continued && end - p >= 2)
                {
                    // Padding between members: a byte 0xF0 + n means "skip n bytes",
                    // including this one.
                    const auto lead = Load<uint8_t>(p);
                    if (lead >= 0xF0)
                    {
                        const int pad = lead & 0x0F;
                        if (pad == 0 || pad > end - p) return true;
                        p += pad;
                        continue;
                    }

                    // All sub-leaves start with { u16 leaf; u16 attributes; }, and all
                    // but LF_ENUMERATE go on with a u32 type index.
                    const auto leaf = Load<uint16_t>(p);
                    const auto attr = Load<uint16_t>(p + 2);
                    const auto type = Load<uint32_t>(p + 4);
                    p += leaf == kLF_ENUMERATE ? 4 : 8;
                    uint64_t value;
                    switch (leaf)
                    {
                    case kLF_MEMBER:
                    {
                        if (!ReadNumeric(p, end, value)) return false;
                        const StringRef name = InternName(strings, p, end);
                        p += std::min<std::ptrdiff_t>(std::ptrdiff_t(name.length) + 1, end - p);
                        out.push_back({ name, resolver.Resolve(type), static_cast<uint32_t>(value) });
                        break;
                    }
                    case kLF_INDEX: // always the last entry
                        if (p > end) return false;
                        fieldList = type;
                        continued = true;
                        break;
                    case kLF_BCLASS:
                        if (!ReadNumeric(p, end, value)) return false;
                        break;
                    case kLF_VBCLASS:
                    case kLF_IVBCLASS:
                        p += 4;
                        if (!ReadNumeric(p, end, value) || !ReadNumeric(p, end, value)) return false;
                        break;
                    case kLF_ENUMERATE:
                        if (!ReadNumeric(p, end, value)) return false;
                        ReadName(p, end);
                        break;
                    case kLF_STMEMBER:
                    case kLF_METHOD:
                    case kLF_NESTTYPE:
                        if (p > end) return false;
                        ReadName(p, end);
                        break;
                    case kLF_VFUNCTAB:
                    case kLF_FRIENDCLS:
                        if (p > end) return false;
                        break;
                    case kLF_ONEMETHOD:
                    {
                        const uint16_t mprop = (attr >> 2) & 0x7;
                        if (mprop == 4 || mprop == 6) p += 4; // introduces a vtable slot
                        if (p > end) return false;
                        ReadName(p, end);
                        break;
                    }
                    default:
                        return true;
                    }
                }
                if (!continued) return true;
            }
            return true;
        }

        // Decodes the members of all definitions and drops malformed ones.
        void DecodeStructs(std::vector<StructDef>& defs, const TypeTable& types, TypeResolver& resolver,
                           StringPool& strings, std::vector<Member>& members)
        {
            constexpr std::size_t kAhead = 8;
            std::size_t kept = 0;
            for (std::size_t i = 0; i < defs.size(); ++i)
            {
                if (i + kAhead < defs.size()) types.Prefetch(defs[i + kAhead].fields);

                StructDef def = defs[i];
                const std::size_t first = members.size();
                if (!CollectMembers(def.fields, types, resolver, strings, members))
                {
                    members.resize(first);
                    continue;
                }
                def.fields     = static_cast<uint32_t>(first);
                def.fieldCount = static_cast<uint32_t>(members.size() - first);
                defs[kept++]   = def;
            }
            defs.resize(kept);
        }

        // ---- final tables -----------------------------------------------------------

        // `lists` has one entry per function, or none at all.
        void BuildArgumentTable(const std::vector<ArgumentList>& lists, const std::vector<Member>& members,
                                const std::vector<ResolvedType>& types, ParseResult& out)
        {
            std::size_t total = 0;
            for (const ArgumentList& list : lists) total += list.count;
            if (total == 0) return;
            const char* const strings = out.memberStrings.data.get();

            out.firstArgument.reserve(lists.size() + 1);
            out.arguments.reserve(total);
            for (const ArgumentList& list : lists)
            {
                out.firstArgument.push_back(static_cast<uint32_t>(out.arguments.size()));
                for (uint32_t i = 0; i < list.count; ++i)
                {
                    const Member&       member = members[list.first + i];
                    const ResolvedType& type   = types[member.type];
                    out.arguments.push_back({ { strings + member.name.offset, member.name.length },
                                              { strings + type.name.offset, type.name.length },
                                              type.size, member.offset });
                }
            }
            out.firstArgument.push_back(static_cast<uint32_t>(out.arguments.size()));
        }

        // `defs` is sorted by name.
        void BuildStructTable(const std::vector<StructDef>& defs, const std::vector<Member>& members,
                              const std::vector<ResolvedType>& types, ParseResult& out)
        {
            if (defs.empty()) return;
            const char* const strings = out.memberStrings.data.get();

            // C++ PDBs have many definitions of the same name; those share it.
            auto isDuplicate = [&](std::size_t i)
            {
                return i > 0 && defs[i].nameLength == defs[i - 1].nameLength &&
                       SameBytes(defs[i].name, defs[i - 1].name, defs[i].nameLength);
            };
            std::size_t nameBytes = 0, fieldCount = 0;
            for (std::size_t i = 0; i < defs.size(); ++i)
            {
                fieldCount += defs[i].fieldCount;
                if (!isDuplicate(i)) nameBytes += defs[i].nameLength;
            }

            out.structNames = NameArena(nameBytes + kNamePadding);
            out.structs.reserve(defs.size() + 1);
            out.fields.resize(fieldCount);
            uint32_t name = 0, nameEnd = 0, field = 0;
            constexpr std::size_t kAhead = 16;
            for (std::size_t i = 0; i < defs.size(); ++i)
            {
                if (i + kAhead < defs.size())
                {
                    Prefetch(defs[i + kAhead].name);
                    Prefetch(defs[i + kAhead].name + 64);
                }
                const StructDef& def = defs[i];
                if (!isDuplicate(i))
                {
                    name = nameEnd;
                    std::memcpy(out.structNames.data.get() + name, def.name, def.nameLength);
                    nameEnd += def.nameLength;
                }
                out.structs.push_back({ name, def.size, field, static_cast<uint16_t>(def.nameLength) });
                for (uint32_t m = 0; m < def.fieldCount; ++m)
                {
                    const Member&       member = members[def.fields + m];
                    const ResolvedType& type   = types[member.type];
                    out.fields[field++] = { { strings + member.name.offset, member.name.length },
                                            { strings + type.name.offset, type.name.length },
                                            member.offset, type.size };
                }
            }
            out.structs.push_back({ nameEnd, 0, field, 0 });
            out.structGuide = BuildGuide(out.StructCount(), [&](std::size_t i) { return out.StructName(i); });
        }
    }

    ParseResult ParsePDB(std::span<const std::byte> rawPDB, const MemPDB::ParseOptions& opts)
    {
        ParseResult        result;
        MemPDB::ParseInfo& info = result.timing;

        const auto start = Clock::now();
        auto       last  = start;
        auto lap = [&last](double& phase) // charge the time since the last lap to a phase
        {
            const auto now = Clock::now();
            phase += std::chrono::duration<double, std::milli>(now - last).count();
            last = now;
        };

        // ---- Phase 1: MSF + DBI + section headers ----
        MSFReader msf(rawPDB);
        if (msf.StreamCount() < 4)
            throw Error("PDB: too few streams");
        if (msf.StreamSize(kDBIStream) < sizeof(DBIStreamHeader))
            throw Error("PDB: DBI stream too small");
        const auto dbi = Load<DBIStreamHeader>(msf.Read(kDBIStream, 0, sizeof(DBIStreamHeader)).data());
        if (dbi.VersionSignature != -1)
            throw Error("PDB: invalid DBI signature");
        const SectionTable sections = LoadSections(msf, dbi);
        lap(info.msMSFDBI);

        // Sizes/arguments are properties of functions, so they require the
        // function table; skip the module phase entirely when functions are off.
        const bool wantModules = opts.ResolveFunctions && (opts.ResolveSizes || opts.ResolveArguments);

        // ---- Phase 2: Public symbols -> function + global tables ----
        if (opts.ResolveFunctions || opts.ResolveGlobals)
        {
            PublicSymbols symbols = ScanPublics(msf, dbi, sections, opts, info.symbolCount);
            lap(info.msPublicSymbols);
            SortByName(symbols.keys);
            lap(info.msSort);
            BuildSymbolTables(symbols, sections, opts.GlobalKindMask, result);
            lap(info.msIntern);
        }

        // ---- Phase 3: Module streams -> sizes, and the procs to take arguments from ----
        std::optional<FunctionsByAddress> addresses;
        ProcMatches                       matches;
        if (wantModules)
        {
            addresses.emplace(result);
            matches = MatchProcs(msf, dbi, sections, *addresses, opts.Parallel, info);
            if (opts.ResolveSizes && !matches.procs.empty())
            {
                result.functionSizes.resize(result.FunctionCount());
                for (const ProcMatch& match : matches.procs)
                    if (match.size) result.functionSizes[match.function] = match.size;
                for (std::size_t i = 0; i < result.FunctionCount(); ++i)
                    result.functionSizes[i] = result.functionSizes[addresses->First(i)];
            }
            lap(info.msModuleStreams);
        }

        // ---- Phase 4: Types -> arguments and struct layouts ----
        // Without a typed proc there are no arguments to find, and the type streams
        // need not be read for them.
        const bool wantArguments = opts.ResolveArguments && matches.typed;
        if (!wantArguments) addresses.reset();
        if (wantArguments || opts.ResolveStructs)
        {
            std::vector<StructDef>    structs;
            std::vector<ArgumentList> arguments;
            std::vector<Member>       members;
            std::vector<ResolvedType> memberTypes;
            {
                const TypeTable types = IndexTypes(msf, kTPIStream, opts.ResolveStructs ? &structs : nullptr);
                // The IPI has the same framing. MSVC writes procs that refer to it, but
                // the linker normally turns those into ones that refer to the TPI.
                const TypeTable ids = wantArguments && matches.usesIds
                    ? IndexTypes(msf, kIPIStream, nullptr) : TypeTable{};
                info.typeCount = types.records.size();
                lap(info.msTPI);

                // Exact for C structs, too high for classes with member functions.
                std::size_t memberCount = 0;
                for (const StructDef& def : structs) memberCount += def.fieldCount;
                memberCount = std::min<std::size_t>(memberCount, 16384);
                members.reserve(memberCount);

                StringPool   strings(memberCount * 16); // typical bytes per member, type name included
                TypeResolver resolver(types, strings, memberTypes);
                if (wantArguments)
                {
                    arguments = ResolveArguments(matches.procs, *addresses, result, types, ids,
                                                 resolver, memberTypes, strings, members);
                    addresses.reset();
                    lap(info.msModuleStreams);
                }
                DecodeStructs(structs, types, resolver, strings, members);
                result.memberStrings = strings.Finish();
            } // frees the type tables, the largest temporaries, before allocating results
            SortByName(structs);
            lap(info.msStructs);

            BuildArgumentTable(arguments, members, memberTypes, result);
            BuildStructTable(structs, members, memberTypes, result);
            info.structCount = result.StructCount();
            lap(info.msIntern);
        }

        info.msTotal = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        return result;
    }
}
