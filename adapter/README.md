# Test Kit Adapter

This folder runs the public test kit, and any test built the same way, against the engine. The kit builds each query from fixed plan classes (`ScanPlan`, `SortPlan`, `InStreamPlan`, `MergeJoinPlan`, `FilterPlan`, `WitnessPlan`, `WritePlan`, and the optional `HashJoinPlan`) whose `Plan::init ()` returns an iterator with `Record * next ()`. The adapter's classes record their arguments, and `init ()` turns the test's tree into the engine's own plan, with the engine's witnesses where the test placed `WitnessPlan`, and runs it. Every row comes from the engine's operators, and the adapter only reads the kit's tables and writes its result files.

## Running the Kit

With the kit and this repository side by side, in paths without spaces:

```sh
cd public_tests_released
make test ENGINE=../relational-query-engine/adapter/engine ADAPTER=../relational-query-engine/adapter \
  ENGINE_FLAGS="-std=c++20 -I../relational-query-engine/include -I../relational-query-engine/examples/query_plans" \
  ENGINE_LIBS=-pthread
```

Add `TESTS="t05 t11"` to run only some tests. All 19 public tests pass.

- The engine needs C++20 and `-pthread`, because merges read ahead on a background thread.
- `adapter/` is the kit's `ADAPTER` folder. `EnginePlans.h` declares the kit's plan classes and sets `CS764_HAS_HASH_JOIN` to 1, `EnginePlans.cpp` maps them onto the engine, and `PlanTypes.h` is the kit's own file, unchanged.
- `adapter/engine/` is the kit's `ENGINE` folder, with one file including each engine source, so the kit compiles the whole engine against whatever `include/MemHierarchy.h` holds.
- `include/MemHierarchy.h` keeps the macro names and `#pragma once` the kit expects, and the engine takes `MEMORY_SIZE`, `CACHE_SIZE`, and `SSD_PAGE_SIZE` from it, so a test rebuilt with other values runs with them.

## How the Plans Map onto the Engine

| Kit plan | Engine plan |
|---|---|
| `ScanPlan (path)` | Reads the table one row at a time, every column a nullable string named by the header line, with `\N` as NULL |
| `ScanPlan (count, size)` | Generates `count` rows of one string of `size` random lowercase letters, seeded from the execution context |
| `SortPlan (input, keys, PLAIN)` | `rqe::SortPlan (input, key)`, the external merge sort |
| `SortPlan (input, keys, DISTINCT)` | `rqe::SortPlan (input, key, Grouping::distinct ())`, duplicate removal inside the sort |
| `SortPlan (input, keys, COUNT, counted)` | `rqe::SortPlan (input, key, Grouping::aggregate (...))` with `COUNT (*)` for `ALL_ROWS` or `COUNT (column)` otherwise |
| `InStreamPlan (input, keys, DISTINCT or COUNT, counted)` | `rqe::InStreamPlan (input, key, grouping)` over input already sorted on the key |
| `SortPlan` or `InStreamPlan` with `COUNT_DISTINCT` | A distinct `rqe::SortPlan` on the keys and the counted column, then an `rqe::InStreamPlan` counting that column's non-NULL values |
| `MergeJoinPlan (left, right, leftKeys, rightKeys, type)` | `rqe::MergeJoinPlan` in the matching mode: inner, left, right, and full outer, and left and right semi and anti |
| `MergeJoinPlan (left, right, INTERSECT, UNION or DIFFERENCE)` | `rqe::MergeJoinPlan` in `Intersect`, `Union`, or `Except` mode, keyed on every column |
| `FilterPlan (input, column, op, value)` | `rqe::FilterPlan` with an `rqe::Condition`: `compare` for `EQ` to `GE`, `contains` for `CONTAINS`, and `is_null` or its negation for `IS_NULL` and `NOT_NULL` |
| `WitnessPlan (input)` | The engine's input and output witnesses around the operator directly inside it |
| `WritePlan (input, path)` | Passes the rows through and writes them in the kit's result format, creating the file even for no rows |
| `HashJoinPlan (left, right, leftKeys, rightKeys, type)` | `rqe::HashJoinPlan` in the matching join mode on the unsorted inputs, with an unordered join witness |

- Keys are column positions, and every sort, grouping, and join orders its keys ascending with NULLs last, so inputs and outputs always agree. NULLs behave as in SQLite, see [NULL Ordering](../README.md#null-ordering).
- Table values are strings, so numbers sort and compare as strings, which the kit accepts. Counts are integers.
- A filter compares its value as a string, in the order sorts use, and a NULL passes only `IS_NULL`.
- `DISTINCT` keeps each key's first row, which removes duplicate rows when the keys cover every column, as the kit's tests pass them.
- `InStreamPlan` rejects the `PLAIN` mode, and set operations remove duplicates, without the `ALL` variants.
- A query that fails, for example out of memory, still removes its run files and frees its memory, although the kit never deletes an iterator whose `next ()` throws.

## Witnesses

Each `WitnessPlan` is the input witness of the operator above it and the output witness of the operator below it, so one witness can serve both. The output witness checks the operator's result against what its input witness saw and fails the test with an exception naming the failed check. A witness on a scan or a write has no operator to check and passes the rows through. The main README's [Runtime Verification](../README.md#runtime-verification) lists each operator's checks.

With the sort changed to drop its third row, `t02_sort`, `t05_instream_distinct`, and `t09_inner_join` fail on their witnesses rather than on the kit's comparison of results:

```text
FAIL t02_sort                           sort on one column
      exception: Witness input/output multiset verification failed (see out/t02_sort.log)
FAIL t05_instream_distinct              in-stream duplicate removal
      exception: Witness input/output multiset verification failed (see out/t05_instream_distinct.log)
FAIL t09_inner_join                     inner merge join
      exception: Witness input/output multiset verification failed (see out/t09_inner_join.log)
```

## Further Tests

`extended_tests.py`, run with Python 3, adds 55 tests to a copy of the kit, with expected results from SQLite, whose NULL and duplicate semantics the engine follows. Its tables hold up to 100,000 rows of values up to 300 characters, with NULLs, duplicates, spaces, quotes, and backslashes:

```sh
cp -R public_tests_released kit_extended
python3 relational-query-engine/adapter/extended_tests.py kit_extended
cd kit_extended && make test ENGINE=... ADAPTER=... ENGINE_FLAGS="..." ENGINE_LIBS=-pthread   # the same arguments as above
```

- Sorts of 100,000 rows on a long string and on a three-column key, and distinct and counts in Sort and InStream over many duplicates, including `COUNT (column)` with NULLs and `COUNT_DISTINCT`.
- Every join type over 100,000 by 100,000 rows, including right semi and right anti, and union, intersect, and difference over 50,000 rows a side.
- Every join type again as a `HashJoinPlan` over the same tables unsorted, an inner hash join on two columns with duplicates and NULLs, a full outer hash join on mostly NULL keys, a count over a hash join, the two-join query as two hash joins, and a hash join with an empty input.
- Every filter operator, `NE`, `LT`, `LE`, `GT`, `GE`, `CONTAINS`, and `NOT_NULL`, on 100,000 rows.
- Example queries 2, 4, and 6 of the main README built from the kit's plans, query 4 also over the 100,000-row tables.
- A filter and a count over a join's output, empty tables on either side of a join or set operation, and mostly NULL keys in a full outer join, distinct, count, and intersect.

All 74 tests pass with the repository's `MemHierarchy.h`, and rebuilt with `MEMORY_SIZE` of 10 MB, 1 MB, 256 KiB, and 64 KiB, with a `CACHE_SIZE` of 4 KB, and with an `SSD_PAGE_SIZE` of 4 KiB. At 64 KiB the slowest, a count over the hash join of the 100,000-row tables, takes 26 of the kit's 120 seconds, and query 4 over them takes 11.

The 19 public tests also pass at 32, 16, and 8 KiB. At 6 KiB all but the six joins pass, and at 4 KiB, with a short `TMPDIR`, 10 pass: the scans, sorts, in-sort count, set operations, and filters. Below 64 KiB, plans holding several sorts or joins at once run out of memory with `std::bad_alloc`:

- At 32 KiB, 71 pass. Query 4 over the 100,000-row tables, as two merge joins or two hash joins, and a count over a hash join of those tables fail.
- At 16 KiB, 57 pass. The inner and left outer merge joins of 100,000 by 100,000 rows, the plans built on them, every hash join of those tables, and `COUNT_DISTINCT` in InStream also fail.
- At 8 KiB, 38 pass. Most tests on the 100,000-row tables run out of memory or exceed the 120-second limit.

Each run file is charged for its path, so a long temporary directory raises these limits: with a 175-character `TMPDIR` query 4 over 100,000 rows fails at 64 KiB but passes at 256 KiB, and a short `TMPDIR`, such as the default `/tmp` on Linux, avoids this. Sorting 100,000 rows of the generating `ScanPlan` gives exactly their sorted order.

The public and added tests pass on macOS with Apple Clang 21 and on Linux with GCC 14 and GCC 11.
