# Relational Query Engine

A C++20 query execution engine built around composable iterators. The project
focuses on relational operators and sorting, with a SQL frontend and query
optimization planned for later development.

## Capabilities

- Typed rows and schemas supporting integers, doubles, booleans, strings, and NULLs.
- In-memory and file-backed scans, and a filter operator with SQL NULL semantics.
- Budget-aware binary row encoding and decoding.
- Buffered temporary-run I/O with record integrity checks.
- Compound sort keys with per-column ascending/descending order and NULL placement.
- Stable external merge sort: input that fits is sorted in memory; larger input
  spills sorted runs and merges them with a stable loser tree, adding
  intermediate merges and shrinking merge buffers when the budget is tight.
- Graceful degradation into and beyond one merge step. Input just beyond memory
  spills only part of it and merges the rest straight from memory, so the data
  written grows with the excess instead of jumping to the whole input; when runs
  outnumber the final fan-in, only the smallest contiguous runs merge first.
- Operators that hold rows between `next()` calls, such as a finished sort, can
  move them to temporary storage on request without changing their output: a
  merge join keeps half the budget for its right input this way, and a sort short
  of memory asks its input to do so before spilling its own rows.
- Sort measurements: input/output rows, run counts and sizes, merge fan-ins, and
  comparison counts with a log2(N!) reference.
- Duplicate removal and grouped aggregation (`COUNT(*)`, `COUNT`, `SUM`, `MIN`,
  `MAX`, `AVG`) in two placements: inside `Sort`, where tied keys collapse during
  run formation and again while runs merge, and in `InStream` over sorted input.
- `MergeJoin` over inputs sorted on their keys: inner; left, right, and full
  outer; left/right semi and anti joins; and intersection, union, and
  difference with DISTINCT semantics. Joins never match NULL keys, and a
  many-to-many key group that outgrows memory is replayed from a run file.
- Input/output witnesses that verify each operator's result at end of input,
  using fingerprints, so a mismatch proves an error and a match is strong
  probabilistic evidence:
  - Sort: key order and preservation of every input row.
  - Distinct and grouping: strictly increasing keys, equal input and output key
    sets, `COUNT(*)`, `COUNT`, and integer `SUM` per group, and `MIN`/`MAX`
    values that occur in their group. Floating-point `SUM` and `AVG`, and
    whether `MIN`/`MAX` are the extremes, are left to the oracle tests.
  - Filter: output equal to the input rows that satisfy the predicate.
  - MergeJoin: joined pairs (including which rows pair with which), unmatched
    rows, semi/anti rows, and set rows, predicted from both inputs' key groups.
- Runnable query plans 1-6, each with its own test file.
- Persistent binary results with checked completion and no-overwrite publication.

The engine is under development; SQL parsing and the extra-credit features
(read-ahead, offset-value coding, cache-sized runs, adaptive sorting, hash join,
multi-tier sorting) are not yet available.

Memory accounting covers rows, sort buffers, run descriptors and their paths, an
estimate of each open run file's bookkeeping, join groups, and witness state.
Plan and iterator objects, schemas held by operators, and the reported
statistics are not charged; per-run statistics lists are capped while their
totals stay exact. A sort rejects rows too large to guarantee a two-way merge,
and budgets of a few tens of KiB can fail with `bad_alloc` in queries that keep
several sorts open at once, because their merge readers and the witnesses'
retained rows no longer fit.

## Build

Requires a C++20 compiler and CMake 3.20 or newer. The convenience commands
below also require Make.

```sh
make
make test
```

The default build uses Debug configuration and writes output to `build/`.
For a Release build:

```sh
make BUILD_DIR=out/release BUILD_TYPE=Release
```

CMake can also be used directly:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
```

## Usage

Run the included scan, sort, and witness examples:

```sh
make demo-scan
make demo-sort
make demo-witness
```

The examples use a small in-memory dataset and print the resulting rows and
execution counters. The witness example checks sorted order and compares
input/output fingerprints; fingerprints are probabilistic. Both sort examples
preserve input order among equal keys.
Queries are currently assembled in C++; the executable does not accept SQL.

Sort generated input under a chosen budget, or sweep sizes around its
boundaries:

```sh
make sort-spill     # 20,000 rows under 64 KiB
make sort-sweep     # sizes around the in-memory and single-merge boundaries at 1 MiB
./build/Test.exe sort 100000 1048576 duplicates compound
./build/Test.exe sort-sweep 65536 descending
```

`sort ROWS MEMORY_BYTES [DISTRIBUTION] [single|compound]` sorts generated
`sort_input(key INT64 nullable, seq INT64, payload STRING)` rows, where seq is
each row's input position and payloads are 20 to 60 bytes. DISTRIBUTION is
`random` (default), `ascending`, `descending`, `duplicates` (ten key values),
`constant`, or `nulls` (every fourth key NULL, sorted last). A single key sorts
on key; a compound key then sorts seq descending. The sort runs between
witnesses, the driver independently checks key order and, among tied keys, the
seq order stability requires, and it prints comparisons against log2(N!), run
counts and sizes, resident rows, merges, fan-ins, peak memory, and bytes moved.
`sort-sweep MEMORY_BYTES [DISTRIBUTION] [single|compound] [MAX_ROWS]` searches
for the largest input sorted entirely in memory and the largest merged in one
step (up to MAX_ROWS, default 200,000), then tabulates sorts on both sides of
each, so the table shows whether rows written, merges, and comparisons per
log2(N!) change smoothly across both boundaries.

Run the file pipeline with new output paths:

```sh
./build/Test.exe file-demo example.run
./build/Test.exe file-sort example.run sorted.run
```

`file-demo` creates a small input fixture, sorts it with input/output witnesses,
and saves the result. `file-sort` reads and writes the engine's binary run format
using the example schema `(key INT64, label STRING)` and sorts by key, spilling
to temporary runs when the input exceeds the memory budget. Both commands print
the sort measurements. Output parent directories must exist; output files must
be new. Publication requires filesystem hard-link support.

`make demo-file-sort` writes `build/file-sort-demo.run` with the default build
directory; subsequent runs require a new output path through the CLI.

Run the six query plans:

```sh
make query-1        # students s, enrollment e where s.id = e.id
make query-2        # ... and s.year = 'junior' and e.grade = 'D'
make query-3        # students s left join enrollment e on s.id = e.id
make query-4        # ... joined with courses c on c.no = e.no (two merge joins)
make query-5        # count(A) group by B, in InStream and inside Sort
make query-6        # count(distinct A) group by B, as two operators
./build/Test.exe query-4 20000 65536
./build/Test.exe query-5 in-sort 200000 65536
```

Queries 1-4 read small `students`, `enrollment`, and `courses` fixtures with
duplicate and unmatched ids, NULL ids, years, and grades, and an enrollment in
an unknown course. Queries 5 and 6 read a 13-row `T(A INT64, B STRING)` fixture
with duplicates, NULL A values, a group whose A values are all NULL (reported
as count 0), and a NULL B group. The driver prints each result row and checks
it against the expected fixture output, and every operator in these plans runs
between input and output witnesses. Supplying `ROWS MEMORY_BYTES` instead
generates input of that size under the given budget (at most `MEMORY_SIZE`)
and prints the sort measurements, so small budgets show spilled runs and
intermediate merges.

Run the tests by area:

```sh
make test           # everything
make test-unit      # unit tests of every component
make test-sort      # comparator, merge sort, loser tree, Sort, and sort driver
make test-grouping  # distinct and grouping in Sort and InStream, with witnesses
make test-join      # MergeJoin joins and set operations, with witnesses
make test-witness   # input/output witnesses, including tampered results
make test-queries   # the six query plan tests and the query driver checks
make test-query-4   # one query's own test file (test-query-1 to test-query-6)
make test-storage   # row codec, run files, file scan, and result writing
make test-driver    # Test.exe commands, outputs, and exit codes
```

`make help` lists every target and the `BUILD_DIR`, `BUILD_TYPE`, and `JOBS`
options.

## Configuration

`include/rqe/config/execution_defaults.hpp` sets the generic execution budget
(64 MiB). The example driver uses `include/MemHierarchy.h` through the project
options helper, which defaults to and caps project budgets at `MEMORY_SIZE`
(100 MB). Smaller budgets come from the driver's `MEMORY_BYTES` argument or the
C++ options API.

`MemHierarchy.h` also records cache and SSD/HDD parameters. Modeled I/O buffers
are 256 KiB for SSD and 4 MiB for HDD; the file examples use the SSD buffer size.
These settings do not enable automatic storage tiers or enforce device capacity.

## Project layout

```text
include/rqe/            Public interfaces
src/                    Implementations
examples/query_plans/   Query plan builders and their input relations
tests/                  Test suites, query plan tests, and support code
cmake/                  Build configuration
Test.cpp                Example driver
```

Seeded synthetic scans live in `tests/common` as reusable test input sources.
