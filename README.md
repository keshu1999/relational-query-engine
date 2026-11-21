# Relational Query Engine

A C++20 query execution engine for memory-constrained relational processing. Plans are trees of Volcano-style iterators that share one enforced memory budget, and every operator can run between witnesses that verify its result while the plan executes.

- **Bounded memory:** Rows, buffers, run files, join groups, and witness state are charged to one budget before they are allocated.
- **External merge sort without cliffs:** Stable, degrades gracefully as input outgrows memory, adapts to presorted input, and reports comparisons against log2(N!), the fewest any comparison sort needs.
- **Aggregation in Sort or InStream:** Duplicate removal and `COUNT(*)`, `COUNT`, `SUM`, `MIN`, `MAX`, and `AVG`.
- **Merge and hash joins:** Inner, outer, semi, and anti joins of sorted inputs by merging or of unsorted inputs by hashing, and intersection, union, and difference, with SQL NULL semantics.
- **Runtime verification:** Input/output witnesses check each operator's result and fail the query on a mismatch.
- **Your own data:** CSV input and output, typed conditions, projection, and a `run` command that chains them.
- **SQL:** A shell with databases, tables loaded from CSV with inferred types, `INSERT`, `UPDATE`, `DELETE`, and queries planned onto the same operators.

## Quick Start

Requirements: A C++20 compiler, CMake 3.20 or newer, and Make. Developed with Apple Clang 21 and CMake 4 on macOS, and tested on Linux with GCC 11 through 14 and CMake 3.22 through 3.31. Windows is untested.

```sh
make                                      # configure and build (Debug) into build/
make test                                 # run every test suite
./build/Test.exe sort 100000 1048576      # sort 100,000 generated rows in 1 MiB
./build/Test.exe query-4                  # a three-way join over sample data
make demo-run                             # group a CSV file by department
make sql                                  # open the SQL shell
```

`make` also links the driver as `./Test.exe`. Large sorts and sweeps run several times faster in a Release build, `make BUILD_DIR=out/release BUILD_TYPE=Release`. CMake also works directly:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

## Features and Status

| Feature | Status | Run | Notes |
|---|---|---|---|
| `Scan` | Complete | `make demo-scan` | Rows from memory, a deterministic generator, a run file, or a CSV file |
| `Filter` | Complete | `make query-2`, `run --where` | Typed comparisons, `IS [NOT] NULL`, `AND`, `OR`, `NOT` under three-valued logic |
| `Project` | Complete | `run --select` | Chosen columns in a given order |
| `Sort`: internal and external merge sort | Complete | `make sort-in-memory`, `sort-spill`, `sort-sweep` | Stable, graceful degradation, comparisons and run sizes reported |
| `Sort`: duplicate removal and grouping | Complete | `make demo-run`, `query-6` | `COUNT(*)`, `COUNT`, `SUM`, `MIN`, `MAX`, `AVG`, collapsed during run formation and merges |
| `InStream`: duplicate removal and grouping | Complete | `make query-5`, `query-6` | The same aggregates over input sorted on the key |
| `MergeJoin`: inner, left, right, and full outer joins | Complete | `make demo-joins`, `query-1` ... `query-4` | NULL keys never match |
| `MergeJoin`: left and right semi and anti joins | Complete | `make demo-joins` | Anti joins keep NULL keys, as `NOT EXISTS` does |
| `MergeJoin`: intersection, union, and difference | Complete | `make demo-set-ops` | DISTINCT semantics. The ALL variants are not implemented |
| `Witness` | Complete | `make demo-witness`, `test-witness` | Input/output checks for every operator, see [Runtime Verification](#runtime-verification) |
| Queries 1 to 6 | Complete | `make query-1` ... `query-6` | Each with its own test file, see [Example Queries](#example-queries) |
| CSV input and output, `run` command | Complete | `make demo-run` | One operation per invocation |
| SQL shell, catalog, and DML | Complete | `make sql`, `make demo-sql` | See [SQL](#sql) |
| `HashJoin`: every join mode on unsorted inputs | Complete | `make demo-hash-joins`, `join-bench` | Rows in no particular order. Set operations use MergeJoin |
| Adaptive sort, offset-value coding, cache-sized runs, read-ahead | Complete | See [Extra Credit](#extra-credit) | |
| Merge sort across storage tiers | Not implemented | | |

### Optimizations

All implemented, with details under [Design](#design):

- **Graceful degradation:** Past memory, Sort spills only part of the batch, so bytes written grow with the excess.
- **Growing spills:** Each spill frees at least twice its run's merge cost, so runs quickly reach batch size.
- **Loser-tree merges:** One comparison per tree level for each row, stable through run-order tie-breaking.
- **Fan-in from the largest row:** Merges fit their planned memory even when row sizes vary.
- **Size-aware and early merges:** The windows of runs that rewrite the fewest bytes merge first, even during run formation.
- **Adaptive I/O buffers:** A sixteenth of the budget, at most one SSD page (`SSD_PAGE_SIZE`, 256 KiB), shrinking toward 16 KiB when that saves a merge pass.
- **In-sort aggregation:** Tied keys collapse before any spill and in every merge, so a grouping whose result fits never writes a run.
- **Cooperative memory:** Operators holding rows spill them when a sibling needs memory.
- **Spilling join groups:** A key group that outgrows memory replays from a run file.
- **Filters before sorts:** Query 2 filters each input before sorting it.
- **Bounded verification:** Join and grouping witnesses settle each key group once its outcome is certain.

### Partial

Every feature above runs end to end, with these limits:

- Memory release spills the rows an operator holds but not a running merge's buffers, so plans with several sorts can fail at a few tens of KiB. In the test kit, sorts still pass at 4 KiB, duplicate removal and InStream grouping need 6 KiB, and joins 8 KiB.
- Grouping witnesses inside Sort check kept rows and `MIN`/`MAX` with probabilistic filters and leave floating-point aggregates to the oracle tests. InStream checks them exactly.
- In-sort floating-point `SUM` and `AVG` add partial sums in merge order, so their last bits can differ between budgets.
- At 16 KiB with a long temporary path, few run descriptors fit and large runs are rewritten repeatedly, so comparisons reach 1.4 to 3.7 times log2(N!).
- Just past the largest in-memory input, comparisons peak at 1.1 to 1.2 times log2(N!) before they settle.
- Falling input with repeated keys loses its chains when runs outnumber the final fan-in.
- Offset-value codes stay inside Sort, and cache-sized runs gain only 4 to 10%.
- Read-ahead hides merge reads, not spill writes, and gains nothing on a cached file system or the modeled HDD.
- The hash join is slower than the merge join when many rows share each key, and a sort above a witnessed hash join needs at least 64 KiB.
- The `run` command's conditions have no arithmetic or functions, which [SQL](#sql) provides.

### Not Yet Implemented

- Merge sorting across memory, SSD, and HDD tiers
- A cost-based optimizer that reorders joins and chooses join methods
- Non-equality joins, cross joins, and derived tables in `FROM`
- Transactions, indexes, and concurrent access

## Running

### Driver

| Command | Purpose |
|---|---|
| `Test.exe sort ROWS MEMORY_BYTES [DISTRIBUTION] [single\|compound] [uncoded] [uncached] [synchronous] [ssd\|hdd]` | Sort generated rows under a budget and report the sort's measurements |
| `Test.exe sort-sweep MEMORY_BYTES [DISTRIBUTION] [single\|compound] [uncoded] [uncached] [synchronous] [ssd\|hdd] [MAX_ROWS]` | Find the largest in-memory and single-merge inputs and tabulate sorts around both |
| `Test.exe sort-bench ROWS MEMORY_BYTES [DISTRIBUTION] [single\|compound] [uncoded]` | Time a sort with and without cache-sized runs, after a witnessed sort of each |
| `Test.exe read-ahead-bench ROWS MEMORY_BYTES [DISTRIBUTION] [single\|compound] [uncoded] [uncached] [ssd\|hdd]` | Time a sort with and without merge read-ahead, after witnessed sorts that must compare, read, and write alike |
| `Test.exe join-bench ROWS MEMORY_BYTES [KEYS] [MODE]` | Time a hash join and a sort-merge join of two generated tables of `ROWS` rows on `KEYS` distinct keys (default `ROWS`), after witnessed runs of both that must give the same rows |
| `Test.exe run --input FILE --schema SPEC [options]` | Filter, sort, group, join, or project CSV or run files |
| `Test.exe query-1` ... `query-4 [ROWS MEMORY_BYTES]` | Run a join example on sample data, or on generated data under a budget |
| `Test.exe query-5\|query-6 [in-stream\|in-sort] [ROWS MEMORY_BYTES]` | Run a grouping example with the aggregation in InStream or inside the sort |
| `Test.exe file-demo OUTPUT`, `file-sort INPUT OUTPUT` | Sort a small or given `(key INT64, label STRING)` run file through witnesses into a new file |
| `Test.exe scan`, `sort`, `witness` | Twenty-row demonstrations, whose tied keys carry labels such as `one-first` to show that ties keep input order. `Test.exe` alone runs `sort` |

- `sort` generates `(key INT64 nullable, seq INT64, payload STRING)` rows with `seq` the input position. A compound key adds `seq` descending, and the driver checks key order and stability independently.
- `DISTRIBUTION` is `random` (default), `ascending`, `descending`, `duplicates` (ten key values), `constant`, or `nulls` (every fourth key NULL).
- `uncoded`, `uncached`, and `synchronous` turn off offset-value coding, cache-sized runs, and read-ahead. `ssd` or `hdd` makes each run file transfer take that device's latency plus size over bandwidth from `include/MemHierarchy.h`, one at a time.
- `sort-sweep` witnesses every table row and reports a boundary beyond `MAX_ROWS` (default 200,000) as `at least MAX_ROWS`.
- Exit codes are 0 on success, 1 on a runtime error, and 2 on invalid arguments. Reports are colored on a terminal unless `NO_COLOR` is set or `TERM` is `dumb`. `Test.exe --help` prints the usage.

Sort, query, and file commands report the sort's measurements, abridged here from `Test.exe sort 2000 65536` with macOS's default `TMPDIR`, since counts at small budgets shift with the temporary path's length:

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

- `key_column_comparisons` counts the key columns that comparisons read, and `offset_decided_comparisons` the comparisons offset-value codes settled alone. `in_memory_rows` were never written. `chained_runs` counts runs read straight after another run of their chain, which `final_fan_in` counts as one input.
- `cache_runs` counts cache-sized runs. `read_ahead_buffers`, `prefetched_blocks`, and `demand_blocks` count a merge's spares and blocks read ahead or on demand, and `forecast_comparisons`, kept out of `row_comparisons`, count the comparisons that chose them. `merge_buffer_bytes` is each merge input's buffer, smaller with read-ahead.
- Queries report their last sort in detail and every sort's runs in `all_sorts_initial_runs`.
- `run --hash --stats` also reports the hash join's `hash_join_*` counts: probe and build rows, partitions, spilled partitions and rows, later passes, the deepest of them, passes that built on the left input, and single-key partitions.

### Running on Your Own Data

`run` reads a CSV (`.csv`, or tab-separated `.tsv`, in any case) or run file under a declared schema and writes CSV to standard output:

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
| `--input FILE`, `--schema SPEC` | The input and its columns as `name:type`, with `int64`, `double`, `boolean`, or `string`, and a trailing `?` for nullable |
| `--where CONDITION` | Keep rows where the condition is true, with `=`, `!=`, `<>`, `<`, `<=`, `>`, `>=`, `IS [NOT] NULL`, `AND`, `OR`, `NOT`, and parentheses |
| `--sort KEYS` | Sort on columns, each optionally `asc` or `desc` and `nulls first` or `nulls last` |
| `--distinct [KEYS]` | Keep the first row of each key, or of each distinct row |
| `--group KEYS --agg AGGREGATES` | Group with `count(*)`, `count`, `sum`, `min`, `max`, and `avg`, each optionally `as name` |
| `--join FILE --join-schema SPEC --on PAIRS --mode MODE` | Merge join on `left = right` pairs, `MODE` being `inner` (default), `left`, `right`, `full`, `left-semi`, `right-semi`, `left-anti`, or `right-anti` |
| `--hash` | Join the unsorted inputs with a hash join instead of sorting both for a merge join |
| `--join FILE --join-schema SPEC --mode intersect\|union\|except` | Set operation over every column of two inputs with the same column types, so it takes no `--on` |
| `--in-stream` | Remove duplicates or group in InStream after a sort, instead of inside the sort |
| `--select COLUMNS` | Keep and reorder columns, with `left.name` and `right.name` after a join |
| `--output FILE` | Write a new `.csv`, `.tsv`, or run file instead of printing, which appears only after a successful run |
| `--memory BYTES`, `--stats` | Set the budget (default `MEMORY_SIZE`, 100 MB), and print the measurements to standard error |
| `--no-header`, `--no-witness` | Read and write CSV without a header line, and run without witnesses |
| `--no-offset-coding`, `--no-cache-runs`, `--no-read-ahead` | Turn off offset-value coding, cache-sized runs, or read-ahead. Rows, runs, and bytes written never change |

In CSV, an empty unquoted field is NULL and `""` is an empty string. Argument errors, including a flag given twice, exit with 2 before anything runs, and a failure while running, such as a malformed record, exits with 1 after the rows printed so far.

### SQL

`Test.exe sql` opens a shell, and `-f SCRIPT` or `-c STATEMENT` run scripts and statements instead. Databases are folders under `--data DIR` (default `rqe-data`), and each table is a CSV file with a schema file beside it, so tables can be read or edited by hand.

```sql
CREATE DATABASE school;
USE school;
CREATE TABLE students FROM 'students.csv';
CREATE TABLE grades (id INTEGER NOT NULL, course INTEGER, grade TEXT);
INSERT INTO grades VALUES (1, 764, 'A'), (2, 540, NULL);
SELECT s.name, COUNT(*) AS taken FROM students s JOIN grades g ON s.id = g.id
  WHERE g.grade IN ('A', 'B') GROUP BY s.name HAVING COUNT(*) > 1 ORDER BY taken DESC LIMIT 10;
UPDATE grades SET grade = 'B' WHERE grade IS NULL;
SELECT * FROM grades INTO 'grades_copy.csv';
```

- **Statements:** `CREATE` and `DROP DATABASE`, `USE`, `SHOW DATABASES`, `SHOW TABLES`, `DESCRIBE`, `CREATE TABLE` with `INTEGER`, `DOUBLE`, `TEXT`, or `BOOLEAN` columns, or synonyms such as `BIGINT`, `REAL`, and `VARCHAR`, and `NOT NULL`, `UNIQUE`, or `PRIMARY KEY`, `DROP TABLE`, `INSERT INTO ... VALUES` or `SELECT`, `UPDATE`, and `DELETE`.
- **Queries:** `SELECT [DISTINCT]` with `*`, expressions, and `AS`, `INNER`, `LEFT`, `RIGHT`, and `FULL [OUTER] JOIN` on equalities, comma joins with equalities in `WHERE`, `GROUP BY` on expressions or select aliases with `COUNT`, `SUM`, `MIN`, `MAX`, `AVG`, and `COUNT(DISTINCT ...)`, `HAVING`, `ORDER BY` with `ASC`, `DESC`, and `NULLS FIRST` or `LAST`, `LIMIT` and `OFFSET`, `UNION [ALL]`, `INTERSECT`, `EXCEPT`, and `INTO 'file.csv'`, which writes tabs for a `.tsv` file.
- **Conditions and expressions:** Comparisons, `AND`, `OR`, `NOT` under three-valued logic, `IS [NOT] NULL`, `BETWEEN`, `IN` with a list or a subquery, `LIKE` with `%` and `_`, `EXISTS`, `ANY` and `ALL`, scalar subqueries, `CASE`, arithmetic, `||`, `ABS`, `ROUND`, `LOWER`, `UPPER`, `TRIM`, `LENGTH`, `COALESCE`, `NULLIF`, and `ROWNUM`.
- **Plans:** Conditions on one table move below the joins. Joins sort both inputs for a merge join, or hash with `.join hash` or `--hash`, and an `INTEGER` key meeting a `DOUBLE` key is compared as `DOUBLE`. `IN` with a column on its left and `EXISTS`, in conditions joined by `AND`, become semi and anti joins, and every sort, join, grouping, and filter runs between witnesses unless `.witness off` or `--no-witness`.
- **Type inference:** `CREATE TABLE t FROM 'file'` reads a `.csv` or `.tsv` file with a header line. Each column's type comes from its first non-empty value: `true` or `false` in any case make it `BOOLEAN`, a whole number that fits 64 bits `INTEGER`, another number `DOUBLE`, and anything else `TEXT`. Inferred columns are nullable, and a later row that does not fit its column's type stops the load with its line number before the table exists. A file with a header and no rows is rejected, since its types cannot be inferred. Explicit columns, `CREATE TABLE t (...) FROM 'file'`, override inference.
- **Changes:** `INSERT`, `UPDATE`, and `DELETE` write the new table to a scratch file that replaces the old one only once types, `NOT NULL`, and `UNIQUE` hold, so a failed statement leaves the table as it was. Their conditions and values may use subqueries, which run once and see the table as it was before the change.
- **Shell commands:** `.help` lists them with examples. `.mode table|csv|tsv` sets how results print, `.output FILE` sends them to a new file, tab-separated for `.tsv`, and `.import`, `.read`, `.timer`, `.witness`, `.join`, and `.memory` cover the rest.
- **Measurements:** `.stats on` or `--stats` prints, after each statement, its time, rows scanned and returned, row and key comparisons, bytes read and written, and peak memory against the budget. Then comes a line per sort with its runs, merges, and log₂(N!) bound, and per hash join with its partitions, in color on a terminal unless `NO_COLOR` is set.
- **Limits:** `ORDER BY` treats NULL as the smallest value, as SQLite does, so NULLs come first ascending and last descending unless `NULLS FIRST` or `LAST` says otherwise. This is only the SQL default, and the C++ `Sort` keeps its own default of NULLs last. Integer division truncates and division by zero gives `NULL`, as in SQLite. `LIKE` matches case. `ROWNUM` numbers rows before `ORDER BY`, as in Oracle. Set operations apply left to right. A query's `DISTINCT` aggregates must all be `DISTINCT` over one expression. Joins need at least one equality, and outer joins only equalities, in `ON`. A subquery that refers to the outer query is supported as `EXISTS` in the `WHERE` condition of a `SELECT`, joined by `AND`, without `GROUP BY`, `HAVING`, aggregates, or `LIMIT`. Any other `IN`, `ANY`, or `ALL` subquery runs once, and an `IN` list from it holds up to 10,000 values outside the budget, and strings a condition makes while it decides one row are not charged to it either.

### Make Targets

| Target | Purpose |
|---|---|
| `make`, `make test` | Build everything and link `./Test.exe`. Run every test suite |
| `make configure` | Configure `BUILD_DIR` without building |
| `make clean` | Remove CMake build trees (`build`, `build-*`, `cmake-build-*`, `out/*`, `BUILD_DIR`) and the `./Test.exe` link, then reconfigure `BUILD_DIR` so `compile_commands.json` stays current |
| `make test-unit` | Component tests |
| `make test-sort` | Comparator, merge sort, loser tree, Sort, and the sort commands |
| `make test-grouping` | Duplicate removal and grouping in Sort and InStream |
| `make test-join` | MergeJoin and HashJoin joins, set operations, and their witnesses |
| `make test-sql` | The SQL parser, the shell over scripts with exact expected output, the `sql` command, and random queries checked against SQLite |
| `make test-witness` | Witnesses, including rejection of tampered results |
| `make test-boundaries` | Every operator over the boundary-input matrix |
| `make test-queries`, `make test-query-1` ... `test-query-6` | The example queries' tests, together or one at a time |
| `make test-storage` | Codec, run files, CSV, file scans, read-ahead, and result writing |
| `make test-driver` | Driver commands, exit codes, and the targets below |
| `make sort-in-memory` | Sort 1,000 rows at the full budget, entirely in memory |
| `make sort-spill` | Sort 20,000 rows under 64 KiB |
| `make sort-sweep` | Sweep the sort's boundaries at 1 MiB |
| `make sort-sweep-full` | Sweep at 100 MB up to 700,000 rows, about 15 seconds in Release |
| `make sort-distributions` | Sort 50,000 rows in 1 MiB per key distribution, where presorted and constant keys show `chained_runs` and one final merge input |
| `make sort-coding` | Sort 50,000 duplicate-heavy rows in 1 MiB with and without offset-value coding |
| `make sort-cache` | Time 200,000 rows in memory with and without cache-sized runs, in Release |
| `make sort-read-ahead` | Time 300,000 rows in 2 MB with and without read-ahead on the modeled SSD, about 20 seconds in Release |
| `make query-1` ... `make query-6`, `make queries-spill` | Each example query on its sample data. Every query on generated data under budgets where every sort spills |
| `make demo-run` | Group the example employees CSV by department |
| `make sql` | Open the SQL shell on databases kept in `rqe-data` |
| `make demo-sql` | Run `examples/sql/company.sql`, which creates, queries, and changes tables from the example CSV files |
| `make demo-joins` | Run all eight join modes over the example employees and departments |
| `make demo-hash-joins` | Run the eight join modes again as hash joins, whose rows match the merge joins' in another order |
| `make join-bench` | Time a hash join and a sort-merge join of 100,000 by 100,000 rows in 4 MB, in Release |
| `make demo-set-ops` | Run intersect, union, and except over `examples/data/offices_2025.csv` and `offices_2026.csv` |
| `make demo-scan`, `demo-sort`, `demo-witness`, `demo-file-sort` | The twenty-row and file demonstrations |

`make help` lists every target. `BUILD_DIR`, `BUILD_TYPE`, `JOBS`, and `DRIVER_LINK` set the build directory, configuration, parallelism, and driver link.

### Test Kit Adapter

`adapter/` runs a test kit that builds queries from fixed plan classes (`ScanPlan`, `SortPlan`, `InStreamPlan`, `MergeJoinPlan`, `HashJoinPlan`, `FilterPlan`, `WitnessPlan`, `WritePlan`) against this engine. [adapter/README.md](adapter/README.md) maps each plan onto the engine and gives the command and the tests.

## Example Queries

The queries run over `students(id, name, year)`, `enrollment(id, no, grade)`, and `courses(no, title)`, with duplicate, unmatched, and NULL ids, NULL years and grades, and an enrollment in an unknown course, and over `T(A INT64, B STRING)`, with NULLs in both columns and a group whose `A` values are all NULL. The driver checks every output row, and `ROWS MEMORY_BYTES` runs the same plans over generated relations of any size.

| Command | Query | Result on the sample data |
|---|---|---|
| `query-1` | `FROM students s, enrollment e WHERE s.id = e.id` | 9 rows. The two students with id 2 each pair with both id-2 enrollments |
| `query-2` | `... WHERE s.year = 'junior' AND e.grade = 'D' AND s.id = e.id` | 3 rows: Ann 540 D, Bea 764 D, Cy 540 D. Each input is filtered before it is sorted |
| `query-3` | `FROM students s LEFT JOIN enrollment e ON s.id = e.id` | Query 1's 9 rows plus Ed, who has no enrollments, padded with NULLs |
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

After `make`, `c++ -std=c++20 -pthread -Iinclude join.cpp build/librqe.a -o join && ./join` prints `Al bought pen`, `Al bought ink`, and the peak memory charged to the 1 MiB budget. `examples/query_plans/witnessing.hpp` wraps operators in witnesses with `witnessed_sort`, `witnessed_in_sort`, `witnessed_in_stream`, `witnessed_join`, and `witnessed_hash_join`, and `examples/query_plans/` holds complete plans with filters, grouping, and two-level joins.

## Design

### Plans and Iterators

A `Plan` is an immutable description that creates independent iterators. An `Iterator` runs `open()`, then `next(row)` until it returns false, then `close()`, and may implement `release_memory(bytes)` to give back rows it holds. Iterators borrow an `ExecutionContext` that owns the memory budget, statistics, and temporary directory. The three-way join of `query-4`, without its witnesses:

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

### Memory Accounting

Budgeted allocators charge every row, string, buffer, run descriptor and its path, loser tree, join group, and witness structure before allocating it. A request beyond the budget fails with `std::bad_alloc` before allocating, and run and CSV files bypass the C library's stream buffers. Plan and iterator objects, schemas, error messages, the standard output buffer, the read-ahead thread's stack, and statistics are not charged, so the budget bounds accounted memory, not process RSS. The driver caps every budget at `MEMORY_SIZE` from `include/MemHierarchy.h` (100 MB).

An operator holding rows between calls, such as a finished sort feeding a join, spills them through `release_memory` when a sibling needs memory, unless a run would free less than twice its own bookkeeping. A merge join asks its left input to release all it holds beyond half the budget before opening its right input, and a sort short of memory asks its input before it spills.

### External Merge Sort

Sort admits rows while the budget covers the row, scratch, a run writer, and the next row. When memory fills, it stably spills a sorted prefix of the batch that frees at least twice what merging that run will cost, each spill as large as all earlier ones, so runs quickly reach batch size. A run's position is its tie order, which keeps the sort stable. At the end of input the rows still in memory join the final merge directly, after spilling as many as the earlier runs hold and the merge's readers need, so bytes written grow with the excess over memory.

Fan-in comes from the largest row seen and is capped at a quarter of the open-file limit after a reserve of sixteen. When runs outnumber the final fan-in, contiguous windows, which keep stability, merge first, sized so every later merge uses the full fan-in and chosen to rewrite the fewest bytes. Once run descriptors would take an eighth of the budget, Sort also merges during run formation, each time taking the window that rewrites the fewest bytes per run removed. Run descriptors are charged for their paths, so a long temporary directory leaves room for fewer runs at budgets of a few tens of KiB. Fan-in estimates bound each input's worst case, so a merge they rule out at the smallest buffers is still tried, and the budget rejects it only if it really does not fit. The final merge streams from a loser tree to the consumer.

### NULL Ordering

Sort keys put NULLs after every value by default, in ascending and descending keys alike, and `nulls first` (`NullOrder::First` in C++) puts them first. Sort, grouping, and merge join compare keys the same way. As in SQLite, NULL keys never match in a join, duplicate removal, grouping, and set operations treat NULLs as equal, and `COUNT(column)` skips NULLs, so an all-NULL group counts zero.

### Grouping, Joins, and Set Operations

Grouping moves rows through three formats: input rows, intermediate rows holding partial states (a count, a sum, a `MIN` or `MAX`, or `AVG`'s sum and count), and output rows. Inside `Sort`, tied keys collapse before any spill, runs hold intermediate rows, and merges combine them. `InStream` holds one group at a time and rejects input that goes backwards on its key. Distinct keeps each key's first row.

`MergeJoin` buffers the right side's key group and replays it for each matching left row, moving a group that outgrows memory to a run file. Outer joins pad the missing side with NULLs and make its columns nullable. Set operations use DISTINCT semantics and keys covering every column. InStream and MergeJoin need input sorted with the key's directions and NULL order.

`HashJoin` joins unsorted inputs in every join mode, see [Hash Join for Unsorted Inputs](#hash-join-for-unsorted-inputs).

### Runtime Verification

A witness pair shares state across one operator: the input witness summarizes what goes in, and the output witness checks what comes out and fails the plan at end of input on any mismatch. Fingerprints are 64-bit FNV-1a hashes, so a mismatch proves an error and a matching sum is strong evidence. Bit-vector filters, which only check that kept values occur in the input, are weaker evidence that thins as they fill.

| Operator | Output witness checks |
|---|---|
| Sort | Key order and preservation of every input row |
| Distinct, grouping | Strictly increasing keys, row counts and integer `SUM`s reconciled with the input exactly and weighted by the key hash and its square, counts within their group's range, NULL results exactly where a group has no values, and kept rows and `MIN`/`MAX` values that occur in the input |
| InStream distinct, grouping | Also each group exactly: the kept row is the group's first, counts and sums are exact, floating-point `SUM` and `AVG` match bit for bit with any NaN matching any NaN, and `MIN`/`MAX` are the true extremes |
| Filter | Output equal to the input rows that satisfy the predicate |
| Project | Output equal to the input rows' chosen columns |
| MergeJoin | Joined pairs, including which rows pair, unmatched, semi, anti, and set rows, predicted from both inputs' key groups |
| HashJoin | The same facts, from a summary of each input row spooled to a run file and sorted by key once the output ends |

Witnessed distinct and grouping compute hidden counts, a row count per distinct row and `COUNT(*)` and `COUNT(column)` per group, which a witnessed projection removes afterwards. `with_witness_counts` in `include/rqe/operator/witness.hpp` adds them, and `witnessed_in_sort` and `witnessed_in_stream` build the whole arrangement. The reconciled sums are linear checks that catch any error within one group and independent errors with high probability, but correlated errors across groups can cancel, so a match is evidence, not proof. InStream emits each group right after reading it, so its witness recomputes every aggregate in the same order, holding at most one finished group.

A hash join's rows come in any order, so its input witnesses spool a summary of each row with a non-NULL key, two key hashes, its side, and its fingerprint, to a run file, and settle NULL keys at once as unmatched. When the output ends, the output witness sorts the spool with the engine's own sort and checks each key group as the merge join's witness does. Two keys share a group only if both a 64-bit and a 61-bit hash collide. The spool shares the budget but not the join's statistics, and the witness holds back up to a sixteenth of the budget for its sort.

### Conditions, CSV, and Run Files

Conditions compare a column with a literal of its type, or two columns of one type, combined with `AND`, `OR`, and `NOT` under three-valued logic, and a filter passes only rows whose condition is true. Doubles compare as sorts order them, so NaN equals NaN and is greater than every number. `Condition` in `include/rqe/expression/condition.hpp` is the C++ interface, where `Condition::contains` also tests for a substring, and `include/rqe/expression/parse.hpp` parses the text forms into conditions, keys, column lists, aggregates, and schemas.

CSV follows RFC 4180, with LF or CRLF line ends, and a leading UTF-8 byte-order mark is skipped. Fields must parse as their column's type, a header must name the schema's columns, and a record with extra fields is rejected. The writer quotes only when needed and writes doubles in shortest exact form, so files read back to the same rows. Output files appear only after a successful run and never replace an existing file.

Run files are versioned and schema-checked: a header with the column types, length-prefixed records with FNV-1a checksums, and a footer with row and byte totals. Readers reject truncation, trailing bytes, and checksum or schema mismatches, and `file-sort` publishes its result only after a successful run.

## Testing

The example queries, the boundary-input matrix, and the driver's sort and query commands run every operator between witnesses. Operator tests compare results with independent oracles (`std::stable_sort`, maps for groups, nested loops for joins, set algebra) and check that peak accounted memory stays within the budget, nothing stays charged after close, and spilling tests leave no run files. Negative tests drop, duplicate, reorder, re-pair, or forge rows, counts, and aggregates, including NULL results and a key lost among 100,000, and require each witness to reject them for the stated reason. Others cover malformed run files, failures midway, reopening, and early termination.

The boundary-input matrix (`make test-boundaries`) runs Sort, distinct and grouping in both placements, every join mode, and every set operation at 64 KiB over the inputs below, while other suites cover 16 KiB to 100 MB.

- Sizes 0, 1, 2, 3, 7, 10, 29, 100, 576, and 1000
- Random, ascending, descending, duplicate-heavy, constant, and partly NULL keys
- A single-column key and a compound key mixing ascending NULLs-first and descending NULLs-last columns, with NULLs in both
- Each key form's largest in-memory input with one row less and one more (no runs at the fit, a spill past it), and its largest single-merge input and one more (an intermediate merge past it), with every size up to it merging in one step
- The same two boundaries for each in-sort distinct and grouping plan, and inputs with few keys, which must never spill
- Presorted and constant keys, whose runs must form one chain read as a single merge input, in Sort and in in-sort distinct and grouping
- Join inputs that are empty, single rows, small, at the memory fit, and beyond it, and for every mode that pairs rows the largest right key group held in memory and one row more. The hash join's own tests cover empty, single-row, and memory-boundary inputs
- Join and set results in the key order each mode promises, with right and full outer rows ordered by whichever side is present

The driver tests check every distribution and both key forms, in memory, spilling under 64 KiB, and across many runs under 1 MiB, against their reports: run sizes add up to the reported sums, written and resident rows add up to the input, and comparisons stay within 1.15 times log2(N!), 0.15 times for keys in order, and 1.25 times for unordered input many times the budget (10,000 rows under 32 KiB, 50,000 under 64 KiB). Sort tests also cover keys up to an eighth of the budget wide and rows so wide that few fit, and query tests run joins where every sort spills. Each extension's tests are listed in its section, and [adapter/README.md](adapter/README.md) shows witnesses catching broken operators in the test kit.

The SQL tests run scripts through the shell in process and compare their exact output, including the same queries at 64 KiB with hash joins, constraint failures that must leave tables unchanged, and error positions. `tests/sql/oracle.py` generates tables and random queries across joins, grouping, subqueries, and set operations, runs each under three shell settings, and compares the rows with SQLite's. It needs Python 3 with SQLite 3.30 or later, and `--seed` and `--queries` run more. Every test runs with `TMPDIR=/tmp`, because sorts at a few KiB charge each run for its path and the tests check how they spill and merge, and the driver tests point it at directories of their own under the build tree. The `make_targets` test runs every feature, query, and demo target except `sort-sweep-full`, requires its exact PASS lines or the rows in `tests/fixtures/make_targets/`, and checks that `make` links a working driver. It shares the build directory, so it runs alone.

For a sanitizer build:

```sh
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-asan --parallel
ctest --test-dir build-asan --output-on-failure
```

ThreadSanitizer (`-fsanitize=thread`) checks the read-ahead thread, except that `csv_test` cannot link, because both replace the global `operator delete`, and so `make_targets` fails.

## Extra Credit

Five of the six extensions are implemented. Offset-value coding, cache-sized runs, and read-ahead are on by default and switch off for comparison. Adaptive sorting is always on. The hash join runs with `--hash` or `HashJoinPlan`. Each has its limits under [Partial](#partial).

Measurements are from macOS with the default temporary directory, timings in Release as medians of five runs, and counts at small budgets shift slightly with the temporary path's length.

| Extension | Status |
|---|---|
| [Adaptive sort for presorted input](#adaptive-sort-for-presorted-input) | Implemented |
| [Offset-value coding](#offset-value-coding-for-key-comparisons) | Implemented |
| [Cache-sized runs in memory](#cache-sized-runs-in-memory) | Implemented |
| [Asynchronous read-ahead and forecasting](#asynchronous-read-ahead-and-forecasting) | Implemented |
| [Hash join for unsorted inputs](#hash-join-for-unsorted-inputs) | Implemented |
| Merge sort across memory, SSD, and HDD tiers | Not implemented |

### Adaptive Sort for Presorted Input

- **In memory:** The merge sort first scans a batch for ordered stretches and reverses falling ones in place, keeping ties in order. With at most one stretch per 64 rows it merges the stretches instead of sorting, so keys that never fall, or never rise, take one comparison per row. On random keys the scan stops early, at about two comparisons per stretch.
- **Beyond memory:** A run whose first key is at or above the previous run's last key, or whose last key is strictly below its first key, extends that run's chain. The final merge reads a chain as one input, forward or reversed, so presorted input needs no intermediate merge while run descriptors fit in their eighth of the budget. The strict falling test keeps tied rows in input order, and rows still in memory at the end join a chain they continue.
- **Bounded cost:** Chaining keeps only the key columns of the newest run's first and last rows and reserves nothing, so until its first spill a sort uses memory as without it. It switches off when four such copies would take over an eighth of the budget, when sixteen of the widest rows no longer fit, or when memory runs short. Chains that outnumber the final fan-in are dropped.

```sh
./build/Test.exe sort 200000 1048576 ascending   # chained_runs above zero and final_fan_in=1
./build/Test.exe sort 200000 1048576 random      # no chains and one intermediate merge, for comparison
make sort-distributions                          # every key distribution with a compound key
```

Against the engine before adaptive sorting was added:

| Input | Comparisons | Intermediate merges | Final merge inputs | Bytes written |
|---|---|---|---|---|
| 200,000 ascending rows in 1 MiB | 200,000 instead of 2,221,919 | 0 instead of 1 | 1 instead of 28 | 19.8 MB instead of 32.6 MB |
| 200,000 descending rows in 1 MiB | 200,001 instead of 1,835,051 | 0 instead of 1 | 1 instead of 28 | 19.8 MB instead of 32.6 MB |
| 200,000 random rows in 1 MiB | 3,638,995 instead of 3,631,524 | 1, unchanged | 28, unchanged | 32.5 MB instead of 32.6 MB |
| 2,000 ascending or descending rows in memory | 1,999 instead of 10,864 and 11,088 | none | none | none |
| 2,000 random rows in memory | 19,471 instead of 19,395 | none | none | none |

Random input pays 0.2 to 0.4% more comparisons for the scan. Tests, under `make test-sort`:

- One comparison per row on seven monotone shapes with ties kept in order, and chains rising and falling, with ties, valleys, peaks, and early merges.
- One chain and no intermediate merge for presorted and constant keys in the boundary-input matrix, in Sort and in in-sort distinct and grouping, and presorted driver sorts within 0.15 times log2(N!).
- Wide keys, wide rows, and a late wide grouping key sort under the budgets that sufficed without chaining, which switches off for them.

### Offset-Value Coding for Key Comparisons

Sort carries each row's offset, the first key column where it differs from the row before it in sorted order, or the column count when the keys are equal.

- **Comparing:** Two rows coded against the same row compare by offsets alone when these differ, the larger offset sorting first, and tie when both equal the column count. Otherwise they read key columns only from the offset on, and either way the loser's new offset comes for free.
- **Throughout Sort:** The in-memory merge sort and its stretch scan produce offsets, the loser tree keeps losers coded against the winner, run files keep each offset in the top byte of the record's length word, and early merges and chains carry them on.
- **Grouping:** Distinct and grouping inside Sort detect equal keys from offsets alone, so they compare fewer rows, not just fewer columns.
- **Identical I/O:** Offsets take one byte per row, plus as much scratch while a batch sorts, only from free memory, and give way to any allocation that needs it, so spills, merges, bytes written, and output are identical without coding. Rows kept in memory for the final merge and keys of 255 or more columns sort without codes.

```sh
make sort-coding                                                   # both sorts below
./build/Test.exe sort 50000 1048576 duplicates compound           # offset_decided_comparisons above zero
./build/Test.exe sort 50000 1048576 duplicates compound uncoded   # the same sort without coding
```

Against `uncoded`. The query rows compare with the engine before coding, since `query-N` has no switch:

| Input | Row comparisons | Key columns read | Settled by offsets alone | Bytes written |
|---|---|---|---|---|
| 50,000 duplicate-heavy rows in 1 MiB, compound key | 715,497, unchanged | 506,675 instead of 1,082,603 (53% fewer) | 259,001 | 4.95 MB, unchanged |
| The same with a single-column key | 708,192, unchanged | 139,660 instead of 708,192 (80% fewer) | 568,532 | 4.95 MB, unchanged |
| 20,000 rows with NULL keys in 64 KiB, compound key | 254,144, unchanged | 259,143 instead of 291,098 (11% fewer) | 0 | 5.56 MB, unchanged |
| 50,000 random rows in 1 MiB | 735,750, unchanged | 735,750, unchanged | 0 | 4.95 MB, unchanged |
| `query-5 in-sort 20000 65536`, grouping inside Sort | 239,355 instead of 303,103 (21% fewer) | 208,190 instead of 303,103 (31% fewer) | 31,165 | 2.77 MB, unchanged |
| `query-6 in-sort 20000 65536`, distinct inside Sort | 317,325 instead of 410,216 (23% fewer) | 281,989 instead of 508,779 (45% fewer) | 53,338 | 4.50 MB, unchanged |

NULL keys share their first column, so they save reads without being settled by offsets, and random keys differ in their first column, so they gain nothing. Peak memory rises by 5,507 bytes at 1 MiB. Tests, under `make test-sort` and `make test-storage`:

- Coded comparisons match full ones, loser's offset included, over 20,000 random four-column key pairs with NULLs, both directions, and both NULL orders.
- The merge sort, the loser tree over coded, plain, and mixed sources, and run files produce, merge, store, and checksum correct offsets, with the same comparisons and fewer key columns read.
- Spilling, chained, and grouping sorts give identical rows and bytes written with and without coding, and the driver requires the same comparisons, runs, merges, and writes.

### Cache-Sized Runs in Memory

A batch larger than the processor cache, `CACHE_SIZE` in `include/MemHierarchy.h` (1 MB), is sorted as runs of as many rows as fit in the cache, each sorted while it stays there, and then merged at once through a tree of losers that keeps offset-value codes and gives ties to the earlier run. That replaces the merge sort's passes over the batch beyond the cache with one. The merge's bookkeeping, a few words per run, is used only when it fits in the budget, so spills, merges, bytes written, and output are identical without it, and peak memory rises by at most that bookkeeping. Batches within the cache, which covers every budget under about 1 MB, and presorted input sort as before.

```sh
make BUILD_DIR=out/release BUILD_TYPE=Release sort-cache    # sort-bench 200000 100000000
./out/release/Test.exe sort 200000 100000000 random          # cache_runs above zero
./out/release/Test.exe sort 200000 100000000 random uncached # the same sort with whole batches
```

Measured with `sort-bench`. Over three repeats each gain stayed between about 4% and 10%, so treat the times as indicative:

| Input | Cache-sized runs | Median time | Row comparisons | Bytes written |
|---|---|---|---|---|
| 200,000 random rows in memory | 62 | 189 ms instead of 204 ms (7% faster) | 3,275,913 instead of 3,272,870 (0.1% more) | none |
| 200,000 duplicate-heavy rows in memory | 62 | 115 ms instead of 125 ms (8% faster) | 3,155,505 instead of 3,150,347 (0.2% more) | none |
| 1,500,000 random rows in 100 MB, spilling | 511 | 2,575 ms instead of 2,689 ms (4% faster) | 30,609,150 instead of 30,473,105 (0.4% more) | 148.5 MB, unchanged |

The gain is modest because the budget limits a batch to a few hundred thousand rows, where the whole-batch sort makes only a few passes beyond the cache. Tests, under `make test-sort`:

- Exactly the whole-batch order and offsets, ties included, for run sizes from two rows to more than the input, on random, rising, falling, and constant keys, and one comparison per row for presorted input.
- Identical rows, bytes written, runs, and merges on and off, in memory, spilling, and with distinct, a fallback to the whole-batch sort when the budget holds only that, and witnessed orders in `sort-bench` before timing.

### Asynchronous Read-Ahead and Forecasting

- **Forecasting:** An input's buffer runs out just after its last whole row leaves the merge, and rows leave in key order, so the input whose last buffered row has the smallest key needs a block first, ties going to the earlier input. Forecasts compare those key fields in place, counted apart from the merge's comparisons. Each spare an input frees goes to the next input forecast to run out, so while every input is open each block after a run's first is read ahead.
- **Same memory:** The merge's planned buffers become one smaller buffer per input plus up to four spare buffers, never more than the inputs, so fan-in, runs, comparisons, bytes written, and output are identical to reading on demand, as are bytes read unless a consumer stops early, and peak memory never rises. Merges whose buffers would fall below 4 KiB, as every merge at 64 KiB, read on demand, and spares are freed as inputs end.
- **One background thread per merge:** It touches a spare and its input's file only while a block is in flight, which the merge waits out. An early close waits for blocks in flight and frees every buffer, a failed read fails its input when taken, and a thread that cannot start leaves the merge reading on demand.
- **Modeled devices:** `include/MemHierarchy.h` models an SSD with 100 µs latency and 200 MB/s and an HDD with 5 ms and 100 MB/s. The driver's `ssd` and `hdd` options time every run file transfer by them, since the real file system's cache serves fresh runs at memory speed.

```sh
make BUILD_DIR=out/release BUILD_TYPE=Release sort-read-ahead                    # read-ahead-bench 300000 2000000 random compound ssd
./out/release/Test.exe sort 300000 2000000 random compound ssd                  # prefetched_blocks above zero
./out/release/Test.exe sort 300000 2000000 random compound ssd synchronous      # every block read on demand
```

Measured with `read-ahead-bench`:

| Input | Run files | Blocks read ahead | Median time |
|---|---|---|---|
| 300,000 random rows in 2 MB, compound key, 61 runs, 1 intermediate merge, final fan-in 30 | Modeled SSD | 1,589 of 1,651 | 1,319 ms instead of 1,667 ms (21% faster) |
| The same | Real file system | 1,589 of 1,651 | 515 ms instead of 507 ms (1 to 2% slower) |
| The same, measured once | Modeled HDD | 1,589 of 1,651 | 18.3 s instead of 18.2 s (0.6% slower) |
| 300,000 random rows in 10 MB, 15 runs | Modeled SSD | 135 of 150 | 738 ms instead of 837 ms (12% faster) |

The bench requires identical rows, comparisons, and bytes both ways, and the blocks not read ahead are each run's first. Spills still wait for their writes, and under the modeled HDD the smaller buffers need 14% more transfers, which cancels the gain. Tests, under `make test-sort` and `make test-driver`:

- In-place forecasts order 300 rows with NULLs, NaN, signed zeros, infinities, extreme integers, and high-byte strings exactly as the comparator does, under five mixed keys.
- Merges of 1 to 17 runs with one to four spares, and sorts with intermediate merges, chains, and distinct, match reading on demand in rows, comparisons, runs, and bytes, and a merge followed row by row never exceeds the on-demand peak.
- Early close with blocks in flight on a slow device, a file that shrinks under its reader, and extra readers end cleanly with every buffer freed, and the driver compares sorts with and without `synchronous` and witnesses both in `read-ahead-bench`.

### Hash Join for Unsorted Inputs

`HashJoinPlan` takes MergeJoinPlan's arguments and gives its rows in every join mode, in no particular order, from inputs in any order, so neither input needs a sort.

- **Build and probe:** The right input fills a hash table and each left row probes it. A bucket's chain holds each distinct key once, with a list of the rows that repeat it, so a probe compares its key once and stops at the first match. Keys hash as comparisons see them, so -0.0 joins 0.0 and NaN joins NaN, as in the merge join, and a match is confirmed by comparing the keys.
- **Partitions beyond memory:** Rows go to partitions by key hash. When the table outgrows memory, the largest partition in memory moves to a run file, and later rows of that partition on either side follow it. Each spilled pair of partition files is joined by a later pass under a fresh hash seed, which builds on the smaller side, so roles reverse whenever the left side is smaller, and partitions again if it still does not fit.
- **Keys hashing cannot split:** A spilled partition whose rows on one side all share one key joins chunk by chunk. Rows of the other side that match the key gather in memory and pair with the shared key's file, read once per chunk, and the rest come out as unmatched. Recursion stops with an error after 64 passes, which needs keys that keep colliding under 64 seeds.
- **Every join mode:** Outer, semi, and anti joins flag the build rows that matched and output them, or the rest, after the probe. A NULL key never matches: a probe row with one leaves at once as unmatched, and a build row with one, kept only when the mode outputs it, waits in a partition of its own. Set operations stay with MergeJoin.
- **Shared memory:** Each pass plans from seven eighths of the memory free when the join opens. `release_memory` moves partitions still in memory to run files, whose per-row match flags keep outer joins correct, and a single-key partition fills each chunk to at most half its allowance, so an operator above can take memory back while the chunk pairs.

```sh
make BUILD_DIR=out/release BUILD_TYPE=Release join-bench   # join-bench 100000 4000000
./out/release/Test.exe join-bench 200000 100000000         # both joins in memory
make demo-hash-joins                                       # the eight modes over the example employees and departments
./build/Test.exe run --input examples/data/employees.csv \
  --schema "id:int64,name:string,dept:string?,salary:double?" \
  --join examples/data/departments.csv --join-schema "dept:string,floor:int64" \
  --on "dept = dept" --mode full --hash --stats
```

Measured with `join-bench` after witnessed runs of both joins gave the same rows, on as many distinct keys as rows unless stated:

| Input, rows a side | Spilled partitions | Median time | Row comparisons | Bytes written |
|---|---|---|---|---|
| 200,000 in 100 MB, in memory | none | 223 ms instead of 535 ms (58% faster) | 199,625 instead of 7,760,631 | none instead of 12.2 MB |
| 100,000 in 4 MB, `make join-bench` | 14, one pass deep | 237 ms instead of 294 ms (19 to 21% faster) | 99,684 instead of 3,640,146 | 17.2 MB instead of 17.8 MB |
| 200,000 in 1 MB | 196, two passes deep, 93 built on the left | 889 ms instead of 893 ms (within 1%) | 198,575 instead of 7,874,962 | 71.1 MB instead of 73.5 MB |
| 100,000 on 1,000 keys in 100 MB, 10 million rows out | none | 3,135 ms instead of 2,475 ms (26 to 31% slower) | 199,000 instead of 3,491,630 | none, as for the merge join |

In memory the hash join skips both sorts and their comparisons, and peaks at 59.5 MB where the two sorts reach 94.6 MB. Once it partitions it writes about as much as the sorts' runs, so its gain shrinks as passes deepen. With many rows per key the output dominates, and a key's rows scattered through the table cost more than the merge join's replayed group.

Tests, under `make test-join` and `make test-driver`:

- Every mode matches a map-based oracle in memory and at 64 and 32 KiB, two passes deep with reversed roles, through single-key partitions, with NULL keys, on empty and single-row inputs, with build sides just inside and just past memory, and under three seeds, within the budget and leaving no run files. Signed zeros, NaNs, and two-column keys give the merge join's rows down to 16 KiB.
- Releasing memory every 200 rows moves partitions mid-probe without changing any mode's rows, and a single-key partition gives back memory while it pairs.
- Semi and anti joins match the oracle with thousands of rows on one key, in memory and at 64 KiB.
- The witness accepts every mode, in memory and spilled, and rejects dropped, duplicated, forged, and re-paired rows and wrong unmatched, semi, and anti rows, while reordered rows pass.
- `run --hash` matches the merge join in every mode, and in left and full joins with NULL keys at 64 KiB, and five injected join faults each fail several of these tests.
- 13 kit tests checked against SQLite cover every mode over unsorted 100,000-row tables, see [adapter/README.md](adapter/README.md).

## Troubleshooting

| Message | Cause and fix |
|---|---|
| `ERROR: std::bad_alloc` | The plan needs more memory than the budget, or a row is too large for a two-way merge. Raise `MEMORY_BYTES`. A few tens of KiB is the floor for multi-join plans, since each open sort needs merge buffers, and a long `TMPDIR` raises it, because each run is charged for its path |
| `Invalid arguments: ...` (exit 2) | A row count that is not a number, a budget of 0 or above `MEMORY_SIZE` (100,000,000), or an unknown option or command. See `Test.exe --help` |
| `Invalid run arguments: ...` (exit 2) | A flag, schema, condition, key, or aggregate did not parse or named an unknown column, and the message lists the columns. Write `left.name` or `right.name` for a column on both sides of a join. A flag given twice and `--on` with a set operation are also rejected |
| `CSV FILE line N: ...` | A wrong field count, an unparsable value, an empty value in a non-nullable column, or a stray quote. Fix the line, or mark the column nullable with `?` |
| `Run file: ...` | The file was truncated, changed while in use, or not written by this engine. Do not clean the temporary directory while queries run |
| `Witness ...` | An operator's result disagrees with its input, a defect or a corrupted file, and the message names the check |
| `Grouping witness needs COUNT(*)`, `Distinct witness output must end with the operator's row count column` | A witnessed grouping built in C++ lacks its hidden counts. Use `with_witness_counts`, `witnessed_in_sort`, or `witnessed_in_stream` |
| `MergeJoin left input is not sorted on its key`, `InStream input is not sorted on its key` | Sort each input on the same key, directions, and NULL order first |
| `Aggregate integer overflow` | An integer `COUNT` or `SUM` left the 64-bit range, reported instead of wrapping |
| `Result destination already exists` | `file-sort`, `file-demo`, and `run --output` never overwrite. Use a new path in an existing directory on a filesystem with hard links |
| `Too many open files` | The open-file limit is below about 24, or many operators hold files. Raise it with `ulimit -n` |
| `ERROR: Cannot write to standard output` (exit 1) | Standard output was closed, as when `head` stops reading, or rejected a write. Run files are still removed |
| `In-source builds are not supported` | Build in a separate directory, as `make` does |
| `rqe-*.run` files left behind | A process killed mid-sort cannot delete its runs. Delete them, and set `TMPDIR` to move runs elsewhere |
| Slow tests or sweeps | Run suites by label, such as `make test-sort`, since the boundary matrix is the longest, and sweep in Release |

## Configuration

- `include/MemHierarchy.h` models a 1 MB cache (`CACHE_SIZE`), 100 MB of memory (`MEMORY_SIZE`), and an SSD and HDD with 256 KiB and 4 MiB transfers, sized to keep latency near 7% and 11% of each. It sets cache-sized runs, the SSD page that caps I/O buffers, and the `ssd` and `hdd` timings, but no storage tiers yet. A header that leaves `SSD_PAGE_SIZE` without a value keeps the 256 KiB default page.
- `include/rqe/config/execution_defaults.hpp` sets defaults of 64 MiB of memory, a 1 MiB cache, and a 256 KiB page for contexts made in C++, and each `ExecutionContext` can set its own.

## Project Layout

```text
include/rqe/            Public interfaces: data, execution, operator, sort, grouping, storage, expression, sql
include/MemHierarchy.h  Cache, memory, and device sizes
src/                    Implementations
examples/query_plans/   Example plan builders, their relations, and the run pipeline
examples/data/          Example CSV files
examples/sql/           Example SQL scripts
tests/unit/             Component tests
tests/plans/            One test file per example query
tests/integration/      The boundary-input matrix over every operator
tests/cmake/            Driver command tests
tests/sql/              Random SQL queries checked against SQLite
tests/common/           Test support, including seeded synthetic scans
tests/fixtures/         Expected rows of the make targets and a placeholder MemHierarchy.h
adapter/                The test kit adapter and the engine sources the kit compiles
cmake/                  Build configuration
Test.cpp                Command-line driver
Makefile                Build, test, and demonstration targets
```

## References

- G. Graefe. Volcano: An Extensible and Parallel Query Evaluation System. IEEE Transactions on Knowledge and Data Engineering 6(1), 1994.
- G. Graefe. Implementing Sorting in Database Systems. ACM Computing Surveys 38(3), 2006.
- D. E. Knuth. The Art of Computer Programming, Volume 3: Sorting and Searching, 2nd edition. Addison-Wesley, 1998.
- W. M. Conner. Offset Value Coding. IBM Technical Disclosure Bulletin 20(7), 1977.
- G. Graefe and T. Do. Offset-Value Coding in Database Query Processing. EDBT, 2023.

## License

Released under the MIT License. See [LICENSE](LICENSE).
