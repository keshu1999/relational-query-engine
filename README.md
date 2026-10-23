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

The sorter is currently a standalone function, not yet an iterator operator.
There is no SQL parser, disk-backed table scan, or external sorting yet. The
execution memory budget is configurable but is not yet enforced; the current
sort requires the input and scratch buffer to fit in memory.

## Build and test

Requirements: CMake 3.20 or newer and a C++20-capable compiler.

Run from the repository root:

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

Run only the merge-sort test suite:

```sh
ctest --test-dir build -R '^merge_sort$' --output-on-failure
```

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
