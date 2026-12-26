# MemPDB - Benchmark Report

Complete performance, memory, and accuracy stats for the MemPDB parser,
produced by the bundled test/benchmark harness (`tests/test_main.cpp`).

All timings are measured with the CPU timestamp counter (`RDTSC`/`RDTSCP`,
`tests/Timer.hpp`), calibrated once against `QueryPerformanceCounter` and pinned
to one core during calibration. Each configuration is parsed **100 times**; the
tables report the **best** (lowest-noise) and **median** of those runs after a
5-iteration warm-up. The input buffer is copied fresh before every timed parse,
and the copy is *not* timed. Per-phase timings come from the best run.

To regenerate: build the `mempdb_tests` target and run it; it writes
`mempdb_report.txt` next to the executable. This document is a curated write-up
of that report, with the same row labels the harness prints.

---

## 1. Environment

| | |
|---|---|
| CPU | AMD Ryzen 7 9800X3D (8 cores / 16 threads) |
| TSC frequency (calibrated) | 4.691 GHz |
| `hardware_concurrency()` (as seen by process) | 16 |
| RAM | 61.6 GB |
| OS | Windows 10 Pro, build 19045 |
| Compiler | MSVC (Visual Studio 2022, cl 19.44), C++20 |
| Build flags | `/O2 /permissive-` + LTCG / whole-program optimization (IPO) |
| CRT | static (`/MT`) |

---

## 2. Inputs

Two PDBs are used so every code path is exercised:

| PDB | Kind | On-disk size | What it carries |
|---|---|---|---|
| `ntdll.pdb` | **Public / stripped** (Microsoft symbol server) | 1,625,088 B (1,587 KB) | public symbols (functions + data globals, with names + RVAs), the full TPI type stream (structs) and sizes for 1,050 functions, but **no** argument names or types |
| `mempdb_fixture.pdb` | **Private / full debug** (`/Zi /Od /GR`) | ~6.0 MB | everything: proc records (sizes), argument lists (names + types), struct field layouts, and a polymorphic class so vtable/RTTI symbols are emitted |

Most tables below use **ntdll** (the realistic large input). Because a stripped
public PDB has **zero private argument info**, the argument table is always empty
there - so a separate **fixture matrix** (sec7) shows what arguments actually cost.

**Record counts (ntdll, `everything` tier):** 4,484 functions  /  0 arguments  / 
1,822 globals  /  597 structs  /  6,135 fields.

> Earlier reports counted 6,306 "functions" - that lumped data symbols in with
> code. Splitting on the `fFunction` flag gives the accurate 4,484 functions +
> 1,822 globals.

---

## 3. Headline numbers (ntdll.pdb, 1.55 MB)

| Metric | Value |
|---|---|
| Parse - function names + RVAs only | **0.21 ms**, 136.8 KB |
| Parse - globals only | **0.12 ms**, 98.8 KB |
| Parse - everything | **0.61 ms**, 590.0 KB |
| Parse - everything, interning off | 0.55 ms, 2,177.0 KB |
| Symbol lookup (binary search over 4,484 fns) | **~30 ns / call** |
| Tiering speedup (everything -> fn-names) | **2.8x** |
| Interning memory saving | **3.7x** (2,177.0 -> 590.0 KB) |
| Accuracy | **86 / 86 checks pass** |

---

## 4. Configuration matrix - what each combination costs (ntdll)

The library lets you turn each body of work on independently. This is the full
cross-product of the useful combinations, **speed and memory from the same
runs**, so the two line up row-for-row.

The flag columns: **Fn** = function table, **Sz** = function sizes, **Ar** =
argument names/types, **Gl** = global (data-symbol) table, **St** = struct
layouts.

| config | Fn | Sz | Ar | Gl | St | best ms | median ms | total KB |
|---|:--:|:--:|:--:|:--:|:--:|---:|---:|---:|
| fn-names      | * | | | | | 0.21 | 0.23 | 136.8 |
| fn+sizes      | * | * | | | | 0.35 | 0.38 | 154.3 |
| fn+args       | * | | * | | | 0.32 | 0.34 | 136.8 |
| fn+sizes+args | * | * | * | | | 0.30 | 0.40 | 154.3 |
| globals       | | | | * | | **0.12** | 0.14 | 98.8 |
| structs       | | | | | * | 0.28 | 0.35 | 336.9 |
| fn+globals    | * | | | * | | 0.22 | 0.29 | 235.6 |
| everything    | * | * | * | * | * | 0.61 | 0.80 | 590.0 |

*(`fn+args` takes no more memory than `fn-names` because ntdll has no private
argument data - the arg table is empty here; see the fixture matrix in sec7 for
the real argument cost.)*

**What the numbers say:**

- **The cheapest useful result is `globals` (0.12 ms / 98.8 KB)** - it scans the
  public symbol stream, keeps only data symbols, and skips the function sort
  entirely.
- **`fn-names` (0.21 ms)** is the cheapest function result; adding the global
  table on top (`fn+globals`, 0.22 ms) reuses the same symbol scan, so it is
  hardly more expensive than functions alone.
- **Anything that needs module streams costs ~0.3 ms regardless of which detail
  you pull.** `fn+sizes`, `fn+args`, and `fn+sizes+args` all land in the same
  band because the extra cost is matching the procs in the per-module symbol
  streams to functions, not the specific field you fill from them. If you need
  either sizes or args, you may as well take both. (The exact ordering inside
  this band is within the measurement noise - see the note below.)
- **`structs` (0.28 ms)** is independent of the symbol path - it reads only the
  TPI type stream.
- **`everything` (0.61 ms)** ~ the symbol path + module walk + struct decode,
  i.e. the sum of the parts.

> Measurement noise: at a few hundred microseconds per parse, page faults and the
> scheduler make absolute times wobble run to run, and the within-band ordering
> of the `fn+*` rows is not stable (this run put `fn+sizes+args` *below*
> `fn+args`). Best-of-100 is the headline figure; medians run noticeably higher
> (`everything` median 0.80 ms vs best 0.61). See sec10 for run-to-run spread.

---

## 5. Speed - per-phase breakdown (ntdll)

Time in **milliseconds**, from the best run of each config. Columns are the parse
phases in execution order.

| config | best | MSF | TPI | PubSym | Sort | Mods | Struct | Intern |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| fn-names      | 0.214 | 0.002 | 0.000 | 0.049 | 0.068 | 0.000 | 0.000 | 0.035 |
| fn+sizes      | 0.346 | 0.002 | 0.000 | 0.051 | 0.069 | 0.103 | 0.000 | 0.042 |
| fn+args       | 0.317 | 0.002 | 0.000 | 0.050 | 0.069 | 0.094 | 0.000 | 0.024 |
| fn+sizes+args | 0.299 | 0.002 | 0.000 | 0.041 | 0.071 | 0.086 | 0.000 | 0.027 |
| globals       | 0.122 | 0.002 | 0.000 | 0.021 | 0.026 | 0.000 | 0.000 | 0.012 |
| structs       | 0.284 | 0.002 | 0.028 | 0.000 | 0.000 | 0.000 | 0.159 | 0.032 |
| fn+globals    | 0.221 | 0.002 | 0.000 | 0.041 | 0.079 | 0.000 | 0.000 | 0.035 |
| everything    | 0.608 | 0.002 | 0.032 | 0.048 | 0.109 | 0.091 | 0.183 | 0.082 |
| full-serial   | 0.615 | 0.002 | 0.032 | 0.048 | 0.111 | 0.090 | 0.185 | 0.083 |
| full-noIntern | 0.546 | 0.002 | 0.032 | 0.048 | 0.108 | 0.089 | 0.184 | 0.082 |

| Phase | Work | Gated by |
|---|---|---|
| **MSF** | Parse MSF container, stream directory, DBI/section headers. | always |
| **TPI** | Index the type-info records (and the IPI ones if procs use them), pick out struct definitions. | structs, or args if a proc has a type |
| **PubSym** | Scan public symbols -> split functions/globals on `fFunction`, filter globals by SymbolKind, resolve RVAs. | functions or globals |
| **Sort** | Name-sort function + global tables (radix sort, 8 name bytes at a time). | functions or globals |
| **Mods** | Match the procs in the per-module symbol streams to functions by address, for sizes + arguments. | sizes or args |
| **Struct** | Decode `LF_STRUCTURE/CLASS/UNION` -> field-list member layouts; name-sort them. | structs |
| **Intern** | Copy names into exactly sized arenas and build the final tables. | always |

Observations:
- **Skipped phases are exactly 0.000 ms** - disabling a tier removes its work,
  visible in every row above (e.g. `globals` has TPI/Mods/Struct at 0).
- **Struct decode (~0.16-0.18 ms)** is the single largest phase in a full parse -
  597 field lists, 6,135 members.
- **Streams are read in place.** Only a record that crosses between two
  non-adjacent parts of the file is copied, so MSF and TPI cost next to nothing.
- **Releasing the raw PDB** is not part of any phase; it is most of the difference
  between the sum of the phases and the total.
- **Symbol categorization is free** - it rides inside the existing PubSym scan as
  a few byte-compares on the name already in hand.

---

## 6. Memory - full per-table breakdown (ntdll)

Live heap owned by the `PDB` instance, in **KB**, from `PDB::MemoryUsage()`.
`rawPDB` is the source buffer (freed by interning) and `streams` is always 0, as
streams are not copied; the rest are output tables; `arena` is interned strings.

| config | rawPDB | streams | fnTable | argTable | glbTable | structTbl | fieldTbl | arena | **TOTAL** |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| fn-names      | 0.0 | 0.0 | 37.2 | 0.0 | 0.0 | 0.0 | 0.0 | 99.6 | **136.8** |
| fn+sizes      | 0.0 | 0.0 | 54.8 | 0.0 | 0.0 | 0.0 | 0.0 | 99.6 | **154.3** |
| fn+args       | 0.0 | 0.0 | 37.2 | 0.0 | 0.0 | 0.0 | 0.0 | 99.6 | **136.8** |
| fn+sizes+args | 0.0 | 0.0 | 54.8 | 0.0 | 0.0 | 0.0 | 0.0 | 99.6 | **154.3** |
| globals       | 0.0 | 0.0 | 0.0 | 0.0 | 16.9 | 0.0 | 0.0 | 81.9 | **98.8** |
| structs       | 0.0 | 0.0 | 0.0 | 0.0 | 0.0 | 9.6 | 239.6 | 87.6 | **336.9** |
| fn+globals    | 0.0 | 0.0 | 37.2 | 0.0 | 16.9 | 0.0 | 0.0 | 181.4 | **235.6** |
| everything    | 0.0 | 0.0 | 54.8 | 0.0 | 16.9 | 9.6 | 239.6 | 269.1 | **590.0** |
| everything, no interning | 1587.0 | 0.0 | 54.8 | 0.0 | 16.9 | 9.6 | 239.6 | 269.1 | **2177.0** |

Key facts:
- **Interning frees the raw input.** Names are copied into compact arenas either
  way, so with interning on nothing else has to stay. That is the 3.7x reduction
  (2,177.0 -> 590.0 KB, saving 1,587.0 KB).
- **You pay only for what you ask for.** `fn-names` has 0 bytes of
  global/struct/field memory; `globals` has 0 bytes of function table; `structs`
  has 0 bytes of function/global table.
- **`sizes` adds 4 bytes per function, `args` adds nothing on ntdll** - the public
  PDB has no arg data (see sec7 for the cost when args *are* present). A PDB
  without any proc sizes does not pay for the size table either.
- **Smallest table preset is `globals` at 98.8 KB; `fn-names` is 136.8 KB.**

**Per-record footprint** - internal stored-record size (what each table row
costs in the heap), including half a byte per record of lookup index:

| Table | Bytes / record |
|---|---|
| Function record | 8.5 B, + 4 B with sizes, + 4 B with arguments |
| Global record | 9.5 B |
| Struct record | 16.5 B |
| Field / argument record | 40 B |

*(`sizeof` reports Function=48, Argument=40, Global=24, Struct=40, Field=40 bytes
for the public API value types. Functions, globals and structs are assembled on
lookup and returned by value; arguments and fields are handed out as a
`std::span`, so they are stored exactly as they are.)*

**Records produced per config** (proof that disabling a tier produces zero of
its records, on ntdll):

| config | functions | args | globals | structs | fields |
|---|---:|---:|---:|---:|---:|
| fn-names      | 4,484 | 0 | 0 | 0 | 0 |
| fn+sizes      | 4,484 | 0 | 0 | 0 | 0 |
| fn+args       | 4,484 | 0 | 0 | 0 | 0 |
| fn+sizes+args | 4,484 | 0 | 0 | 0 | 0 |
| globals       | 0 | 0 | 1,822 | 0 | 0 |
| structs       | 0 | 0 | 0 | 597 | 6,135 |
| fn+globals    | 4,484 | 0 | 1,822 | 0 | 0 |
| everything    | 4,484 | 0 | 1,822 | 597 | 6,135 |

*(args = 0 everywhere because ntdll is stripped; the fixture in sec7 produces real
argument records.)*

---

## 7. Fixture matrix - the real cost of arguments (private PDB)

ntdll has no private argument info, so its argument table is always empty. The
fixture is built with full debug info, so it exercises the argument path. Same
config rows, measured on the fixture:

| config | best ms | fnTbl KB | argTbl KB | structTbl KB | fieldTbl KB | total KB |
|---|---:|---:|---:|---:|---:|---:|
| fn-names      | 0.331 | 21.8 | 0.0 | 0.0 | 0.0 | 257.9 |
| fn+sizes      | 0.640 | 32.1 | 0.0 | 0.0 | 0.0 | 268.1 |
| fn+args       | 1.115 | 21.8 | 110.7 | 0.0 | 0.0 | 383.3 |
| fn+sizes+args | 0.972 | 32.1 | 110.7 | 0.0 | 0.0 | 393.6 |
| structs       | 0.354 | 0.0 | 0.0 | 9.8 | 87.6 | 147.0 |
| everything    | 1.261 | 32.1 | 110.7 | 9.8 | 87.6 | 596.0 |

What this shows that ntdll can't:
- **Arguments cost 110.7 KB of arg table** here (`fn+args` - `fn-names` =
  +125.4 KB total: 110.7 KB is the argument records and where each function's
  begin, the rest is the argument-name and type-name strings, most of which repeat
  and are stored once). They are the 2,572 arguments of 1,289 functions, C++ ones
  included.
- **`fn+sizes` adds 4 bytes per function** (+10.2 KB). The larger cost of sizes is
  the module-stream walk, which shows up as the jump from 0.33 ms to 0.64 ms.
- **`structs` here has fnTbl=0** (function table correctly skipped), with the
  struct/field tables populated - confirming per-tier isolation on a PDB that has
  full type info.
- **The fixture's module streams are larger and denser than ntdll's**, so its
  module-walk-dependent configs (`fn+sizes`, `fn+args`, `everything`) cost more
  in absolute terms than the same configs on the bigger-but-stripped ntdll -
  detail volume, not file size, drives parse time.

---

## 8. Speed - derived metrics (ntdll)

| Metric | Value |
|---|---|
| Tiering speedup (everything -> fn-names) | **2.8x** |
| Parallel module parse (this input) | 1.01x - *intentionally serial here* |
| Module-stream volume (ntdll) | 0.1 MB |
| Lookup latency | ~30 ns / call (500,000 calls over 4,484 fns) |
| Per-function parse cost - fn-names | ~ 0.05 us / function |
| Per-symbol parse cost - everything | ~ 0.10 us / (function + global) |

**On parallelism:** module-stream parsing is multi-threaded, but thread spawn
(~0.5 ms on Windows) only pays off above ~6 MB of symbol data. ntdll's module
streams are 0.1 MB, so the library runs them serially (0.61 ms with and without
`Parallel`). The threshold makes the parallel path a win only on large PDBs.

**On lookup:** ~30 ns/call over a 4,484-entry table is ~ log2(4484) ~ 12.1
comparisons (a few ns each). The first 8 search a small index with the leading 8
characters of every 16th name, as integers; only the last 4 visit the records in
between. (The figure jitters run-to-run; three measured runs gave
34.1 / 43.1 / 30.5 ns. It is for looking up one name over and over; names in
random order take ~100 ns, most of it cache misses.)

---

## 9. Symbols & categories

Every non-function public symbol is classified during the single symbol scan
into a `SymbolKind`, from its MSVC name decoration:

| Kind | Decoration | Meaning |
|---|---|---|
| `Variable` | `?name@@3..A` | ordinary global/static data |
| `Constant` | `?name@@3..B` / `..D` | const-qualified global data |
| `Vtable` | `??_7..@@6B@` | virtual function table |
| `VbTable` | `??_8..` | virtual base table |
| `Rtti` | `??_R0..??_R4` | RTTI descriptor / object locator |
| `StringLiteral` | `??_C..` | compiler-emitted string literal |
| `Unknown` | - | data symbol matching none of the above |

**Category breakdown - ntdll.pdb (1,822 globals):** 751 Variable  /  1,071
StringLiteral  /  0 of each other kind. (A stripped public PDB exposes no
vtables/RTTI/consts as distinct publics - the fixture, built with `/GR`, does;
see sec11.)

**Per-category access (no re-scan):**
- `GlobalCountOfKind(kind)` - O(1), counts tallied during the scan.
- `GlobalsOfKind(kind)` - name-sorted `vector<Global>`, allocates exactly
  `count` entries on demand; categories you never ask for cost nothing.
- `GlobalKindMask` on `ParseOptions` filters *before* storing, so e.g.
  vtables-only never allocates for the categories you skip.

---

## 10. Run-to-run stability

Three consecutive full suite runs (best-time, ms):

| config | run 1 | run 2 | run 3 |
|---|---:|---:|---:|
| fn-names   | 0.215 | 0.208 | 0.214 |
| globals    | 0.123 | 0.118 | 0.122 |
| everything | 0.610 | 0.610 | 0.608 |
| lookup (ns)| 34.1 | 43.1 | 30.5 |

Best-times are stable to within ~5%. The lookup figure is not, as it is the
average of a single pass. Run 3 is the one used throughout this document. Medians
are noisier, which is why best-of-100 is the headline figure.

---

## 11. Accuracy - 86 / 86 checks pass

**Differential consistency (public PDB)** - names-only, sizes, no-intern, and
serial all produce identical name->RVA mappings; sizes match across tiers
(thread-safe); names-only yields zero sizes/args (work was actually skipped).

**Globals** - non-empty, all RVAs non-zero, name-sorted; function and global
tables never overlap (the `fFunction` split is correct); per-category counts sum
to the total; `GlobalCountOfKind` matches a manual tally; `GlobalsOfKind`
returns exactly the matching tagged entries.

**Preset selectivity** - presets allocate exactly what they claim
(`FunctionsOnly` no global/struct/field memory; `GlobalsOnly` no function/struct
memory; `StructsOnly` no function/global memory; `GlobalKindMask` stores only
the requested kind).

**Table invariants** - function and struct tables name-sorted, no RVA is 0,
every `Arguments`/`Fields` span length equals its declared count.

**Fragmented files** - both PDBs, rewritten so that no stream has two adjacent
blocks left, parse to exactly the same result as the originals.

**Ground truth (private fixture):**

| Function | Size | Args (decoded types) |
|---|---:|---|
| `fixture_add` | 21 | `int a, int b` |
| `fixture_five` | 43 | `int a, int b, int c, int d, int e` |
| `fixture_mixed` | 41 | `int a, double b, char c` |
| `fixture_ptr` | 25 | `const char* s, unsigned int n` |
| `fixture_variadic` | 39 | `const char* format, ...` |
| `fixture_optimized` | 7 | `int first, int unused, int last` |
| `FixtureShape::scale` | 37 | `int factor, double by` |
| `FixtureFoldedInt` | 13 | `const int* number` |
| `FixtureFoldedFloat` | 13 | `const float* real` |

Procs are matched to functions by address, so C++ functions have sizes and
arguments like any other; the implicit `this` is not one of them. The linker folds
the last two functions into one, and each still gets its own arguments. Two
instances of a template that end up there too get none, as there is no telling
which is which.

| Struct | Size | Fields (offset / type / name) |
|---|---:|---|
| `FixturePoint` | 16 | `+0 int x`, `+4 int y`, `+8 double z` |
| `FixtureMix` | 40 | `+0 char tag`, `+8 void* ptr`, `+16 unsigned __int64 id`, `+24 int[] arr` |

| SymbolKind | Example classified from the fixture |
|---|---|
| Vtable | `??_7DNameNode@@6B@` |
| Rtti | `??_R0?AUFixtureShape@@@8` |
| StringLiteral | `??_C@_00CNPNBAHC@@` |
| Constant | a `?...@@3?B`-decorated const global |

These confirm correct pointer rendering (`void*`, `const char*`), 64-bit
primitives (`unsigned __int64`), arrays (`int[]`), exact x64 offsets/sizes, and
that no `??_`-prefixed special symbol is ever misfiled as Variable/Constant.

---

## 12. How to reproduce

```sh
# Configure + build (from the repo root)
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release

# Run the suite (writes mempdb_report.txt next to the exe)
build/Release/mempdb_tests.exe [public.pdb] [fixture.pdb]
```

With no arguments it auto-locates `ntdll.pdb` and `mempdb_fixture.pdb` in the
build output directory. Exit code is 0 iff all accuracy checks pass.

*Numbers in this document were measured on the environment in sec1. Absolute
timings vary with hardware; the relative results (tiering speedup, interning
savings, per-phase distribution, per-config memory) are the portable takeaways.*
