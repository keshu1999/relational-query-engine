# relational-query-engine

A C++20 relational query execution engine under development. The project starts
with iterator-based execution and sorting, then grows toward a SQL frontend,
optimization, and persistent storage.

## Implemented

- Typed values: signed 64-bit integers, doubles, booleans, strings, and typed NULLs.
- Owned rows and schemas with width, type, and nullability validation.
- Plan and iterator interfaces with `open()`, `next()`, and `close()`.
- In-memory scans and seeded synthetic-data scans.
- Execution options and cumulative scan/comparison/I/O counters.
- Compound-key row comparison with per-column direction and NULL placement.
- Stable in-memory merge sort with one reusable scratch buffer. Input is fully
  validated before sorting, so schema errors preserve rows and statistics.
- Unit tests for data types, execution lifecycle, ordering, stability, and errors.
- A Makefile entry point and `Test.cpp` driver with verified scan/sort demos.

The sorter is currently a standalone function, not yet an iterator operator.
There is no SQL parser, disk-backed table scan, or external sorting yet. The
execution memory budget is configurable but is not yet enforced; the current
sort requires the input and scratch buffer to fit in memory.

## Build and test

Requirements: CMake 3.20 or newer and a C++20-capable compiler. The convenience
wrapper additionally requires Make; direct CMake commands remain supported.

Run from the repository root:

```sh
make                 # build library, Test.exe, and tests (Debug by default)
make demo-scan       # run and verify the fixed in-memory scan
make demo-sort       # run and verify scan + standalone stable merge sort
make test            # run every unit and driver test
```

Additional commands:

```sh
make test-unit
make test-sort
make test-driver
make help
make test BUILD_DIR=out/release BUILD_TYPE=Release JOBS=2
```

The root Makefile delegates to CMake; it is not generated. Build output stays
under `BUILD_DIR`. For multi-configuration generators, `BUILD_TYPE` selects the
configuration to build/test. The demo targets locate the matching executable
through CMake rather than assuming its path.

`BUILD_DIR` must not resolve to the repository root: in-source builds (including
`BUILD_DIR=.`) are rejected to protect the handwritten Makefile. Use `build/`,
`out/release/`, or a separate directory. The full test suite checks this guard in
disposable source copies under the build directory.

Without the Makefile wrapper:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure
cmake --build build --target run-scan
cmake --build build --target run-sort
```

With the default single-configuration build, the driver is also callable directly:

```sh
./build/Test.exe --help
./build/Test.exe scan
./build/Test.exe sort
```

No argument selects `sort`. Unknown commands or extra arguments return exit code
2; verification/execution failures return 1; successful runs return 0. This is a
demo command dispatcher, not a SQL parser.

## Runnable features and checks

| Feature | Status | Command and expected result |
|---|---|---|
| In-memory Scan | Complete | `make demo-scan`: keys `3, 1, 2, 2`, four scanned/output rows, zero comparisons, `PASS: scan` |
| Standalone stable merge sort | Complete | `make demo-sort`: keys `1, 2, 2, 3`; `two-first` precedes `two-second`; comparison counts and `PASS: sort` |
| Data, context, generated scans, comparator, merge sort | Implemented and tested | `make test-unit`; nonzero exit on a failed assertion |
| Sort ordering/validation regression suite | Complete for standalone helper | `make test-sort`: NULLs/NaNs, compound keys, stability, boundary sizes, and malformed-input preservation |
| Driver interface | Complete for scan/sort demos | `make test-driver`: default/explicit commands, exact output, matching single-key comparison counters, help, and invalid-argument exit codes |
| SortPlan/SortIterator | Partial | Header and constructor/schema work exists, but is not linked into the executable yet |
| Enforced memory budget, external sorting, Witness, Filter, InStream, joins/sets, six query plans, advanced extensions | Unimplemented | No runnable targets claimed yet |

The demos compare complete output rows against fixed expected rows, including
duplicate-key payload order. These checks are independent of the sort comparator;
they are not yet a runtime Witness operator. The tests additionally use exact
fixtures, standard-library sorting, seeded inputs, and lifecycle/error checks.
Both demos intentionally use four rows. They collect results in memory and do
not demonstrate memory-cap enforcement, external sorting, or large-data handling.

## Roadmap

The ordering below prioritizes the core physical engine; it does not remove the
advanced features or optional project extensions from scope.

1. Connect sorting to `SortPlan`/`SortIterator` and add order/multiset witnesses.
2. Add row encoding, buffered temporary runs, memory accounting, loser-tree
   merging, and external sorting with graceful spilling.
3. Build filters, projections, duplicate elimination, aggregation, merge joins,
   and set operations, with end-to-end query-plan tests and measurements.
4. Complete advanced sorting and priority-queue extensions, including adaptive
   runs, asynchronous I/O, prefix comparisons, and replacement selection, plus
   the planned relational-operator extensions.
5. Add general expressions, a catalog and binder, SQL parsing, planning,
   optimization, and a CLI.
6. Extend into persistent storage and indexes, with GitHub-ready documentation
   and automation. Testing and correctness checks continue throughout.

## Layout

- `include/rqe/`: public data, execution, operator, and sorting interfaces.
- `src/`: implementations corresponding to the public interfaces.
- `tests/unit/`: executable test suites.
- `tests/common/`: shared assertions and small in-memory execution helpers.
- `cmake/`: compiler options and warning configuration.
- `Makefile`: convenience build, demo, and test commands.
- `Test.cpp`: current scan/sort demo driver; future physical query entry point.
- `tests/cmake/`: executable-level CLI/output checks.
