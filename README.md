# Relational Query Engine

A C++20 query execution engine built around composable iterators. The project
focuses on relational operators and sorting, with a SQL frontend and query
optimization planned for later development.

## Capabilities

- Typed rows and schemas supporting integers, doubles, booleans, strings, and NULLs.
- In-memory scans.
- Budget-aware binary row encoding and decoding.
- Compound sort keys with per-column ascending/descending order and NULL placement.
- Stable in-memory merge sort, available as an iterator operator.
- Input/output witnesses for sort ordering and probabilistic row preservation.

The engine is under development. The sort iterator currently requires its input
to fit in memory. External sorting, joins, aggregation, and SQL parsing are not
yet available. Execution budgets cover participating row and sort-buffer
allocations; complete query-wide memory accounting is still in progress.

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

Use `make help` for additional build and test commands.

## Configuration

`include/rqe/config/execution_defaults.hpp` sets the generic execution budget
(64 MiB). The example driver uses `include/MemHierarchy.h` through the project
options helper, which defaults to and caps project budgets at `MEMORY_SIZE`
(100 MB). Smaller budgets can be supplied through the C++ options API.

`MemHierarchy.h` also records cache and SSD/HDD parameters for planned storage
support. Device page sizes are unset (`0`) until buffered I/O is implemented;
these settings do not enable storage tiers yet.

## Project layout

```text
include/rqe/   Public interfaces
src/           Implementations
tests/         Test suites and support code
cmake/         Build configuration
Test.cpp       Example driver
```

Seeded synthetic scans live in `tests/common` as reusable test input sources.
