# Relational Query Engine

A C++20 query execution engine for memory-constrained relational processing. Plans are trees of Volcano-style iterators that share one enforced memory budget, and every operator can run between witnesses that verify its result while the plan executes.

- **Bounded memory:** Every row, buffer, run file, and join group is charged to one budget before it is allocated.
- **External merge sort without cliffs:** Stable with graceful degradation as input outgrows memory, and reports comparison counts against log2(N!).
- **In-sort and in-stream aggregation:** Duplicate removal and `COUNT(*)`, `COUNT`, `SUM`, `MIN`, `MAX`, and `AVG`, inside the sort or over sorted input.
- **Merge-join family:** Inner, outer, semi, and anti joins, and intersection, union, and difference, with SQL NULL semantics.
- **Runtime verification:** Input/output witnesses fail a query whose operator produced a wrong result.

## Quick Start

Requirements: A C++20 compiler, CMake 3.20 or newer, and Make. The engine is developed and tested with Apple Clang 21 and CMake 4 on macOS. Linux and Windows builds are untested.

```sh
make                                      # configure and build (Debug) into build/
make test                                 # run every test suite
./build/Test.exe sort 100000 1048576      # sort 100,000 generated rows in 1 MiB
./build/Test.exe query-4                  # a three-way join over sample data
```

For an optimized build, use `make BUILD_DIR=out/release BUILD_TYPE=Release`. CMake also works directly:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

## Command Reference

### Driver

`build/Test.exe` is the command-line driver.

| Command | Purpose |
|---|---|
| `Test.exe sort ROWS MEMORY_BYTES [DISTRIBUTION] [single\|compound]` | Sort generated rows under a budget and report the sort's measurements |
| `Test.exe sort-sweep MEMORY_BYTES [DISTRIBUTION] [single\|compound] [MAX_ROWS]` | Find the largest in-memory and single-merge inputs and tabulate sorts around both |
| `Test.exe query-1` ... `query-4 [ROWS MEMORY_BYTES]` | Run a join example on sample data, or on generated data under a budget |
| `Test.exe query-5\|query-6 [in-stream\|in-sort] [ROWS MEMORY_BYTES]` | Run a grouping example with the aggregation in a streaming operator or inside the sort |
| `Test.exe file-demo OUTPUT` | Write a small run file, sort it through witnesses, and save the result |
| `Test.exe file-sort INPUT OUTPUT` | Sort a `(key INT64, label STRING)` run file into a new file |
| `Test.exe scan`, `sort`, `witness` | Four-row demonstrations of scanning, the standalone sort, and a witnessed sort |
| `Test.exe --help` | Usage |

- `sort` generates `(key INT64 nullable, seq INT64, payload STRING)` rows, where `seq` is the input position.
- `DISTRIBUTION` is `random` (default), `ascending`, `descending`, `duplicates` (ten key values), `constant`, or `nulls` (every fourth key NULL, sorted last).
- A compound key orders `seq` descending after the key. The driver independently checks key order and, among tied keys, the order stability requires.

Sort, query, and file commands report the sort's measurements. An abridged example from `Test.exe sort 2000 65536`, whose first runs grow from a small spill to full batches:

```text
rows_output=2000
row_comparisons=20830
comparisons_per_log2_factorial=1.09327
log2_input_factorial=19053
in_memory_rows=0
initial_runs=16
initial_run_rows=36,36,72,144,157,157,156,157,157,156,153,153,153,152,151,10
summed_run_rows=2000
summed_run_bytes=166373
intermediate_merges=2
intermediate_fan_ins=5,9
final_fan_in=4
peak_accounted_bytes=59388
bytes_written=366505
PASS: sort
```

- `in_memory_rows` counts rows that were sorted and merged without ever being written.
- Queries report their last sort in detail and count every sort's runs in `all_sorts_initial_runs`.
- `sort-sweep` prints one table row per input size, with runs, rows written, merges, and comparisons per log2(N!).
- Commands exit with 0 on success, 1 on a runtime error, and 2 on invalid arguments.

### Make Targets

| Target | Purpose |
|---|---|
| `make`, `make test` | Build everything. Run every test suite |
| `make test-unit` | Component tests |
| `make test-sort` | Comparator, merge sort, loser tree, Sort, and the sort commands |
| `make test-grouping` | Duplicate removal and grouping in Sort and InStream |
| `make test-join` | MergeJoin joins and set operations |
| `make test-witness` | Witnesses, including rejection of tampered results |
| `make test-boundaries` | Every operator over the boundary-input matrix |
| `make test-queries`, `make test-query-1` ... `test-query-6` | The example queries' tests, together or one at a time |
| `make test-storage`, `make test-driver` | Codec, run files, and result writing. Driver commands and exit codes |
| `make sort-spill`, `make sort-sweep` | Sort 20,000 rows under 64 KiB. Sweep the sort's boundaries at 1 MiB |
| `make query-1` ... `make query-6` | Run each example query on its sample data |
| `make demo-scan`, `demo-sort`, `demo-witness`, `demo-file-sort` | The four-row and file demonstrations |

- `make help` lists all targets.
- `BUILD_DIR`, `BUILD_TYPE`, and `JOBS` select the build directory, configuration, and parallelism.

## Example Queries

The examples run over small sample relations, `students(id, name, year)`, `enrollment(id, no, grade)`, and `courses(no, title)`, which include duplicate and unmatched ids, NULL ids, years, and grades, and an enrollment in an unknown course. They also use `T(A INT64, B STRING)`, which includes NULL values of both columns and a group whose `A` values are all NULL. The driver checks every output row against the expected result. With `ROWS MEMORY_BYTES` the same plans run over generated relations of any size.

| Command | Query | Result on the sample data |
|---|---|---|
| `query-1` | `FROM students s, enrollment e WHERE s.id = e.id` | 9 rows. The two students with id 2 each pair with both id-2 enrollments |
| `query-2` | `... WHERE s.year = 'junior' AND e.grade = 'D' AND s.id = e.id` | 3 rows: Ann 540 D, Bea 764 D, Cy 540 D. Each input is filtered before it is sorted |
| `query-3` | `FROM students s LEFT JOIN enrollment e ON s.id = e.id` | query 1's 9 rows plus Ed, who has no enrollments, padded with NULLs |
| `query-4` | `... courses c WHERE c.no = e.no AND s.id = e.id` | 8 rows with course titles. The enrollment in the unknown course 999 drops out |
| `query-5` | `SELECT B, COUNT(A) FROM T GROUP BY B` | w 3, x 3, y 0, z 1, NULL 2 |
| `query-6` | `SELECT B, COUNT(DISTINCT A) FROM T GROUP BY B` | w 1, x 2, y 0, z 1, NULL 1, as a distinct sort on (B, A) followed by a streaming count |

## Using the Library

Plans are assembled directly in C++. This program sorts two relations on `id` and joins them:

```cpp
#include "rqe/execution/execution_context.hpp"
#include "rqe/operator/merge_join.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"

#include <iostream>
#include <memory>
#include <vector>

int main() {
    using namespace rqe;
    const Schema people{{{"id", DataType::Int64}, {"name", DataType::String}}};
    const Schema orders{{{"id", DataType::Int64}, {"item", DataType::String}}};
    const SortKey by_id{KeyColumn{0}};

    auto left = std::make_unique<SortPlan>(
        std::make_unique<ScanPlan>(people, std::vector<Row>{
          Row{{Value{2}, Value{"Bo"}}},
          Row{{Value{1}, Value{"Al"}}}
        }),
        by_id
    );
    auto right = std::make_unique<SortPlan>(
        std::make_unique<ScanPlan>(orders, std::vector<Row>{
          Row{{Value{1}, Value{"pen"}}},
          Row{{Value{1}, Value{"ink"}}}
        }),
        by_id
    );
    const MergeJoinPlan join{std::move(left), std::move(right), by_id, by_id, MergeJoinMode::Inner};

    ExecutionContext context{ExecutionOptions{.memory_budget_bytes = 1 << 20}};
    auto rows = join.make_iterator(context);
    rows->open();
    Row row;
    while (rows->next(row)) {
        std::cout << std::get<ValueString>(row.value(1).storage()) << " bought "
                  << std::get<ValueString>(row.value(3).storage()) << '\n';
    }
    rows->close();
    std::cout << "peak accounted bytes: " << context.memory().peak_bytes() << '\n';
}
```

After `make`, build it against the static library:

```sh
c++ -std=c++20 -Iinclude join.cpp build/librqe.a -o join && ./join
```

It prints `Al bought pen` and `Al bought ink`, then the peak memory charged to the 1 MiB budget. To verify each operator as it runs, wrap it between witnesses as `examples/query_plans/witnessing.hpp` does with `witnessed_sort` and `witnessed_join`. The example queries in `examples/query_plans/` show complete plans with filters, grouping, and two-level joins.

## Architecture

A `Plan` is an immutable description that creates independent iterators. Each `Iterator` runs `open()`, then `next(row)` until it returns false, then `close()`. It may also implement `release_memory(bytes)` to give back rows it holds between calls. Iterators borrow an `ExecutionContext` that owns the memory budget, execution statistics, and the temporary directory for run files.

The three-way join of `query-4`, without its witnesses:

```text
MergeJoin  e.no = c.no
├── Sort  e.no
│   └── MergeJoin  s.id = e.id
│       ├── Sort  s.id
│       │   └── Scan  students
│       └── Sort  e.id
│           └── Scan  enrollment
└── Sort  c.no
    └── Scan  courses
```

| Operator | Role |
|---|---|
| `Scan` | Rows from memory, a deterministic generator, or a run file |
| `Filter` | Rows satisfying a typed predicate. A NULL comparison never passes |
| `Sort` | Stable internal or external merge sort, optionally removing duplicates or grouping |
| `InStream` | Duplicate removal or grouping over input already sorted on the key |
| `MergeJoin` | Join and set-operation modes over inputs sorted on paired keys |
| `Witness` | Input/output checking of the operator between a pair of witnesses |

Public interfaces live in `include/rqe/`, grouped by layer:

- `data` (values, rows, schemas)
- `execution` (plans, iterators, budgets, statistics)
- `operator`
- `sort`
- `grouping`
- `storage`

## Design Notes

### Memory Accounting

Budgeted allocators charge row and string storage, sort buffers and scratch space, encoded and decoded rows, run-file buffers, an estimate of each open run file's bookkeeping, run descriptors and their paths, loser-tree state, join key groups, and witness state. A request that would exceed the budget fails with `std::bad_alloc` before allocating. Plan and iterator objects, schemas held by operators, and the statistics themselves are not charged, so the budget bounds accounted memory rather than process RSS. The driver caps every budget at `MEMORY_SIZE` from `include/MemHierarchy.h` (100 MB).

An operator that holds rows between calls, such as a finished sort feeding a join, moves them to temporary storage through `release_memory` when a sibling needs the memory, without changing its output. A merge join asks its left input to release whatever it holds beyond half the budget before opening its right input, and a sort short of memory asks its own input to release before it spills.

### External Merge Sort

Sort admits rows while the remaining budget covers the row, sort scratch space, a run writer, and room for the next row. When memory fills, it stably sorts and spills a prefix of the batch, sized to free at least twice what merging that run will cost. Later spills write as many rows as all earlier ones, so runs quickly reach batch size. Because each prefix holds its keys' earliest rows, a run's position in the run list is its tie order, which keeps the sort stable across runs. At the end of input the rows still in memory become the last input of the final merge, after spilling as many of them as earlier runs hold (so a sort far beyond memory keeps none) and as many as the merge's readers need. Data written therefore grows with the excess over memory rather than jumping to the whole input.

Merge planning sizes the fan-in from the largest row seen, not the average, so a planned merge cannot run out of memory partway through. If the runs outnumber the final fan-in, contiguous windows of runs (contiguity preserves stability) merge first, sized so that every later merge uses the full fan-in and chosen to rewrite the fewest bytes. I/O buffers start at a sixteenth of the budget, capped at the 256 KiB SSD transfer size, and shrink toward 16 KiB when that saves a merge pass. The final merge streams from a loser tree directly to the consumer.

### Grouping and Duplicate Removal

Grouping moves rows through three formats:

1. Input rows
2. Intermediate rows holding partial aggregate states (a count, a sum, a `MIN` or `MAX` value, or `AVG`'s sum and count)
3. Output rows

Inside `Sort`, tied keys collapse in memory before any spill, so a grouping whose result fits in memory never writes a run. Spilled runs hold intermediate rows, and merges combine their states. `InStream` holds one group at a time over sorted input and rejects input that goes backwards on its key. Distinct keeps the first row of each key. NULL keys form one group, and `COUNT(A)` ignores NULL values, so a group whose values are all NULL reports zero.

### Merge Join and Set Operations

`MergeJoin` compares the current rows of two inputs sorted on paired keys. Joins use SQL equality, so NULL keys never match and anti joins keep them, as `NOT EXISTS` does. For matching keys the right side's whole key group is buffered and replayed for each left row. A group that outgrows memory moves to a run file. Outer joins pad the missing side with NULLs and make its columns nullable. Set operations use DISTINCT semantics with NULLs treated as equal and require keys covering every column.

### Runtime Verification

A witness pair shares state between the input and the output of one operator. The input witness summarizes what goes in. The output witness checks what comes out and fails the plan at end of input on any mismatch. Fingerprints are FNV-1a hashes, so a mismatch proves an error and a match is strong probabilistic evidence.

| Operator | Output witness checks |
|---|---|
| Sort | Key order and preservation of every input row |
| Distinct, grouping | Strictly increasing keys, equal input and output key sets, per-group `COUNT(*)`, `COUNT`, and integer `SUM`, and `MIN`/`MAX` values that occur in their group |
| Filter | Output equal to the input rows that satisfy the predicate |
| MergeJoin | Joined pairs, including which rows pair with which, unmatched rows, semi and anti rows, and set rows, predicted from both inputs' key groups |

Floating-point `SUM` and `AVG`, and whether `MIN`/`MAX` are the true extremes, are not witnessed. The oracle tests cover them.

### Run Files

Temporary runs use a versioned, schema-checked binary format: a header with the column types, length-prefixed row records with FNV-1a checksums, and a footer with row and byte totals that readers verify at end of file. Readers reject truncation, trailing bytes, and checksum or schema mismatches. Results written by `file-sort` use the same format and are published only after a successful run, never overwriting an existing file.

## Testing

Correctness is checked in three layers. The example queries, the boundary-input matrix, and the driver's sort and query commands run every operator between witnesses. Tests compare results with independent oracles: `std::stable_sort`, maps for groups, nested loops for joins, and set algebra for set operations. Every operator test also requires peak accounted memory to stay within its budget, no memory to remain charged after close, and no run files to remain. Negative tests tamper with operator output (dropping, duplicating, reordering, re-pairing, or forging rows and aggregates) and require each witness to reject it for the stated reason. Others cover malformed run files, failures midway, reopening, and early termination.

The boundary-input matrix (`make test-boundaries`) runs Sort, duplicate removal and grouping in both placements, every join mode, and every set operation over:

- sizes 0, 1, 2, 3, 7, 10, 29, 100, 576, and 1000
- the largest input sorted entirely in memory, plus one row less and one row more (no runs at the fit, a spill just past it)
- the largest input merged in one step and one row more (an intermediate merge just past it)
- random, ascending, descending, duplicate-heavy, constant, and partly NULL keys
- a single-column key and a compound key that mixes ascending NULLs-first and descending NULLs-last columns, with NULLs in both
- join inputs that are empty, single rows, small, at the memory fit, and beyond it

For a sanitizer build:

```sh
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-asan --parallel
ctest --test-dir build-asan --output-on-failure
```

## Troubleshooting

**`ERROR: std::bad_alloc`.** The plan needs more memory than the budget allows. A sort rejects rows too large to guarantee a two-way merge, and plans that keep several sorts open at once, such as joins, need room for each sort's merge buffers and the witnesses' retained rows. Raise `MEMORY_BYTES`. Budgets of a few tens of KiB are the practical floor for multi-join plans.

**`Invalid sort arguments` or `Invalid query arguments` (exit code 2).** A row count or budget is not a decimal number, the budget is 0 or above `MEMORY_SIZE` (100,000,000), or an unknown word was given. The usage text follows the message.

**`In-source builds are not supported`.** Build into a separate directory, for example `cmake -S . -B build`, or use `make`, which builds into `build/`.

**`Result destination already exists`.** `file-sort` and `file-demo` never overwrite. Choose a new output path. Its parent directory must exist, and the filesystem must support hard links, which publish the finished file.

**`rqe-*.run` files left in the temporary directory.** Runs are deleted when their sort closes, fails, or is destroyed, but a process killed mid-sort cannot clean up. Delete them by hand. Runs go to the platform temporary directory, so set `TMPDIR` to place them on another disk.

**`Witness ...` errors.** An operator produced a result inconsistent with its input, and the message names the failed check, such as out-of-order rows, a repeated key, a multiset mismatch, or aggregate values that do not match. This indicates a defect or a corrupted input file. Report it with the command that produced it.

**`MergeJoin left input is not sorted on its key` or `InStream input is not sorted on its key`.** A plan assembled in C++ fed unsorted input. Sort each input on the same key, with the same directions and NULL order, first.

**`Run file: ...` errors.** A run or input file was truncated, modified while in use, or not written by this engine. The message names the check, such as a checksum mismatch, a truncated record, or mismatched footer totals. Do not clean the temporary directory while queries run, and give `file-sort` only files the engine wrote.

**`Aggregate integer overflow`.** An integer `COUNT` or `SUM` left the 64-bit range. The engine reports it rather than wrapping.

**Slow tests.** The boundary-input matrix is the longest suite, especially under sanitizers. Run the other suites by label, for example `make test-sort`.

## Status and Roadmap

**Implemented**: Everything described above, including:

- Stable internal and external merge sort with graceful degradation and comparison and run-size reporting
- Duplicate removal and the six aggregates both inside Sort and in InStream
- All eight join modes and the three set operations
- Witnesses for every operator
- The six example queries

**Partial**:

- Memory release moves the rows an operator holds, but not a running merge's buffers, so very small budgets can still fail in multi-sort plans.
- Witnesses are probabilistic, and floating-point aggregates and `MIN`/`MAX` extremes rely on the oracle tests.
- Set operations implement DISTINCT semantics only. The ALL variants are not available.
- `Filter` predicates are typed C++ functions with column-equals-literal provided. There is no general expression language yet.

**Planned**:

- asynchronous read-ahead with forecasting for merge inputs
- offset-value coding for cheaper key comparisons
- cache-sized runs merged into memory-sized runs
- adaptive sorting that exploits pre-sorted input
- hash join as an alternative to merge join
- merge sorting across memory, SSD, and HDD tiers
- general predicates and projection, and CSV import and export
- a catalog with durable tables and `INSERT`, `UPDATE`, and `DELETE`
- a SQL parser, planner, and optimizer producing these same physical plans

## Configuration

- `include/MemHierarchy.h` defines the modeled hierarchy: A 1 MB cache, 100 MB of memory (`MEMORY_SIZE`), and SSD and HDD latency and bandwidth, with transfer sizes of 256 KiB for SSD and 4 MiB for HDD chosen to keep latency near 7% and 11% of each transfer. These parameters do not yet enable automatic storage tiers.
- `include/rqe/config/execution_defaults.hpp` sets the 64 MiB default for contexts created through the C++ API. Budgets can also be set per `ExecutionContext`.

## Project Layout

```text
include/rqe/            Public interfaces
src/                    Implementations
examples/query_plans/   Example plan builders and their relations
tests/unit/             Component tests
tests/plans/            One test file per example query
tests/integration/      The boundary-input matrix over every operator
tests/cmake/            Driver command tests
tests/common/           Test support, including seeded synthetic scans
cmake/                  Build configuration
Test.cpp                Command-line driver
```

## References

- G. Graefe. Volcano: An Extensible and Parallel Query Evaluation System. IEEE Transactions on Knowledge and Data Engineering 6(1), 1994.
- G. Graefe. Implementing Sorting in Database Systems. ACM Computing Surveys 38(3), 2006.
- D. E. Knuth. The Art of Computer Programming, Volume 3: Sorting and Searching, 2nd edition. Addison-Wesley, 1998.

## License

Released under the MIT License. See [LICENSE](LICENSE).
