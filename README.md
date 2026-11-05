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
- Sort measurements: input/output rows, run counts and sizes, merge fan-ins, and
  comparison counts with a log2(N!) reference.
- Duplicate removal and grouped aggregation (`COUNT(*)`, `COUNT`, `SUM`, `MIN`,
  `MAX`, `AVG`) in two placements: inside `Sort`, where tied keys collapse during
  run formation and again while runs merge, and in `InStream` over sorted input.
- Input/output witnesses: sort order with probabilistic row preservation, and
  distinct/grouping checks for key uniqueness, key-set bit-vector filters, and
  reconciled aggregate values.
- Runnable query plans 5 (`count(A) group by B`) and 6
  (`count(distinct A) group by B`), each with its own test file.
- Persistent binary results with checked completion and no-overwrite publication.

The engine is under development. Merge joins, set operations, query plans 1-4,
and SQL parsing are not yet available. Execution budgets cover row, sort,
run-file, and witness allocations; complete query-wide memory accounting is
still in progress.
Each row must be much smaller than the memory budget: at small budgets, rows of
about a fifth of the budget or more are rejected before merging begins.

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

Run queries 5 and 6 over `T(A INT64, B STRING)`:

```sh
make query-5
make query-6
./build/Test.exe query-5 in-sort 200000 65536
```

`make query-5` and `make query-6` run each query twice, with grouping in
`InStream` and inside `Sort`, over a 13-row fixture that covers duplicates,
NULL A values, a group whose A values are all NULL (reported as count 0), and a
NULL B group; the driver verifies the printed groups. Every operator in these
plans runs between input and output witnesses. Supplying `ROWS MEMORY_BYTES`
instead generates that many rows under the given budget (at most `MEMORY_SIZE`)
and prints the sort measurements, so small budgets show spilled runs and
intermediate merges.

Use `make test-grouping` for distinct/grouping tests, `make test-queries` for
the query plan tests, and `make test-storage` for codec, run-file, scan, and
result-writing tests. Use `make help` for additional build and test commands.

## Configuration

`include/rqe/config/execution_defaults.hpp` sets the generic execution budget
(64 MiB). The example driver uses `include/MemHierarchy.h` through the project
options helper, which defaults to and caps project budgets at `MEMORY_SIZE`
(100 MB). Smaller budgets can be supplied through the C++ options API.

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
