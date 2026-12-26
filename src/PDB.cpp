#include <MemPDB/MemPDB.hpp>
#include "Bytes.hpp"
#include "PDBParser.hpp"

#include <algorithm>
#include <cstring>
#include <memory>
#include <utility>

namespace MemPDB
{
    const char* ToString(SymbolKind kind) noexcept
    {
        switch (kind)
        {
        case SymbolKind::Variable:      return "Variable";
        case SymbolKind::Constant:      return "Constant";
        case SymbolKind::Vtable:        return "Vtable";
        case SymbolKind::VbTable:       return "VbTable";
        case SymbolKind::Rtti:          return "Rtti";
        case SymbolKind::StringLiteral: return "StringLiteral";
        case SymbolKind::Unknown:       return "Unknown";
        }
        return "Unknown";
    }

    PDB::~PDB()                = default;
    PDB::PDB(PDB&&) noexcept   = default;
    PDB& PDB::operator=(PDB&&) noexcept = default;

    namespace
    {
        constexpr std::size_t kNotFound = static_cast<std::size_t>(-1);

        // Index of the first of `count` name-sorted records called `name`: a binary
        // search over the guide, then over the records of one step. Most comparisons
        // are settled by the first 8 characters, as an integer.
        template<typename NameAt>
        std::size_t FindName(std::size_t count, const std::vector<uint64_t>& guide,
                             std::string_view name, NameAt nameAt) noexcept
        {
            char head[8] = {}; // the caller's string has no padding to load from
            if (name.size() >= 8) std::memcpy(head, name.data(), 8);
            else                  std::copy(name.begin(), name.end(), head);
            const uint64_t prefix = detail::NameChunk(head, 8);
            auto isBelow = [&](uint64_t recordPrefix, std::size_t record)
            {
                return recordPrefix != prefix ? recordPrefix < prefix : nameAt(record) < name;
            };

            std::size_t lo = 0, hi = guide.size();
            while (lo < hi)
            {
                const std::size_t mid = lo + (hi - lo) / 2;
                if (isBelow(guide[mid], mid * detail::kGuideStep)) lo = mid + 1;
                else                                               hi = mid;
            }

            // After the last guide entry that is below, up to the first that is not.
            hi = std::min(count, lo * detail::kGuideStep);
            lo = lo ? (lo - 1) * detail::kGuideStep + 1 : 0;
            while (lo < hi)
            {
                const std::size_t      mid       = lo + (hi - lo) / 2;
                const std::string_view candidate = nameAt(mid);
                if (isBelow(detail::NameChunk(candidate.data(), candidate.size()), mid)) lo = mid + 1;
                else                                                                     hi = mid;
            }
            return lo < count && nameAt(lo) == name ? lo : kNotFound;
        }
    }

    struct PDB::Impl
    {
        std::vector<std::byte> data; // only kept with ParseOptions::InternStrings off
        detail::ParseResult    tables;

        Function BuildFunction(std::size_t index) const noexcept
        {
            Function fn{};
            fn.Name = tables.FunctionName(index);
            fn.RVA  = tables.functions[index].rva;
            if (!tables.functionSizes.empty()) fn.Size = tables.functionSizes[index];
            if (!tables.firstArgument.empty())
            {
                const uint32_t first = tables.firstArgument[index];
                fn.ArgumentCount = tables.firstArgument[index + 1] - first;
                if (fn.ArgumentCount > 0)
                    fn.Arguments = { tables.arguments.data() + first, fn.ArgumentCount };
            }
            return fn;
        }

        std::size_t FindFunction(std::string_view name) const noexcept
        {
            return FindName(tables.FunctionCount(), tables.functionGuide, name,
                            [this](std::size_t i) { return tables.FunctionName(i); });
        }

        Global BuildGlobal(std::size_t index) const noexcept
        {
            return { tables.GlobalName(index), tables.globals[index].rva, tables.globalKinds[index] };
        }

        std::size_t FindGlobal(std::string_view name) const noexcept
        {
            return FindName(tables.GlobalCount(), tables.globalGuide, name,
                            [this](std::size_t i) { return tables.GlobalName(i); });
        }

        Struct BuildStruct(std::size_t index) const noexcept
        {
            const auto& rec = tables.structs[index];
            Struct s{};
            s.Name       = tables.StructName(index);
            s.Size       = rec.size;
            s.FieldCount = tables.structs[index + 1].firstField - rec.firstField;
            if (s.FieldCount > 0)
                s.Fields = { tables.fields.data() + rec.firstField, s.FieldCount };
            return s;
        }

        std::size_t FindStruct(std::string_view name) const noexcept
        {
            return FindName(tables.StructCount(), tables.structGuide, name,
                            [this](std::size_t i) { return tables.StructName(i); });
        }
    };

    PDB PDB::Parse(std::string_view pdbName, std::string_view guidAge)
    {
        return Parse(pdbName, guidAge, Config{});
    }

    PDB PDB::Parse(std::string_view pdbName,
                   std::string_view guidAge,
                   std::string_view symbolServer)
    {
        Config cfg;
        cfg.SymbolServer = std::string(symbolServer);
        return Parse(pdbName, guidAge, cfg);
    }

    PDB PDB::Parse(std::string_view pdbName,
                   std::string_view guidAge,
                   const Config&    config)
    {
        SymbolServer srv(config);
        auto data = srv.Download(pdbName, guidAge);
        return ParseFromMemory(std::move(data), config.Options);
    }

    PDB PDB::ParseFromMemory(std::vector<std::byte> data)
    {
        return ParseFromMemory(std::move(data), ParseOptions{});
    }

    PDB PDB::ParseFromMemory(std::vector<std::byte> data, const ParseOptions& options)
    {
        if (data.empty())
            throw Error("PDB: empty data buffer");

        auto impl = std::make_unique<Impl>();
        impl->data = std::move(data);

        impl->tables = detail::ParsePDB(impl->data, options);

        // The tables own their strings, so nothing refers to the raw PDB any more.
        if (options.InternStrings) std::vector<std::byte>().swap(impl->data);

        PDB pdb;
        pdb.impl_ = std::move(impl);
        return pdb;
    }

    Function PDB::ResolveFunction(std::string_view name) const
    {
        if (!impl_)
            throw Error("PDB: not loaded (Shutdown was called)");
        const std::size_t idx = impl_->FindFunction(name);
        if (idx == kNotFound)
            throw Error("PDB: symbol not found: " + std::string(name));
        return impl_->BuildFunction(idx);
    }

    std::optional<Function> PDB::TryResolveFunction(std::string_view name) const
    {
        if (!impl_) return std::nullopt;
        const std::size_t idx = impl_->FindFunction(name);
        if (idx == kNotFound)
            return std::nullopt;
        return impl_->BuildFunction(idx);
    }

    std::size_t PDB::FunctionCount() const noexcept
    {
        return impl_ ? impl_->tables.FunctionCount() : 0;
    }

    Function PDB::FunctionAt(std::size_t index) const
    {
        if (!impl_)
            throw Error("PDB: not loaded (Shutdown was called)");
        if (index >= impl_->tables.FunctionCount())
            throw Error("PDB: function index out of range");
        return impl_->BuildFunction(index);
    }

    Global PDB::ResolveGlobal(std::string_view name) const
    {
        if (!impl_)
            throw Error("PDB: not loaded (Shutdown was called)");
        const std::size_t idx = impl_->FindGlobal(name);
        if (idx == kNotFound)
            throw Error("PDB: global not found: " + std::string(name));
        return impl_->BuildGlobal(idx);
    }

    std::optional<Global> PDB::TryResolveGlobal(std::string_view name) const
    {
        if (!impl_) return std::nullopt;
        const std::size_t idx = impl_->FindGlobal(name);
        if (idx == kNotFound)
            return std::nullopt;
        return impl_->BuildGlobal(idx);
    }

    std::size_t PDB::GlobalCount() const noexcept
    {
        return impl_ ? impl_->tables.GlobalCount() : 0;
    }

    Global PDB::GlobalAt(std::size_t index) const
    {
        if (!impl_)
            throw Error("PDB: not loaded (Shutdown was called)");
        if (index >= impl_->tables.GlobalCount())
            throw Error("PDB: global index out of range");
        return impl_->BuildGlobal(index);
    }

    std::size_t PDB::GlobalCountOfKind(SymbolKind kind) const noexcept
    {
        if (!impl_) return 0;
        const auto i = static_cast<unsigned>(kind);
        return i < kSymbolKindCount ? impl_->tables.globalKindCounts[i] : 0;
    }

    std::vector<Global> PDB::GlobalsOfKind(SymbolKind kind) const
    {
        std::vector<Global> out;
        if (!impl_) return out;
        out.reserve(GlobalCountOfKind(kind)); // exact size, single allocation
        const auto& kinds = impl_->tables.globalKinds;
        for (std::size_t i = 0; i < kinds.size(); ++i)
            if (kinds[i] == kind) out.push_back(impl_->BuildGlobal(i));
        return out; // already name-sorted: globals[] is, and we keep its order
    }

    Struct PDB::ResolveStruct(std::string_view name) const
    {
        if (!impl_)
            throw Error("PDB: not loaded (Shutdown was called)");
        const std::size_t idx = impl_->FindStruct(name);
        if (idx == kNotFound)
            throw Error("PDB: struct not found: " + std::string(name));
        return impl_->BuildStruct(idx);
    }

    std::optional<Struct> PDB::TryResolveStruct(std::string_view name) const
    {
        if (!impl_) return std::nullopt;
        const std::size_t idx = impl_->FindStruct(name);
        if (idx == kNotFound)
            return std::nullopt;
        return impl_->BuildStruct(idx);
    }

    std::size_t PDB::StructCount() const noexcept
    {
        return impl_ ? impl_->tables.StructCount() : 0;
    }

    Struct PDB::StructAt(std::size_t index) const
    {
        if (!impl_)
            throw Error("PDB: not loaded (Shutdown was called)");
        if (index >= impl_->tables.StructCount())
            throw Error("PDB: struct index out of range");
        return impl_->BuildStruct(index);
    }

    bool PDB::IsLoaded() const noexcept
    {
        return impl_ != nullptr;
    }

    ParseInfo PDB::GetParseInfo() const noexcept
    {
        if (!impl_) return {};
        return impl_->tables.timing;
    }

    MemStats PDB::MemoryUsage() const noexcept
    {
        if (!impl_) return {};
        const detail::ParseResult& t = impl_->tables;
        auto bytes = [](const auto& v) { return v.capacity() * sizeof(v[0]); };
        MemStats s{};
        s.rawPDB        = impl_->data.capacity();
        s.functionCount = t.FunctionCount();
        s.argumentCount = t.arguments.size();
        s.globalCount   = t.GlobalCount();
        s.structCount   = t.StructCount();
        s.fieldCount    = t.fields.size();
        s.functionTable = bytes(t.functions) + bytes(t.functionSizes) + bytes(t.functionGuide);
        s.argumentTable = bytes(t.firstArgument) + bytes(t.arguments);
        s.globalTable   = bytes(t.globals) + bytes(t.globalKinds) + bytes(t.globalGuide);
        s.structTable   = bytes(t.structs) + bytes(t.structGuide);
        s.fieldTable    = bytes(t.fields);
        s.stringArena   = t.symbolNames.size + t.structNames.size + t.memberStrings.size;
        return s;
    }

    void PDB::Shutdown() noexcept
    {
        impl_.reset();
    }
}