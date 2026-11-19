# Test Kit Adapter

This folder runs the public test kit, and any test built the same way, against the engine. The kit builds each query from fixed plan classes (`ScanPlan`, `SortPlan`, `InStreamPlan`, `MergeJoinPlan`, `FilterPlan`, `WitnessPlan`, `WritePlan`) with its own interface, where `Plan::init ()` returns an iterator whose `next ()` returns a `Record *`. The adapter gives the kit those classes. Each one only records its arguments, and `init ()` turns the tree the test built into the engine's own plan, with the engine's witnesses where the test placed `WitnessPlan`, and runs it. Every row comes from the engine's operators. The adapter itself only reads the kit's tables and writes its result files.

## Running the Kit

The engine needs C++20 and links with `-pthread`, because merges read ahead on a background thread. With the kit and this repository side by side, in paths without spaces:

```sh
cd public_tests_released
make test ENGINE=../relational-query-engine/adapter/engine ADAPTER=../relational-query-engine/adapter \
  ENGINE_FLAGS="-std=c++20 -I../relational-query-engine/include -I../relational-query-engine/examples/query_plans" \
  ENGINE_LIBS=-pthread
```

Add `TESTS="t05 t11"` to run only some tests. All 19 public tests pass.

- `adapter/` is the kit's `ADAPTER` folder: `EnginePlans.h` declares the kit's plan classes, `EnginePlans.cpp` maps them onto the engine, and `PlanTypes.h` is the kit's own file, unchanged.
- `adapter/engine/` is the kit's `ENGINE` folder. It holds one file per engine source, each including that source, so the kit compiles the whole engine itself, against whatever `include/MemHierarchy.h` holds.
- `include/MemHierarchy.h` keeps the macro names and the `#pragma once` the kit expects, and the engine takes `MEMORY_SIZE` and `CACHE_SIZE` from it, so a test rebuilt with other values runs with them.

## How the Plans Map onto the Engine

| Kit plan | Engine plan |
|---|---|
| `ScanPlan (path)` | Reads the table one row at a time, every column a nullable string named by the header line, with `\N` as NULL |
| `ScanPlan (count, size)` | Generates `count` rows of one string of `size` random lowercase letters, seeded from the execution context |
| `SortPlan (input, keys, PLAIN)` | `rqe::SortPlan (input, key)`, the external merge sort |
| `SortPlan (input, keys, DISTINCT)` | `rqe::SortPlan (input, key, Grouping::distinct ())`, duplicate removal inside the sort |
| `SortPlan (input, keys, COUNT, counted)` | `rqe::SortPlan (input, key, Grouping::aggregate (...))` with `COUNT (*)` for `ALL_ROWS` or `COUNT (column)` otherwise |
| `InStreamPlan (input, keys, DISTINCT or COUNT, counted)` | `rqe::InStreamPlan (input, key, grouping)` over input already sorted on the key |
| `SortPlan` or `InStreamPlan` with `COUNT_DISTINCT` | Two operators: a distinct `rqe::SortPlan` on the keys and the counted column, then an `rqe::InStreamPlan` counting that column's non-NULL values |
| `MergeJoinPlan (left, right, leftKeys, rightKeys, type)` | `rqe::MergeJoinPlan` in the matching mode: inner, left, right, and full outer, and left and right semi and anti |
| `MergeJoinPlan (left, right, INTERSECT, UNION or DIFFERENCE)` | `rqe::MergeJoinPlan` in `Intersect`, `Union`, or `Except` mode, keyed on every column |
| `FilterPlan (input, column, op, value)` | `rqe::FilterPlan` with an `rqe::Condition`: `compare` for `EQ` to `GE`, `contains` for `CONTAINS`, and `is_null` or its negation for `IS_NULL` and `NOT_NULL` |
| `WitnessPlan (input)` | The engine's input and output witnesses around the operator directly inside it |
| `WritePlan (input, path)` | Passes the rows through and writes them in the kit's result format, creating the file even for no rows |
| `HashJoinPlan` | Not implemented, so the test reports it as unsupported |

- Keys are column positions, and every sort, grouping, and join orders its keys ascending with NULLs last, so their inputs and outputs always agree. NULL keys never match in a join and are equal in duplicate removal, grouping, and set operations, as in SQLite. `COUNT (column)` skips NULL values, and a group whose values are all NULL counts zero.
- Table values are strings, so a column of numbers sorts and compares as strings, which the kit accepts. Counts are integers.
- A filter compares its value as the column's type, with the column ordering the sort uses, and a NULL passes only `IS_NULL`.
- `DISTINCT` keeps the first row of each key, which removes duplicate rows when the keys cover every column, as the kit's tests pass them.
- `InStreamPlan` takes no `PLAIN` mode and rejects one.
- Set operations remove duplicates. Their `ALL` variants are not implemented.

## Witnesses

Every operator a test wraps in `WitnessPlan` runs between the engine's input and output witnesses, which share state. The input witness summarizes the rows going in, and the output witness checks the operator's result against that summary when the result ends, failing the test with an exception that names the failed check. The witness directly inside an operator is that operator's input witness, and the one directly above it is its output witness, so one `WitnessPlan` can serve as the output witness of the operator below it and the input witness of the operator above it. A witness on a scan or on a write has no operator to check and passes the rows through.

| Operator | What its witnesses check |
|---|---|
| Sort | Key order and that the output holds exactly the input rows |
| Distinct and counts inside Sort | Strictly increasing keys, row counts reconciled with the input, and kept rows that occur in the input |
| Distinct and counts in InStream | The same, and each group exactly against its input rows |
| Filter | That the output is exactly the input rows that satisfy the condition |
| MergeJoin | Every joined pair, unmatched row, semi and anti row, and set row, predicted from both inputs' key groups |

The main [README](../README.md#runtime-verification) describes the checks in full.

With the sort changed to drop its third row, `t02_sort`, `t05_instream_distinct`, and `t09_inner_join` fail on their witnesses rather than on the kit's comparison of results:

```text
FAIL t02_sort                           sort on one column
      exception: Witness input/output multiset verification failed (see out/t02_sort.log)
FAIL t05_instream_distinct              in-stream duplicate removal
      exception: Witness input/output multiset verification failed (see out/t05_instream_distinct.log)
FAIL t09_inner_join                     inner merge join
      exception: Witness input/output multiset verification failed (see out/t09_inner_join.log)
```

The engine's own tests tamper with every operator's output in the same way, dropping, duplicating, reordering, re-pairing, or forging rows and counts, and require each witness to reject it.

## Further Tests

`extended_tests.py` adds 42 tests to a copy of the kit, with expected results computed by SQLite, whose NULL and duplicate semantics the engine follows. Its tables hold up to 100,000 rows of values up to 300 characters, with NULLs, duplicates, spaces, quotes, and backslashes:

```sh
cp -R public_tests_released kit_extended
python3 relational-query-engine/adapter/extended_tests.py kit_extended
cd kit_extended && make test ENGINE=... ADAPTER=... ENGINE_FLAGS="..." ENGINE_LIBS=-pthread   # as above
```

- Sorts of 100,000 rows on a long string and on a three-column key, and distinct and counts inside Sort and in InStream over many duplicates, including `COUNT (column)` with NULL keys and values and `COUNT_DISTINCT`.
- Every join type over 100,000 by 100,000 rows, including right semi and right anti, and union, intersect, and difference over 50,000 rows a side.
- Every filter operator, `NE`, `LT`, `LE`, `GT`, `GE`, `CONTAINS`, and `NOT_NULL`, on 100,000 rows.
- Example queries 2, 4, and 6 of the main README built from the kit's plans: filters before a join, two merge joins with a sort between them, and a count of distinct values as a distinct Sort feeding an InStream count. Query 4 also runs over the 100,000-row tables.
- A filter and a count over a join's output, tables with no rows on either side of a join or set operation, and keys that are mostly NULL in a full outer join, distinct, count, and intersect.

All 61 tests pass with the repository's `MemHierarchy.h`, and again rebuilt with `MEMORY_SIZE` of 10 MB, 1 MB, 256 KiB, and 64 KiB and with a `CACHE_SIZE` of 4 KB. At 64 KiB the slowest, query 4 over 100,000 rows, takes 18 seconds against the kit's limit of 120. Below that, plans that hold several sorts at once run out of memory, as the main README's troubleshooting notes: at 32 KiB query 4 over 100,000 rows fails, and at 16 KiB so do the inner and outer joins of 100,000 by 100,000 rows, the plans built on them, and `COUNT_DISTINCT` in InStream, each with `std::bad_alloc`. Each run file is also charged for its path, so a long temporary directory lowers these limits: with a 175-character `TMPDIR`, query 4 over 100,000 rows already fails at 64 KiB, while all 61 tests still pass at 256 KiB. A short `TMPDIR`, such as the default `/tmp` on Linux, avoids this. Sorting 100,000 rows of the generating `ScanPlan` gives exactly the sorted order of the rows it generates.

The public tests and the added ones pass on macOS with Apple Clang 21 and on Linux with GCC 14 and GCC 11, the kit compiling the engine with the flags above.
