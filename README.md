# Relational Query Engine

A C++20 query execution engine for memory-constrained relational processing. Plans are trees of Volcano-style iterators that share one enforced memory budget, and every operator can run between witnesses that verify its result while the plan executes.

- **Bounded memory:** Rows, buffers, run files, join groups, and witness state are charged to one budget before they are allocated.
- **External merge sort without cliffs:** Stable with graceful degradation as input outgrows memory, adaptive to input already in key order, and reports comparison counts against log2(N!).
- **In-sort and in-stream aggregation:** Duplicate removal and `COUNT(*)`, `COUNT`, `SUM`, `MIN`, `MAX`, and `AVG`, inside the sort or over sorted input.
- **Merge-join family:** Inner, outer, semi, and anti joins, and intersection, union, and difference, with SQL NULL semantics.
- **Runtime verification:** Input/output witnesses check each operator's result while the plan runs and fail the query on a mismatch.
- **Your own data:** CSV input and output, typed WHERE conditions, projection, and a `run` command that chains them with any operator.

## Quick Start

Requirements: A C++20 compiler, CMake 3.20 or newer, and Make. The engine is developed with Apple Clang 21 and CMake 4 on macOS and tested on Linux with GCC 11 through 14 and CMake 3.22 through 3.31. Windows builds are untested.

```sh
make                                      # configure and build (Debug) into build/
make test                                 # run every test suite
./build/Test.exe sort 100000 1048576      # sort 100,000 generated rows in 1 MiB
./build/Test.exe query-4                  # a three-way join over sample data
make demo-run                             # group a CSV file by department
```

`make` also links the driver into the source directory, so `./Test.exe` runs the build that `make` made last.

For an optimized build, use `make BUILD_DIR=out/release BUILD_TYPE=Release`. Use it for large sorts and sweeps, which run several times slower in Debug. CMake also works directly:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

## Command Reference

### Driver

`build/Test.exe` is the command-line driver, which `make` also links as `./Test.exe`.

| Command | Purpose |
|---|---|
| `Test.exe sort ROWS MEMORY_BYTES [DISTRIBUTION] [single\|compound] [uncoded] [uncached] [synchronous] [ssd\|hdd]` | Sort generated rows under a budget and report the sort's measurements |
| `Test.exe sort-sweep MEMORY_BYTES [DISTRIBUTION] [single\|compound] [uncoded] [uncached] [synchronous] [ssd\|hdd] [MAX_ROWS]` | Find the largest in-memory and single-merge inputs and tabulate sorts around both |
| `Test.exe sort-bench ROWS MEMORY_BYTES [DISTRIBUTION] [single\|compound] [uncoded]` | Time the same sort with and without cache-sized runs, after a witnessed sort of each |
| `Test.exe read-ahead-bench ROWS MEMORY_BYTES [DISTRIBUTION] [single\|compound] [uncoded] [uncached] [ssd\|hdd]` | Time the same sort with and without merge read-ahead, after a witnessed sort of each that must compare, read, and write alike |
| `Test.exe run --input FILE --schema SPEC [options]` | Run a filter, sort, distinct, grouping, join, or projection over CSV or run files (see below) |
| `Test.exe query-1` ... `query-4 [ROWS MEMORY_BYTES]` | Run a join example on sample data, or on generated data under a budget |
| `Test.exe query-5\|query-6 [in-stream\|in-sort] [ROWS MEMORY_BYTES]` | Run a grouping example with the aggregation in a streaming operator or inside the sort |
| `Test.exe file-demo OUTPUT` | Write a small run file, sort it through witnesses, and save the result |
| `Test.exe file-sort INPUT OUTPUT` | Sort a `(key INT64, label STRING)` run file into a new file |
| `Test.exe scan`, `sort`, `witness` | Twenty-row demonstrations of scanning, the standalone sort, and a witnessed sort. Tied keys carry labels such as `one-first` and `one-second`, so the output shows that ties keep their input order |
| `Test.exe --help` | Usage |

- `sort` generates `(key INT64 nullable, seq INT64, payload STRING)` rows, where `seq` is the input position.
- `DISTRIBUTION` is `random` (default), `ascending`, `descending`, `duplicates` (ten key values), `constant`, or `nulls` (every fourth key NULL, sorted last).
- A compound key orders `seq` descending after the key. The driver independently checks key order and, among tied keys, the order stability requires.
- `uncoded` sorts without offset-value coding, `uncached` without cache-sized runs, and `synchronous` without merge read-ahead, for comparison.
- `ssd` or `hdd` makes every run file transfer take as long as that device in `include/MemHierarchy.h` would, its latency plus the transfer's size over its bandwidth, one transfer at a time. The files still go to the real temporary directory.

Sort, query, and file commands report the sort's measurements. An abridged example from `Test.exe sort 2000 65536`, whose first runs grow from a small spill to full batches:

```text
rows_output=2000
row_comparisons=20938
comparisons_per_log2_factorial=1.09894
log2_input_factorial=19053
in_memory_rows=0
initial_runs=16
initial_run_rows=36,36,72,144,155,155,155,156,155,154,152,151,151,151,149,28
summed_run_rows=2000
summed_run_bytes=166373
intermediate_merges=2
intermediate_fan_ins=5,9
final_fan_in=4
chained_runs=0
peak_accounted_bytes=59771
bytes_written=366750
PASS: sort
```

- `row_comparisons` counts every comparison of two rows, `key_column_comparisons` the key columns those comparisons read, and `offset_decided_comparisons` the row comparisons that offset-value codes settled without reading any key column.
- `in_memory_rows` counts rows that were sorted and merged without ever being written.
- `cache_runs` counts the cache-sized runs that in-memory sorts formed and merged at once.
- `read_ahead_buffers` counts the spare buffers a merge read ahead into, `demand_blocks` the blocks its inputs read when they needed them, `prefetched_blocks` the blocks read ahead before that, and `forecast_comparisons` the key comparisons that chose which input to read ahead for, which `row_comparisons` leaves out. `merge_buffer_bytes` is each merge input's buffer, smaller with read-ahead because the spares share the same memory.
- `chained_runs` counts runs the final merge read straight after another run, because their keys already followed in order, and `final_fan_in` counts such a chain as one input.
- Queries report their last sort in detail and count every sort's runs in `all_sorts_initial_runs`.
- `sort-sweep` prints one table row per input size, with runs, rows written, merges, and comparisons per log2(N!).
- `sort-sweep` searches for each boundary with unwitnessed sorts and witnesses every table row. A boundary beyond `MAX_ROWS` (default 200,000) is reported as `at least MAX_ROWS`, and its neighboring rows are left out of the table.
- Reports are colored when written to a terminal. Set `NO_COLOR` to turn color off. Pipes and files never receive color codes.
- Commands exit with 0 on success, 1 on a runtime error, and 2 on invalid arguments.

### Running on Your Own Data

`run` reads a CSV file (`.csv`, or tab-separated `.tsv`) or a run file under a declared schema, applies the steps you ask for, and writes CSV to standard output:

```sh
./build/Test.exe run --input examples/data/employees.csv \
  --schema "id:int64,name:string,dept:string?,salary:double?" \
  --where "salary >= 80 and dept <> 'hr'" --sort "salary desc" --select "name, salary"

./build/Test.exe run --input examples/data/employees.csv \
  --schema "id:int64,name:string,dept:string?,salary:double?" \
  --join examples/data/departments.csv --join-schema "dept:string,floor:int64" \
  --on "dept = dept" --mode left --select "name, left.dept, floor"
```

| Option | Meaning |
|---|---|
| `--input FILE`, `--schema SPEC` | The input and its columns as `name:type`, with `int64`, `double`, `boolean`, or `string`, and a trailing `?` for a nullable column |
| `--where CONDITION` | Keep rows for which the condition is true, using `=`, `!=`, `<>`, `<`, `<=`, `>`, `>=`, `IS [NOT] NULL`, `AND`, `OR`, `NOT`, and parentheses |
| `--sort KEYS` | Sort on columns, each optionally `asc` or `desc` and `nulls first` or `nulls last` |
| `--distinct [KEYS]` | Keep the first row of each key, or of each distinct row when no key is given |
| `--group KEYS --agg AGGREGATES` | Group with `count(*)`, `count`, `sum`, `min`, `max`, and `avg`, each optionally `as name` |
| `--join FILE --join-schema SPEC --on PAIRS --mode MODE` | Merge join on `left = right` pairs, where `MODE` is `inner` (default), `left`, `right`, `full`, `left-semi`, `right-semi`, `left-anti`, or `right-anti` |
| `--join FILE --join-schema SPEC --mode intersect\|union\|except` | Set operation over every column of two inputs with the same column types |
| `--in-stream` | Remove duplicates or group in a streaming operator after a sort, instead of inside the sort |
| `--select COLUMNS` | Keep and reorder columns. After a join, `left.name` and `right.name` pick a side |
| `--output FILE` | Write a new `.csv`, `.tsv`, or run file instead of printing |
| `--memory BYTES`, `--stats` | Set the budget, and print the measurements to standard error |
| `--no-header`, `--no-witness` | CSV files without a header line, and running without witnesses |
| `--no-offset-coding` | Sort without offset-value coding, which changes only the comparison counts and peak memory |
| `--no-cache-runs` | Sort each in-memory batch whole instead of as cache-sized runs, which changes only the comparison counts, peak memory, and time |
| `--no-read-ahead` | Merge runs reading each block only when it is needed, which changes only the merge buffers' size, time, and peak memory, which read-ahead never raises |

Every step runs between witnesses unless `--no-witness` is given. In CSV, an empty unquoted field is NULL and `""` is an empty string. Argument and condition errors exit with 2 before anything runs, and a failure while running, such as a malformed record, exits with 1 after the rows printed so far.

### Make Targets

| Target | Purpose |
|---|---|
| `make`, `make test` | Build everything and link the driver as `./Test.exe`. Run every test suite |
| `make clean` | Remove every CMake build directory (`build`, `build-*`, `cmake-build-*`, `out/*`, and `BUILD_DIR`) and the `./Test.exe` link, then configure `BUILD_DIR` again without compiling, so `compile_commands.json` stays current for editors |
| `make test-unit` | Component tests |
| `make test-sort` | Comparator, merge sort, loser tree, Sort, and the sort commands |
| `make test-grouping` | Duplicate removal and grouping in Sort and InStream |
| `make test-join` | MergeJoin joins and set operations |
| `make test-witness` | Witnesses, including rejection of tampered results |
| `make test-boundaries` | Every operator over the boundary-input matrix |
| `make test-queries`, `make test-query-1` ... `test-query-6` | The example queries' tests, together or one at a time |
| `make test-storage`, `make test-driver` | Codec, run files, and result writing. Driver commands, exit codes, and the feature targets below |
| `make sort-in-memory` | Sort 1,000 rows at the full budget, entirely in memory |
| `make sort-spill`, `make sort-sweep` | Sort 20,000 rows under 64 KiB. Sweep the sort's boundaries at 1 MiB |
| `make sort-sweep-full` | Sweep at the full 100 MB budget up to 700,000 rows. Run it with `BUILD_DIR=out/release BUILD_TYPE=Release`, about 15 seconds |
| `make sort-distributions` | Sort 50,000 rows in 1 MiB for each key distribution, with a compound key. Ascending, descending, and constant keys show adaptive sorting: `chained_runs` above zero and one final merge input |
| `make sort-cache` | Time 200,000 rows sorted in memory with and without cache-sized runs. Use a Release build, since Debug timings say little |
| `make sort-read-ahead` | Time 300,000 rows with a compound key in 2 MB with and without merge read-ahead, with run files on the modeled SSD. Use a Release build, about 20 seconds |
| `make sort-coding` | Sort 50,000 duplicate-heavy rows in 1 MiB with a compound key, with and without offset-value coding, which reads fewer key columns for the same comparisons and bytes written |
| `make query-1` ... `make query-6` | Run each example query on its sample data |
| `make queries-spill` | Run every example query on generated data under budgets small enough that every sort spills |
| `make demo-run` | Group the example employees CSV by department |
| `make demo-joins` | Run all eight join modes over the example employees and departments |
| `make demo-set-ops` | Run intersect, union, and except over `examples/data/offices_2025.csv` and `offices_2026.csv` |
| `make demo-scan`, `demo-sort`, `demo-witness`, `demo-file-sort` | The twenty-row and file demonstrations |

- `make help` lists all targets.
- `BUILD_DIR`, `BUILD_TYPE`, and `JOBS` select the build directory, configuration, and parallelism, and `DRIVER_LINK` names the driver link.

### Test Kit Adapter

`adapter/` runs a test kit that builds every query from fixed plan classes (`ScanPlan`, `SortPlan`, `InStreamPlan`, `MergeJoinPlan`, `FilterPlan`, `WitnessPlan`, and `WritePlan`, each with `init ()` and a `next ()` that returns a `Record *`) against this engine. [adapter/README.md](adapter/README.md) maps each of those plans onto the engine's operators, gives the command that runs the kit, and lists the tests the engine passes.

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

It prints `Al bought pen` and `Al bought ink`, then the peak memory charged to the 1 MiB budget. To verify each operator as it runs, wrap it between witnesses as `examples/query_plans/witnessing.hpp` does with `witnessed_sort`, `witnessed_in_sort`, `witnessed_in_stream`, and `witnessed_join`. The example queries in `examples/query_plans/` show complete plans with filters, grouping, and two-level joins.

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
| `Scan` | Rows from memory, a deterministic generator, a run file, or a CSV file |
| `Filter` | Rows for which a condition is true. A NULL comparison is unknown and never passes |
| `Project` | Chosen columns of each row in a given order |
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

Budgeted allocators charge row and string storage, sort buffers and scratch space, encoded and decoded rows, run-file and CSV buffers, CSV field lists, an estimate of each open run file's bookkeeping, run descriptors and their paths, loser-tree state, read-ahead's spare buffers and bookkeeping, join key groups, and witness state. Run and CSV files bypass the C library's stream buffers, which would sit outside the budget. A request that would exceed the budget fails with `std::bad_alloc` before allocating. Plan and iterator objects, schemas held by operators, error messages, the standard output stream's own buffer, the read-ahead thread's stack, and the statistics themselves are not charged, so the budget bounds accounted memory rather than process RSS. The driver caps every budget at `MEMORY_SIZE` from `include/MemHierarchy.h` (100 MB).

An operator that holds rows between calls, such as a finished sort feeding a join, moves them to temporary storage through `release_memory` when a sibling needs the memory, without changing its output. It returns the net bytes freed after the small bookkeeping each new run keeps, and it writes no run that would free less than twice that bookkeeping. A merge join asks its left input to release whatever it holds beyond half the budget before opening its right input, and a sort short of memory asks its own input to release before it spills.

### External Merge Sort

Sort admits rows while the remaining budget covers the row, sort scratch space, a run writer, and room for the next row. When memory fills, it stably sorts and spills a prefix of the batch, sized to free at least twice what merging that run will cost. Later spills write as many rows as all earlier ones, so runs quickly reach batch size. Because each prefix holds its keys' earliest rows, a run's position in the run list is its tie order, which keeps the sort stable across runs. At the end of input the rows still in memory become the last input of the final merge, after spilling as many of them as earlier runs hold (so a sort far beyond memory keeps none) and as many as the merge's readers need. Data written therefore grows with the excess over memory rather than jumping to the whole input.

Merge planning sizes the fan-in from the largest row seen, not the average, so a merge's readers fit the memory it planned for even when row sizes vary. Fan-in is also capped at a quarter of the process's open-file limit, less a reserve of sixteen and read when each sort opens, so several sorts can merge at once without running out of descriptors, and further merge passes cover the rest. Resident rows open no file and do not count. Each run descriptor is charged for its full path, so at budgets of a few tens of KiB a long temporary directory path leaves room for fewer runs before early merging starts and raises the bytes written. Each early merge takes the contiguous window that rewrites the fewest bytes per run it removes, so similar small runs merge first and a large run is rewritten only when that is cheapest. With `Test.exe sort 100000 65536`, which writes over 700 runs where descriptors allow a few dozen, the sort takes 1.07 to 1.13 times log2(N!) comparisons and writes 40 to 47 MB, across 19 temporary directory path lengths from 6 to 150 characters. Paths of 185 to 320 characters raise the writes to 48 to 56 MB. Always merging down by a fixed width rewrote the newest merged run every time, and took 1.59 to 2.15 times and 61 to 92 MB, depending on the temporary directory's path length, which sets how many descriptors fit. If the runs outnumber the final fan-in, contiguous windows of runs (contiguity preserves stability) merge first, sized so that every later merge uses the full fan-in and chosen to rewrite the fewest bytes. I/O buffers start at a sixteenth of the budget, capped at the 256 KiB SSD transfer size, and shrink toward 16 KiB when that saves a merge pass. The final merge streams from a loser tree directly to the consumer, and every merge reads its runs ahead as [Read-Ahead and Forecasting](#read-ahead-and-forecasting) describes.

### Adaptive Sorting

Input that arrives in key order, rising or falling, costs little at both levels. Before sorting a batch, the in-memory sort scans it for ordered stretches and reverses the falling ones in place, first each group of equal keys and then the whole stretch, so ties keep their input order. If it finds at most one per 64 rows (at least 2 and at most 64), it merges neighboring stretches instead of sorting from scratch, so a batch whose keys never fall, or never rise, takes one comparison per row, ties included. Otherwise the scan stops as soon as the stretches outnumber that limit, which on random keys costs about two comparisons per stretch, and the ordinary merge sort runs.

Each new run is compared with the run before it. A run whose first key is at or above the previous run's last key, or whose last key is strictly below the previous run's first key, extends that run's chain, and a chain keeps one direction. The final merge reads a chain as one input, run after run, in run order when it rises and in reverse when it falls, so its runs are never merged with each other. The strict test for falling chains means equal keys never sit in two runs read out of input order. At the end of input, rows still in memory spill as usual, as many as the runs already hold, so siblings keep their memory, and those that remain join a chain they continue. When they belong before a falling chain, the largest of them spill first, with every row tied to the cut, so the rest still continue it. Distinct and grouping inside Sort spill from whichever end of their sorted batch continues the chain.

Chaining keeps only the key columns of the newest run's first and last rows. It stops for the rest of a sort when four such copies would take more than an eighth of the budget, when sixteen of the widest rows no longer fit in memory, or when memory runs short: before an input row would be rejected, and before growing the run list or copying keys would leave a spill without room. Admission reserves nothing for chaining, so until its first spill a sort uses memory exactly as it would without chaining, and the final merge frees the kept keys before planning its memory. Sorts with very wide keys or rows therefore run as they would without chaining.

While run descriptors fit in their eighth of the budget, presorted input beyond memory therefore needs no intermediate merge and a final merge of one input. With `Test.exe sort 200000 1048576 ascending`, the sort takes 200,000 comparisons, needs no merge pass, and writes 19.8 MB, where the same engine without adaptive sorting takes 2,221,919 comparisons, one merge pass, and 32.6 MB. Random keys pay 0.2% more comparisons for the scans. A merge of a contiguous window inside one chain keeps the chain whole and copies its runs back to back through one reader, without comparisons. When chains outnumber the final fan-in they are dropped and the runs merge as usual. Run descriptors still share an eighth of the budget, so at budgets of a few tens of KiB a long presorted input reaches that limit and its runs merge early, which rewrites them but costs no comparisons.

### Offset-Value Coding

Sort keeps an offset for each row: the first key column where the row differs from the row before it in sorted order, or the key's column count when the two keys are equal. Two rows coded against the same earlier row compare by their offsets alone when the offsets differ, because the row with the larger offset agrees with that earlier row for longer and so sorts first. When both offsets equal the column count, both keys equal that row's, and the rows tie. Only rows with equal offsets below the column count read key columns, and only from that column on. Either way the comparison yields the loser's offset against the winner, so the codes stay current at no extra cost.

The in-memory merge sort produces offsets as it merges, and its scan for ordered stretches records each neighbor's first difference. Spilled runs store each row's offset in the top byte of its record's length word, so merges read offsets back without comparing. The loser tree keeps every loser on the winner's path coded against that winner, so when keys share leading columns most matches settle without reading a key column. A chain's runs carry the offset of the comparison that linked them, and early merges write the merged order's offsets into the new run. Distinct and grouping inside Sort find equal keys from offsets too: a row whose offset is the column count ties with the row before it, so collapsing a batch and combining across merges compare nothing.

Row comparisons are still counted one per match, so `offset_decided_comparisons` and the drop in `key_column_comparisons` show the saving. Offsets take one byte per row, with as much again as scratch while a batch sorts, and only from memory free at that moment, and they last only until the batch's runs are written. Every spill and merge decision reads memory as if the offsets were not held, and the offsets give way before any allocation that needs their bytes, so a sort spills, merges, and writes exactly as it would without coding. Rows that stay in memory join the final merge without offsets, because the merge stays open while consumers and siblings use memory. Keys of 255 or more columns sort without coding, and `--no-offset-coding` or the driver's `uncoded` option turns it off.

### Cache-Sized Runs

A batch larger than the processor cache, `CACHE_SIZE` in `include/MemHierarchy.h` (1 MB), is sorted as runs of about that size, each sorted on its own while it stays in the cache, and then merged all at once through a tree of losers that keeps the offset-value codes. That replaces the merge sort's passes over the whole batch beyond the cache with a single pass. Ties go to the earlier run, so the sort stays stable. Each run holds as many rows as fit in the cache at the batch's average held bytes per row. The merge's bookkeeping, a few words per run, is charged to the budget only when it fits, and otherwise the batch sorts whole, so spills, merges, and output are identical with and without cache-sized runs and the peak memory rises by at most that bookkeeping. Batches that fit in the cache, which includes every sort at budgets under about 1 MB, and input the scan finds already in order sort as before. `--no-cache-runs` or the driver's `uncached` option turns them off.

### Read-Ahead and Forecasting

A merge reads each input's run file one block at a time into that input's buffer. With read-ahead, a background thread reads an input's next block into a spare buffer before the input needs it, and when the input's buffer runs out the two buffers swap. Spares go to inputs by forecasting. An input's buffer runs out just after its last whole row leaves the merge, and rows leave in key order, so the input whose last buffered row has the smallest key needs a block first, with ties going to the earlier input as in the merge itself. Forecasts compare the key fields of those rows in place, without decoding them, and are counted apart from the merge's own comparisons. Each time an input takes a block, the freed spare goes to the input forecast to run out next among those not already waiting for one, so while every input is still open each block after a run's first is read ahead.

The spares come out of the memory the merge planned for its inputs' buffers. The planned buffers become one smaller buffer per input plus up to four spares, never more than the inputs, after the spares' allocation headers and read-ahead's bookkeeping are taken out. Fan-in, runs, comparisons, and bytes written are therefore identical to reading on demand, as are bytes read unless a consumer stops early, and peak memory can only fall. A merge whose smaller buffers would fall below 4 KiB reads on demand, as every merge does at a 64 KiB budget. When an input ends, reading on demand would free its buffer, so read-ahead frees the spares that the remaining inputs' share of the plan no longer pays for, each as soon as no block is being read into it.

The background thread reads queued blocks one at a time, and it touches a spare buffer and its input's file only while that block is in flight, which the merge waits out before using either. A merge that stops early waits for the blocks in flight, counts them as read although nothing uses them, and frees every buffer. A failed background read fails its input when the input takes the block, and if the thread cannot start the merge reads on demand. `--no-read-ahead` or the driver's `synchronous` option turns read-ahead off.

`include/MemHierarchy.h` models an SSD with 100 µs latency and 200 MB/s and an HDD with 5 ms and 100 MB/s. The driver's `ssd` and `hdd` options make every run file transfer, reads and writes alike, take as long as that device would, one transfer at a time, so read-ahead can be measured against a device slower than the machine's own. On the real file system the operating system's cache serves freshly written runs at memory speed, so there is little to hide.

### NULL Ordering

Sort keys put NULLs after every value by default, in ascending and descending keys alike, and a key column given `nulls first` (or `NullOrder::First` in C++) puts them before every value. Sort, grouping, and merge join compare keys the same way, so InStream and MergeJoin need their input sorted with the key's directions and NULL order. NULL keys never match in a join, duplicate removal, grouping, and set operations treat NULLs as equal, and `COUNT(column)` skips NULL values, as in SQLite.

### Grouping and Duplicate Removal

Grouping moves rows through three formats:

1. Input rows
2. Intermediate rows holding partial aggregate states (a count, a sum, a `MIN` or `MAX` value, or `AVG`'s sum and count)
3. Output rows

Inside `Sort`, tied keys collapse in memory before any spill, so a grouping whose result fits in memory never writes a run. Spilled runs hold intermediate rows, and merges combine their states. `InStream` holds one group at a time over sorted input and rejects input that goes backwards on its key. Distinct keeps the first row of each key. NULL keys form one group, and `COUNT(A)` ignores NULL values, so a group whose values are all NULL reports zero.

### Merge Join and Set Operations

`MergeJoin` compares the current rows of two inputs sorted on paired keys. Joins use SQL equality, so NULL keys never match and anti joins keep them, as `NOT EXISTS` does. For matching keys the right side's whole key group is buffered and replayed for each left row. A group that outgrows memory moves to a run file. Outer joins pad the missing side with NULLs and make its columns nullable. Set operations use DISTINCT semantics with NULLs treated as equal and require keys covering every column.

### Runtime Verification

A witness pair shares state between the input and the output of one operator. The input witness summarizes what goes in. The output witness checks what comes out and fails the plan at end of input on any mismatch. Row and key fingerprints are 64-bit FNV-1a hashes, so a mismatch proves an error and a match of a sum of fingerprints is strong evidence. Bit-vector filters, used only to check that kept values occur in the input, are weaker evidence that thins out as they fill with keys.

| Operator | Output witness checks |
|---|---|
| Sort | Key order and preservation of every input row |
| Distinct, grouping | Strictly increasing keys, row counts and integer `SUM`s reconciled with the input exactly and as sums weighted by the key hash and its square, counts within their group's range, NULL results exactly where a group has no values, and kept rows and `MIN`/`MAX` values that occur in the input |
| InStream distinct, grouping | Also each group exactly against its input rows: the kept row is the group's first, counts and sums are exact, floating-point `SUM` and `AVG` match bit for bit except that any NaN matches any NaN, and `MIN`/`MAX` are the true extremes |
| Filter | Output equal to the input rows that satisfy the predicate |
| Project | Output equal to the input rows' chosen columns |
| MergeJoin | Joined pairs, including which rows pair with which, unmatched rows, semi and anti rows, and set rows, predicted from both inputs' key groups |

A witnessed distinct or grouping computes hidden counts for its witness, a row count per distinct row and `COUNT(*)` and `COUNT(column)` per group, and a witnessed projection removes them afterwards. `with_witness_counts` in `include/rqe/operator/witness.hpp` adds them, and `witnessed_in_sort` and `witnessed_in_stream` build the whole arrangement. A result is NULL exactly when its paired count is zero, and the counts themselves are reconciled with the input. The reconciled sums are linear checks. They catch any error confined to one group and independent errors with high probability, but errors correlated across several groups, or chosen as multiples of the moduli, can cancel, so a match is evidence rather than proof. InStream emits each group right after reading it, so its witness holds the current group's state and at most one finished group, recomputes every aggregate in the same order, and treats any NaN sum as matching any other, because a NaN's payload depends on operand order. Sort emits only after reading all its input, so this one-pass check does not apply to grouping inside Sort, where floating-point `SUM` and `AVG` and whether `MIN`/`MAX` are the true extremes are not witnessed. The oracle tests cover them.

### Conditions and CSV

Conditions compare a column with a literal of its type, or two columns of the same type, and combine with `AND`, `OR`, and `NOT` under SQL's three-valued logic: a comparison with NULL is unknown, `NOT` keeps unknown unknown, and a filter passes only rows whose condition is true. `IS [NOT] NULL` is never unknown. The C++ interface is `Condition` in `include/rqe/expression/condition.hpp`, and `include/rqe/expression/parse.hpp` turns the text forms above into conditions, sort keys, column lists, aggregates, and schemas.

CSV follows RFC 4180. Quoted fields may hold the delimiter, line breaks, and quotes written as `""`, and lines may end in LF or CRLF. Every field must parse as its column's type, and the header, when present, must name the schema's columns. A record with more fields than the schema is counted and rejected without storing the extra fields. Readers and writers reject the same unusable delimiters, a quote or a line break. The writer quotes a field only when needed and writes doubles in their shortest exact form, so a file it writes reads back to the same rows, and it never replaces an existing file.

### Run Files

Temporary runs use a versioned, schema-checked binary format: a header with the column types, length-prefixed row records with FNV-1a checksums, and a footer with row and byte totals that readers verify at end of file. The top byte of each record's length word holds the row's key offset, covered by the checksum, so offsets cost no extra space. Readers reject truncation, trailing bytes, and checksum or schema mismatches. Results written by `file-sort` use the same format and are published only after a successful run, never overwriting an existing file.

## Testing

Correctness is checked in three layers. The example queries, the boundary-input matrix, and the driver's sort and query commands run every operator between witnesses. Tests compare results with independent oracles: `std::stable_sort`, maps for groups, nested loops for joins, and set algebra for set operations. Every operator test also requires peak accounted memory to stay within its budget, no memory to remain charged after close, and no run files to remain. Negative tests tamper with operator output (dropping, duplicating, reordering, re-pairing, or forging rows, counts, and aggregates, including NULL results and keys lost among 100,000 others) and require each witness to reject it for the stated reason. Others cover malformed run files, failures midway, reopening, and early termination.

The boundary-input matrix (`make test-boundaries`) runs Sort, duplicate removal and grouping in both placements, every join mode, and every set operation under a 64 KiB budget over the following inputs. Other suites and the driver's sort and query commands cover budgets from 16 KiB to 100 MB.

- sizes 0, 1, 2, 3, 7, 10, 29, 100, 576, and 1000
- each key form's own largest input sorted entirely in memory, plus one row less and one row more (no runs at the fit, a spill just past it)
- each key form's own largest input merged in one step and one row more (an intermediate merge just past it), with every size up to it checked to merge in one step
- ascending, descending, and constant keys, whose runs must form one chain read as a single merge input with no intermediate merge, in Sort and in in-sort distinct and grouping
- random, ascending, descending, duplicate-heavy, constant, and partly NULL keys
- a single-column key and a compound key that mixes ascending NULLs-first and descending NULLs-last columns, with NULLs in both
- join inputs that are empty, single rows, small, at the memory fit, and beyond it
- each in-sort distinct and grouping plan's own largest in-memory input and largest single-merge input, each with one row more, for both key forms, and inputs with few keys, which must never spill
- the largest right key group a join holds in memory and one row more, for every mode that pairs rows
- join and set results in the key order each mode promises, with right and full outer rows ordered by whichever side is present, before the rows are compared with the oracle

The driver tests also hold the sort to its reported measurements. For every distribution and both key forms, in memory at the full budget, spilling under 64 KiB, and across many runs under 1 MiB, the listed run sizes must add up to the reported sums, written and resident rows must add up to the input, and comparisons must stay within 1.15 times log2(N!), or within 0.15 times for keys already in order. With input many times the budget (10,000 rows under 32 KiB and 50,000 under 64 KiB), where merges are few-way and runs merge early, the bound for unordered keys is 1.25 times.

Cache-sized runs are tested against the whole-batch sort for stretch sizes from two rows to more than the input, with and without offsets, and on and off in Sort in memory, spilling, and with distinct, which must give identical rows and spills.

Read-ahead is tested against reading on demand in merges of 1 to 17 runs and in sorts with intermediate merges, rising and falling chains, and distinct, which must give identical rows, comparisons, runs, merges, and bytes read and written without raising peak memory, and the driver tests compare sorts with and without `synchronous` the same way.

Offset-value coding is tested on and off over spilling, chained, and grouping sorts, which must produce identical rows and bytes written while reading fewer key columns, and the driver tests require coded and uncoded sorts to make the same comparisons, runs, merges, and writes.

The sort tests also cover string keys up to an eighth of the budget wide and rows so wide that few fit in memory, under the budgets that sufficed before chaining, and require chaining to switch off for them while narrow presorted keys still chain. The query tests run joins at budgets where every sort spills and siblings need the memory a finished sort holds.

`make test` runs every test with `TMPDIR=/tmp`, because sorts at budgets of a few KiB charge each run for its path and the tests check how those sorts spill and merge. A test binary run directly uses the environment's `TMPDIR` instead, so a long one can change those checks.

The `make_targets` test runs every feature, query, and demo target in Make Targets, except `sort-sweep-full` and `clean`, through the Makefile against the current build. It also runs `make` itself and requires the driver it links to run, with the link placed in the build directory. Each self-checking command must print exactly its expected PASS lines, and the example-data demos must print their expected rows. It shares the build directory, so it runs alone.

For a sanitizer build:

```sh
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-asan --parallel
ctest --test-dir build-asan --output-on-failure
```

A ThreadSanitizer build, with `-fsanitize=thread` in place of the flags above, checks the read-ahead thread. Its runtime defines the global `operator delete` that `tests/unit/csv_test.cpp` replaces to count allocations, so that test does not link under it, and `make_targets`, whose `make` builds every target, fails with it.

## Troubleshooting

**`ERROR: std::bad_alloc`.** The plan needs more memory than the budget allows. A sort rejects rows too large to guarantee a two-way merge, and plans that keep several sorts open at once, such as joins, need room for each sort's merge buffers and the witnesses' retained rows. Raise `MEMORY_BYTES`. Budgets of a few tens of KiB are the practical floor for multi-join plans, and at that floor a sort above a join forms very small runs from the memory its inputs leave free, so expect far more writes than at a larger budget. Each run also charges its full file path, so a long temporary directory path, around 400 characters or more, can make a sort at a budget of 16 KiB fail outright. Point `TMPDIR` at a shorter path.

**`Invalid arguments: ...` (exit code 2).** The message names the problem, such as a row count that is not a decimal number, a budget of 0 or above `MEMORY_SIZE` (100,000,000), an unknown option, or an unknown command such as `query-7`. Run `Test.exe --help` for the full usage.

**`In-source builds are not supported`.** Build into a separate directory, for example `cmake -S . -B build`, or use `make`, which builds into `build/`.

**`Result destination already exists`.** `file-sort` and `file-demo` never overwrite. Choose a new output path. Its parent directory must exist, and the filesystem must support hard links, which publish the finished file.

**`Too many open files`.** The open-file limit is very low, below about 24, or many operators hold files at once. Each merging sort uses at most a quarter of the limit. Raise it with `ulimit -n`.

**`rqe-*.run` files left in the temporary directory.** Runs are deleted when their sort closes, fails, or is destroyed, but a process killed mid-sort cannot clean up. Delete them by hand. Runs go to the platform temporary directory, so set `TMPDIR` to place them on another disk.

**`ERROR: Cannot write to standard output` (exit code 1).** Standard output was closed or rejected a write, so the result was lost. Commands report this rather than exit 0.

**`Grouping witness needs COUNT(*)` or `Distinct witness output must end with the operator's row count column`.** A witnessed distinct or grouping assembled in C++ lacks the counts its witness reconciles. Build the operator's grouping with `with_witness_counts`, or use `witnessed_in_sort` or `witnessed_in_stream`, which also remove the counts afterwards.

**`Witness ...` errors.** An operator produced a result inconsistent with its input, and the message names the failed check, such as out-of-order rows, a repeated key, a multiset mismatch, or aggregate values that do not match. This indicates a defect or a corrupted input file. Report it with the command that produced it.

**`MergeJoin left input is not sorted on its key` or `InStream input is not sorted on its key`.** A plan assembled in C++ fed unsorted input. Sort each input on the same key, with the same directions and NULL order, first.

**`Invalid run arguments: ...` (exit code 2).** A flag, schema, condition, key, or aggregate did not parse or named an unknown column. The message quotes the text and, for unknown columns, lists the ones available. After a join, a column on both sides must be written `left.name` or `right.name`.

**`CSV FILE line N: ...` errors.** A record has the wrong number of fields, a value that does not parse as its column's type, an empty value in a non-nullable column, or a stray quote. Fix the line, or declare the column nullable with `?` if empty values are expected.

**`Run file: ...` errors.** A run or input file was truncated, modified while in use, or not written by this engine. The message names the check, such as a checksum mismatch, a truncated record, or mismatched footer totals. Do not clean the temporary directory while queries run, and give `file-sort` only files the engine wrote.

**`Aggregate integer overflow`.** An integer `COUNT` or `SUM` left the 64-bit range. The engine reports it rather than wrapping.

**Slow tests.** The boundary-input matrix is the longest suite, especially under sanitizers. Run the other suites by label, for example `make test-sort`.

**Slow sweeps.** `sort-sweep` runs a few dozen full sorts, about twenty to find each boundary by binary search and one per table row. At large budgets each sort holds hundreds of thousands of rows, so use a Release build. `sort-sweep 100000000 random single 700000` takes about 15 seconds in Release.

## Status and Roadmap

**Implemented**: Everything described above, including:

- Stable internal and external merge sort with graceful degradation and comparison and run-size reporting
- Duplicate removal and the six aggregates both inside Sort and in InStream
- All eight join modes and the three set operations
- Witnesses for every operator
- The six example queries
- CSV input and output, typed conditions, projection, and the `run` command

**Optimizations** (all implemented):

- Graceful degradation: When input first exceeds memory, Sort spills only part of the batch and merges the rest straight from memory, so data written grows with the excess instead of jumping to the whole input
- Growing spills: Each spill frees at least twice what merging its run will cost, and later spills grow with the data already written, so runs quickly reach full batch size
- Loser-tree merging: One comparison per tree level for each output row, with ties resolved by run order so the sort stays stable
- Fan-in planned from the largest row seen, not the average, so a merge's readers fit the memory it planned for even when row sizes vary
- Size-aware intermediate merges: When runs outnumber the final fan-in, the smallest contiguous runs merge first, sized so every later merge uses the full fan-in
- Adaptive I/O buffers: Buffers start at a sixteenth of the budget, capped at the 256 KiB SSD transfer size, and shrink toward 16 KiB when that saves a merge pass
- Early merging: Once run descriptors would take an eighth of the budget, Sort merges runs during run formation, each time taking the window that rewrites the fewest bytes per run removed, so comparisons stay near log2(N!) even with input many times the budget
- Cache-sized runs: In-memory batches larger than the processor cache sort as cache-sized runs merged at once, which replaces the merge sort's passes over memory beyond the cache with one
- Offset-value coding: Each row carries the first key column where it differs from the row before it, in memory and in run files, so merges and groupings settle most comparisons of keys that share leading columns without reading them, and spill exactly as they would without coding
- Merge read-ahead: A background thread reads each merge input's next block into a spare buffer before the input needs it, giving spares first to the input whose buffered rows end with the smallest key, within the memory the merge already planned
- Adaptive sorting: Ordered stretches in a batch merge without a full sort, and runs that arrive in key order, rising or falling, are read back to back as one merge input, so presorted input takes one comparison per row in memory and, while run descriptors fit in their share of the budget, no merge pass beyond it
- In-sort aggregation: Tied keys collapse in memory before any spill and again in every merge, so a grouping whose result fits in memory never writes a run
- Cooperative memory: A finished sort moves the rows it holds to temporary storage when a sibling needs the memory, and a merge join keeps half the budget for its right input
- Spilling join groups: A many-to-many key group that outgrows memory is replayed from a run file instead of failing
- Filters before sorts: Query 2 filters each input before it is sorted, so the sorts see only qualifying rows
- Bounded verification: The join witness settles each key group as soon as its outcome is certain, so verification memory stays small even with skewed keys
- Counted grouping witnesses: Distinct and grouping carry hidden row counts that their witnesses reconcile with the input in fixed memory, so a lost key is caught however many keys there are

**Partial**:

- Memory release moves the rows an operator holds, but not a running merge's buffers, so very small budgets can still fail in multi-sort plans.
- Falling input with repeated keys sorts each batch in one comparison per row, but its runs chain only where a run boundary falls between two different keys, so with more runs than one final merge reads, its chains are dropped and it merges as usual.
- When run descriptors allow only a handful of runs, as at 16 KiB with a long temporary directory path, input far beyond the budget still rewrites large runs repeatedly. 20,000 rows under 16 KiB take 1.44 to 2.83 times log2(N!) comparisons across 19 path lengths from 6 to 150 characters, and 3.2 to 3.7 times at 185 to 320 characters.
- Just past the largest in-memory input, the final merge passes every row through a tree over all its inputs while most rows still come from the one in memory, so comparisons rise before they settle. On random keys the ratio to log2(N!) peaks at 1.11 to 1.12 at 64 KiB, 1 MiB, and 10 MB, and at 1.18 at 100 MB, where it stays above 1.15 from about 271,500 to 290,200 rows.
- For distinct and grouping inside Sort, the witness filters that check kept rows and `MIN`/`MAX` values are probabilistic and weaken as they fill, and floating-point aggregates and `MIN`/`MAX` extremes rely on the oracle tests. InStream checks all of them exactly.
- Cache-sized runs speed up in-memory sorting only modestly here, because the budget limits a batch to a few hundred thousand rows. A merge of many runs also pays for every tree level, so partly ordered keys take up to about a quarter more comparisons than the whole-batch merge sort, which stops early when one side runs out.
- Offset-value codes stay inside Sort. InStream grouping, merge join, and the rows a sort keeps in memory for its final merge compare without them, and keys whose first column already differs, such as unique single-column keys, gain nothing.
- Read-ahead hides a merge's reads behind its own work, but spills still wait for their writes, so it gains most when merging takes about as long as reading. On the real file system it gains nothing, because the operating system's cache already serves the runs, and under the modeled HDD's 5 ms per transfer the smaller buffers' extra transfers cancel what it hides.
- Each merge has one background thread, which reads one block at a time in the order they were queued, an input waits for at most one block at a time, and the first block of every run, each run of a chain included, is read on demand.
- Spares are freed as inputs end, so when inputs end one after another, as runs whose keys do not overlap do, the last of them read on demand. When an input ends while every spare is receiving a block, those spares are freed only as their inputs take the blocks, so for that short while the merge can hold up to its spares' worth more than reading on demand would.
- Set operations implement DISTINCT semantics only. The ALL variants are not available.
- Conditions compare columns and literals but have no arithmetic or functions, and `run` applies one operation per invocation.

**Not Yet Implemented**:

- hash join as an alternative to merge join
- merge sorting across memory, SSD, and HDD tiers
- arithmetic expressions in conditions and projections
- a catalog with durable tables and `INSERT`, `UPDATE`, and `DELETE`
- a SQL parser, planner, and optimizer producing these same physical plans

## Extra Credit

Four of the six extensions beyond the core engine are implemented. The other two are also listed under Not Yet Implemented above.

| Extension | Status |
|---|---|
| Adaptive sort for pre-sorted input | Implemented, described below and in [Adaptive Sorting](#adaptive-sorting) |
| Asynchronous read-ahead and forecasting | Implemented, described below and in [Read-Ahead and Forecasting](#read-ahead-and-forecasting) |
| Offset-value coding | Implemented, described below and in [Offset-Value Coding](#offset-value-coding) |
| Cache-size runs in memory | Implemented, described below and in [Cache-Sized Runs](#cache-sized-runs) |
| Hash join | Not implemented |
| Merge sort across memory, SSD, and HDD tiers | Not implemented |

### Adaptive Sort for Pre-Sorted Input

Sort takes advantage of input that already arrives in key order, rising or falling, both in memory and beyond it.

- In memory, a batch whose keys never fall, or never rise, ties included, takes one comparison per row, because the merge sort merges the ordered stretches it finds instead of sorting from scratch.
- Beyond memory, runs that arrive in key order form a chain that the final merge reads as one input, so presorted input needs no intermediate merge while run descriptors fit in their eighth of the budget.
- Ties keep their input order throughout. Chaining switches off for keys or rows too wide to copy cheaply and when memory runs short, and until its first spill a sort uses memory exactly as it would without chaining.

Run it:

```sh
./build/Test.exe sort 200000 1048576 ascending   # chained_runs above zero and final_fan_in=1
./build/Test.exe sort 200000 1048576 random      # no chains and one intermediate merge, for comparison
make sort-distributions                          # every key distribution with a compound key
```

Measured with these commands, against the same engine without adaptive sorting:

| Input | Comparisons | Intermediate merges | Final merge inputs | Bytes written |
|---|---|---|---|---|
| 200,000 ascending rows in 1 MiB | 200,000 instead of 2,221,919 | 0 instead of 1 | 1 instead of 28 | 19.8 MB instead of 32.6 MB |
| 200,000 descending rows in 1 MiB | 200,001 instead of 1,835,051 | 0 instead of 1 | 1 instead of 28 | 19.8 MB instead of 32.6 MB |
| 200,000 random rows in 1 MiB | 3,638,995 instead of 3,631,524 | 1, unchanged | 28, unchanged | 32.5 MB instead of 32.6 MB |
| 2,000 ascending or descending rows in memory | 1,999 instead of 10,864 and 11,088 | none | none | none |
| 2,000 random rows in memory | 19,471 instead of 19,395 | none | none | none |

Random input pays 0.2 to 0.4% more comparisons for the scan that looks for ordered stretches.

The tests below all run under `make test-sort`.

- The merge sort takes exactly one comparison per row on seven monotone shapes, including falling keys with ties, and keeps ties in input order.
- Presorted runs chain into one merge input, rising and falling, with ties, valleys, and peaks, and after early merges at small budgets.
- Ascending, descending, and constant keys in the boundary-input matrix form one chain with no intermediate merge, in Sort and in in-sort distinct and grouping.
- The driver's presorted sorts stay within 0.15 times log2(N!) comparisons.
- Wide keys, wide rows, and a grouping with a late wide key sort under the budgets that sufficed without chaining, and chaining switches off for them.

Its limits are listed under Partial above. Falling input with repeated keys does not chain across runs, and at budgets of a few tens of KiB a long presorted input still merges runs early, though those merges cost no comparisons.

### Offset-Value Coding for Key Comparisons

Sort carries an offset-value code for every row, the first key column where it differs from the row before it, so most comparisons of keys that share leading columns read no key column at all.

- The in-memory merge sort, the loser tree, and early merges compare by offsets first and read key columns only from the first column where both rows may differ, and each comparison updates the loser's offset for free.
- Run files store each row's offset in a byte of the record header they already had, so merges start from codes rather than recomputing them.
- Distinct and grouping inside Sort detect equal keys from offsets alone, so they compare fewer rows, not just fewer columns.
- Coding is on by default and changes only comparison counts and peak memory. Every spill and merge decision ignores the memory offsets hold, so runs, merges, bytes written, and output are identical with and without it.

Run it:

```sh
make sort-coding                                                   # both sorts below
./build/Test.exe sort 50000 1048576 duplicates compound           # offset_decided_comparisons above zero
./build/Test.exe sort 50000 1048576 duplicates compound uncoded   # the same sort without coding
```

Measured with these commands and the driver's `uncoded` option. The queries have no such option, so they are compared with the engine before offset-value coding, whose reports match the current engine's exactly across the driver's sort and query commands when both `uncoded` and `uncached` are given.

| Input | Row comparisons | Key columns read | Settled by offsets alone | Bytes written |
|---|---|---|---|---|
| 50,000 duplicate-heavy rows in 1 MiB, compound key | 715,497, unchanged | 506,675 instead of 1,082,603 (53% fewer) | 259,001 | 4.95 MB, unchanged |
| The same with a single-column key | 708,192, unchanged | 139,660 instead of 708,192 (80% fewer) | 568,532 | 4.95 MB, unchanged |
| 20,000 duplicate-heavy rows in 64 KiB, 142 runs and 21 early merges, compound key | 266,269, unchanged | 192,197 instead of 402,693 (52% fewer) | 94,151 | 5.68 MB, unchanged |
| 20,000 rows with NULL keys in 64 KiB, compound key | 254,144, unchanged | 259,143 instead of 291,098 (11% fewer) | 0 | 5.56 MB, unchanged |
| 2,000 duplicate-heavy rows in memory, compound key | 19,047, unchanged | 13,557 instead of 27,050 (50% fewer) | 7,491 | none |
| 50,000 random rows in 1 MiB | 735,750, unchanged | 735,750, unchanged | 0 | 4.95 MB, unchanged |
| `query-5 in-sort 20000 65536`, grouping inside Sort | 239,355 instead of 303,103 (21% fewer) | 208,190 instead of 303,103 (31% fewer) | 31,165 | 2.77 MB, unchanged |
| `query-6 in-sort 20000 65536`, distinct inside Sort | 317,325 instead of 410,216 (23% fewer) | 281,989 instead of 508,779 (45% fewer) | 53,338 | 4.50 MB, unchanged |

NULL keys sort last and share their first column, so comparisons among them start at the second column, which saves reads without settling any comparison by offsets alone. Random keys differ in their first column, so they gain nothing. Peak accounted memory rises by the offsets and their sort scratch, 5,507 bytes at 1 MiB, always within the budget. The counts come from macOS with the default temporary directory. Each run is charged for its file path, so sorts that spill at small budgets shift slightly with the directory's path length, while coded and uncoded sorts always make the same comparisons and writes.

The tests below run under `make test-sort`, except the run file test, which runs under `make test-storage`.

- Coded comparisons agree with full comparisons, including the loser's offset, over 20,000 random pairs of four-column keys with NULLs, both directions, and both NULL orders.
- The merge sort's offsets equal each row's first key difference from its predecessor, with the same comparisons as without coding and fewer key columns read.
- The loser tree merges coded, plain, and mixed sources into the same order as a merge without coding, with the same comparisons, correct streamed offsets, and fewer key columns read.
- Run files store and verify offsets, and their checksums cover them.
- Sorts that spill and merge early, with rising and falling chains and ties, and distinct and grouping inside Sort, produce identical rows and identical bytes written with and without coding, while reading fewer key columns, and the groupings make fewer comparisons.
- The driver checks that every comparison of a single-column key either reads its column or is settled by offsets.

Its limits are listed under Partial above. Codes stay inside Sort, and keys whose first column already differs gain nothing.

### Cache-Size Runs in Memory

Sort orders an in-memory batch larger than the processor cache as cache-sized runs, sorted one at a time, and then merges them all at once.

- Each run holds as many rows as fit in `CACHE_SIZE` (1 MB in `include/MemHierarchy.h`) at the batch's bytes per row, so each run's sort stays in the cache.
- One merge through a tree of losers replaces the merge sort's passes over the whole batch beyond the cache, keeping stability and offset-value codes.
- It is on by default and changes only comparison counts, time, and peak memory, which rises by at most the merge's bookkeeping of a few words per run. Spills, merges, bytes written, and output are identical with and without it, and the bookkeeping is used only when it fits in the budget.

Run it, preferably in a Release build:

```sh
make BUILD_DIR=out/release BUILD_TYPE=Release sort-cache    # sort-bench 200000 100000000
./out/release/Test.exe sort 200000 100000000 random          # cache_runs above zero
./out/release/Test.exe sort 200000 100000000 random uncached # the same sort with whole batches
```

Measured with `sort-bench` in a Release build on macOS, as the median of five runs each. Over three repeats of the whole measurement each gain stayed between about 4% and 10%, so treat the times as indicative:

| Input | Cache-sized runs | Median time | Row comparisons | Bytes written |
|---|---|---|---|---|
| 200,000 random rows in memory | 62 | 174 ms instead of 187 ms (7% faster) | 3,275,913 instead of 3,272,870 (0.1% more) | none |
| 200,000 duplicate-heavy rows in memory | 62 | 112 ms instead of 122 ms (8% faster) | 3,155,505 instead of 3,150,347 (0.2% more) | none |
| 200,000 random rows in memory, compound key | 62 | 177 ms instead of 189 ms (6% faster) | 3,275,913 instead of 3,272,870 (0.1% more) | none |
| 1,500,000 random rows in 100 MB, spilling | 511 | 2,475 ms instead of 2,588 ms (4% faster) | 30,609,150 instead of 30,473,105 (0.4% more) | 148.5 MB, unchanged |

The gain is modest because the budget limits an in-memory batch to a few hundred thousand rows of this shape, where the whole-batch sort makes only a few passes beyond the cache, and generating and scanning the rows takes part of each time.

The tests below run under `make test-sort`.

- The merge sort with cache-sized runs gives exactly the whole-batch sort's order, ties included, for stretch sizes from two rows to more than the input, on random, rising, falling, and constant keys, with each row's offset its first key difference from the row before it.
- Input already in order keeps its one comparison per row, and a budget that holds only the whole-batch sort makes the sort fall back to it.
- Sort with cache-sized runs on and off, in memory, spilling, and with distinct, gives identical rows, bytes written, runs, and merges.
- The driver checks that cache-sized runs are used exactly when enabled, and `sort-bench` checks both orders with witnesses before timing them.

Its limits are listed under Partial above. The gain is modest at the batch sizes the budget allows, and partly ordered keys take more comparisons.

### Asynchronous Read-Ahead and Forecasting

Every merge reads its run files ahead of need on a background thread, and forecasting decides which input's next block to read first.

- An input's buffer runs out just after its last whole row leaves the merge, so the input whose buffered rows end with the smallest key needs a block first. Forecasting compares those keys in place in the buffers, and while every input is open each block after a run's first is read before the input needs it.
- A background thread reads the chosen blocks into spare buffers, and an input that runs out swaps its buffer for the spare holding its next block, waiting only if that block is still being read.
- The spares come out of the memory the merge planned for its inputs' buffers, so fan-in, runs, comparisons, bytes written, and output are identical with and without read-ahead, as are bytes read unless a consumer stops early, and peak memory never rises. As inputs end, the spares their share of the plan paid for are freed.
- It is on by default, and `--no-read-ahead` or the driver's `synchronous` option turns it off.

Run it, preferably in a Release build:

```sh
make BUILD_DIR=out/release BUILD_TYPE=Release sort-read-ahead                    # read-ahead-bench 300000 2000000 random compound ssd
./out/release/Test.exe sort 300000 2000000 random compound ssd                  # prefetched_blocks above zero
./out/release/Test.exe sort 300000 2000000 random compound ssd synchronous      # every block read on demand
```

Measured with `read-ahead-bench` in a Release build on macOS with the default temporary directory, as the median of five runs each way:

| Input | Run files | Blocks read ahead | Median time |
|---|---|---|---|
| 300,000 random rows in 2 MB, compound key, 61 runs, 1 intermediate merge, final fan-in 30 | Modeled SSD | 1,589 of 1,651 | 1,520 ms instead of 2,110 ms (28% faster) |
| The same | Real file system | 1,589 of 1,651 | 478 ms instead of 470 ms (2% slower) |
| The same, measured once | Modeled HDD | 1,589 of 1,651 | 18.3 s instead of 18.2 s (0.6% slower) |
| 300,000 random rows in 10 MB, 15 runs | Modeled SSD | 135 of 150 | 812 ms instead of 941 ms (14% faster) |
| 1,000,000 random rows in 10 MB, compound key, 40 runs, measured once | Modeled SSD | 1,654 of 1,694 | 2,924 ms instead of 3,500 ms (16% faster) |

Over three repeats the gains stayed between 20% and 28% in the first row and between 13% and 14% in the fourth, and the real file system stayed 2% to 3% slower, so treat the times as indicative. The bench requires both ways to give identical rows, comparisons, and bytes read and written, and every row did. The blocks not read ahead are each run's first block.

Under the modeled SSD the 2 MB sort reads and writes 44.7 MB each way, and read-ahead hides the merges' reads behind their comparisons while the spills still wait for their writes. The modeled device sleeps for each transfer, and the operating system wakes a sleeping thread a little late, so modeled transfers take somewhat longer than the model's figures and the times vary between repeats. On the real file system the operating system's cache serves the freshly written runs, so there is nothing to hide, and the smaller buffers and the hand-offs to the background thread cost a little. Under the modeled HDD nearly all of the time is transfers at 5 ms each, the merge waits for the device either way, and the smaller buffers need 14% more of them, which cancels what read-ahead hides.

The tests below run under `make test-sort`, except the `run` check, which runs under `make test-driver`.

- Forecast comparisons in place order 300 rows with NULLs, NaN, signed zeros, infinities, extreme integers, and strings that differ only in high bytes exactly as the comparator does, under five keys mixing directions and NULL orders.
- Merges of 1 to 17 runs with one to four spares give the same rows, bytes read, and comparisons as reading on demand. With runs that end on the same key, so that no run ends before the merge's last rows, they read at most one block per run on demand beyond each run's first.
- A merge with read-ahead, followed row by row beside one reading on demand, never exceeds the other's peak, and once its spares are idle after a run ends it holds no more than the other.
- Closing a merge with blocks in flight on a slow modeled device, a file that shrinks under its reader, and readers beyond those read-ahead was made for all end cleanly with every buffer freed.
- Sorts with intermediate merges, rising and falling chains, and distinct give identical rows, comparisons, runs, merges, and bytes with and without read-ahead, without raising peak memory, and read most blocks ahead where runs overlap in key.
- The driver compares three sorts with and without `synchronous` the same way, checks `run --no-read-ahead`, and `read-ahead-bench` checks both ways with witnesses before timing them.

Its limits are listed under Partial above. Spills still wait for their writes, the real file system's cache leaves little to hide, and the modeled HDD's per-transfer latency cancels the gain.

## Configuration

- `include/MemHierarchy.h` defines the modeled hierarchy: A 1 MB cache, 100 MB of memory (`MEMORY_SIZE`), and SSD and HDD latency and bandwidth, with transfer sizes of 256 KiB for SSD and 4 MiB for HDD chosen to keep latency near 7% and 11% of each transfer. In-memory sorts size their cache-sized runs from the cache, and the driver's `ssd` and `hdd` options time run file transfers by the devices' latency and bandwidth. These parameters do not yet enable automatic storage tiers.
- `include/rqe/config/execution_defaults.hpp` sets the 64 MiB default for contexts created through the C++ API. Budgets can also be set per `ExecutionContext`.

## Project Layout

```text
include/rqe/            Public interfaces
src/                    Implementations
examples/query_plans/   Example plan builders, their relations, and the run pipeline
examples/data/          Example CSV files
tests/unit/             Component tests
tests/plans/            One test file per example query
tests/integration/      The boundary-input matrix over every operator
tests/cmake/            Driver command tests
tests/common/           Test support, including seeded synthetic scans
adapter/                The test kit adapter and the engine sources the kit compiles
cmake/                  Build configuration
Test.cpp                Command-line driver
```

## References

- G. Graefe. Volcano: An Extensible and Parallel Query Evaluation System. IEEE Transactions on Knowledge and Data Engineering 6(1), 1994.
- G. Graefe. Implementing Sorting in Database Systems. ACM Computing Surveys 38(3), 2006.
- D. E. Knuth. The Art of Computer Programming, Volume 3: Sorting and Searching, 2nd edition. Addison-Wesley, 1998.
- W. M. Conner. Offset Value Coding. IBM Technical Disclosure Bulletin 20(7), 1977.
- G. Graefe and T. Do. Offset-Value Coding in Database Query Processing. EDBT, 2023.

## License

Released under the MIT License. See [LICENSE](LICENSE).
