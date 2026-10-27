# Relational Query Engine

A C++20 query execution engine built around composable iterators. The project
focuses on relational operators and sorting, with a SQL frontend and query
optimization planned for later development.

## Capabilities

- Typed rows and schemas supporting integers, doubles, booleans, strings, and NULLs.
- In-memory scans and seeded synthetic-data generation.
- Compound sort keys with per-column ascending/descending order and NULL placement.
- Stable in-memory merge sort.

The engine is under development. Sorting is currently available as a standalone
algorithm; integration into the iterator pipeline is in progress. External
sorting, joins, aggregation, and SQL parsing are not yet available. Memory
budgets are configurable but not yet enforced.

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

Run the included scan and sort examples:

```sh
make demo-scan
make demo-sort
```

Both examples use a small in-memory dataset and print the resulting rows and
execution counters. The sort example preserves input order among equal keys.
Queries are currently assembled in C++; the executable does not accept SQL.

Use `make help` for additional build and test commands.

## Project layout

```text
include/rqe/   Public interfaces
src/           Implementations
tests/         Test suites and support code
cmake/         Build configuration
Test.cpp       Example driver
```
