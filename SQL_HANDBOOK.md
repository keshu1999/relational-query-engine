# SQL Handbook

Write SQL against your CSV files and run it on the engine's own operators. Each statement is parsed, planned onto Sort, Filter, MergeJoin, HashJoin, and the rest, and run under one memory budget with witnesses checking every step. Tables are plain CSV files, so you can read and edit them by hand.

The sections follow the order you would use them. The engine itself is described in the [README](README.md).

- [Build](#build)
- [Start the Shell](#start-the-shell)
- [Load Data](#load-data)
- [Change Data](#change-data)
- [Query Data](#query-data)
- [Run Statements and Save Results](#run-statements-and-save-results)
- [See What a Query Did](#see-what-a-query-did)
- [How Statements Run](#how-statements-run)
- [Rules and Limits](#rules-and-limits)
- [Testing](#testing)
- [Troubleshooting](#troubleshooting)

## Build

```sh
make                                              # Debug build, driver at ./build/Test.exe
make BUILD_DIR=out/release BUILD_TYPE=Release     # several times faster on large tables, driver at ./out/release/Test.exe
```

The examples run from the repository root with the Debug driver. Use `./out/release/Test.exe` instead for the Release build.

## Start the Shell

There is no server to start or stop. Like `sqlite3`, the shell opens a data folder directly, and each statement reads and writes the files in it.

```sh
./build/Test.exe sql --data ~/rqe-data     # an interactive shell, with the prompt rqe>
make sql                                   # the same, with the data in ./rqe-data
```

| Option | Meaning |
|---|---|
| `--data DIR` | The folder that holds the databases, `rqe-data` by default |
| `--memory BYTES` | The memory budget for each statement, at most and by default `MEMORY_SIZE` (100,000,000) |
| `-c STATEMENT`, `-f SCRIPT` | Run statements or a script file, each repeatable, then exit instead of opening the shell |
| `--hash` | Join with hash joins instead of sorting both inputs for a merge join |
| `--no-witness` | Run without the witnesses that verify each operator |
| `--stats` | Print what each statement measured, as `.stats on` does |

Statements end with `;` and may span several lines. Dot-commands such as `.help` take a line of their own and no `;`. Leave with `.quit`, `.exit`, or Ctrl-D.

At a terminal the shell edits lines as you type, and keeps the lines of the current session as history, which ends with the session.

| Keys | Action |
|---|---|
| Left, Right, Home, End | Move the cursor, as do Ctrl-B, Ctrl-F, Ctrl-A, and Ctrl-E |
| Up, Down | Recall earlier lines of this session, as do Ctrl-P and Ctrl-N |
| Alt-B, Alt-F, Ctrl-Left, Ctrl-Right | Move by word |
| Backspace, Delete, Ctrl-D | Delete the character before or under the cursor |
| Ctrl-W, Ctrl-U, Ctrl-K | Delete the word before the cursor, everything before it, or everything after it |
| Ctrl-C | Abandon the statement being typed |

## Load Data

A database is a folder inside the data folder, and a table is a CSV file with a schema file beside it.

```sql
CREATE DATABASE company;
USE company;
CREATE TABLE employees FROM 'examples/data/employees.csv';
CREATE TABLE departments (dept TEXT PRIMARY KEY, floor INTEGER NOT NULL) FROM 'examples/data/departments.csv';
CREATE TABLE reviews (id INTEGER PRIMARY KEY, score INTEGER NOT NULL);
.import examples/data/offices_2025.csv offices
SHOW DATABASES;
SHOW TABLES;
DESCRIBE employees;
```

```text
~/rqe-data/
  company/
    employees.csv        the rows, with a header line
    employees.schema     a line per column: name, type, nullable or not null, unique or -
    departments.csv
    departments.schema
    ...
```

- **From a file:** `CREATE TABLE t FROM 'file'` reads a `.csv` or tab-separated `.tsv` file with a header line, checks every row, and writes the table's own CSV copy. The source file never changes. `.import FILE TABLE` does the same.
- **Inferred types:** Each column takes its type from its first non-empty value. `true` or `false` in any case make it `BOOLEAN`, a whole number that fits 64 bits makes it `INTEGER`, another number makes it `DOUBLE`, and anything else makes it `TEXT`. Inferred columns are nullable.
- **Strict loading:** A later value that does not fit its column stops the load with its line number, before the table exists. A file with a header and no rows is rejected, since its types cannot be inferred.
- **Explicit columns:** `CREATE TABLE t (...) FROM 'file'` uses the types and constraints you give instead of inferring them.
- **Types and constraints:** `INTEGER`, `DOUBLE`, `TEXT`, and `BOOLEAN`, with synonyms such as `BIGINT`, `REAL`, and `VARCHAR`. `NOT NULL`, `UNIQUE`, and `PRIMARY KEY`, which means both.
- **CSV:** RFC 4180 quoting, LF or CRLF line ends, and a leading UTF-8 byte-order mark is skipped. An empty unquoted field is NULL and `""` is an empty string.
- **Paths:** A path is relative to the folder the shell started in. Quote a path with spaces, as in `.import 'my data/sales.csv' sales`.
- **Removing:** `DROP TABLE t;` and `DROP DATABASE company;` delete the files. If some files cannot be deleted, for example because of folder permissions, the shell leaves them as they are and its message says where they are. `IF EXISTS` and `IF NOT EXISTS` work on every `CREATE` and `DROP`.

## Change Data

```sql
INSERT INTO reviews VALUES (1, 4), (3, 5);
INSERT INTO reviews (score, id) VALUES (3, 7);
INSERT INTO reviews SELECT id, 4 FROM employees WHERE dept = 'hr';
UPDATE employees SET salary = salary + 10 WHERE dept = 'ops';
DELETE FROM employees WHERE dept IS NULL;
INSERT INTO reviews VALUES (1, 2);   -- Error: UNIQUE constraint failed for column id: 1 appears 2 times
```

- **INSERT:** The new rows go to a scratch file in the database folder, where their types, `NOT NULL`, and `UNIQUE` over the old and new rows together are checked. Only then are they appended to the table's CSV.
- **UPDATE and DELETE:** The whole table streams through the change into a scratch file, which replaces the table's CSV only once every constraint holds.
- **Failures:** A statement that fails, even partway through, for example when the disk fills up, leaves the table as it was. A failed `CREATE TABLE` leaves no table behind, so you can fix the problem and run it again. If the shell cannot clean up after a failure, its message says which files were left. In the rare case that a failed `INSERT` cannot be undone, the message says so, so check the table before running the `INSERT` again. `CREATE TABLE` never overwrites a CSV already in the database folder under the table's name, so import such a file from another folder.
- **Subqueries:** Conditions and new values may use subqueries, which run once and see the table as it was before the change.
- **Editing by hand:** The table files may be edited while no statement runs, and an append first restores a missing final line break.

## Query Data

```sql
SELECT name, salary FROM employees WHERE salary >= 90 ORDER BY salary DESC;
SELECT e.name, d.floor FROM employees e LEFT JOIN departments d ON e.dept = d.dept ORDER BY e.name;
SELECT dept, COUNT(*) AS people, AVG(salary) AS mean FROM employees GROUP BY dept HAVING COUNT(*) > 1;
SELECT name FROM employees WHERE dept IN (SELECT dept FROM departments WHERE floor > 1);
SELECT name FROM employees e WHERE NOT EXISTS (SELECT 1 FROM reviews r WHERE r.id = e.id);
SELECT dept FROM employees UNION SELECT dept FROM departments ORDER BY 1;
SELECT name, CASE WHEN salary >= 100 THEN 'senior' ELSE 'staff' END AS level FROM employees LIMIT 3 OFFSET 1;
```

- **Queries:** `SELECT [DISTINCT]` with `*`, expressions, and `AS`, `INNER`, `LEFT`, `RIGHT`, and `FULL [OUTER] JOIN` on equalities, and comma joins with equalities in `WHERE`.
- **Grouping:** `GROUP BY` on expressions, select aliases, or positions such as `GROUP BY 1`, with `COUNT(*)`, `COUNT`, `SUM`, `MIN`, `MAX`, `AVG`, and `HAVING`. Aggregate arguments can use `DISTINCT`.
- **Ordering:** `ORDER BY` a column, alias, position, or expression, with `ASC`, `DESC`, and `NULLS FIRST` or `LAST`, then `LIMIT` and `OFFSET`.
- **Set operations:** `UNION [ALL]`, `INTERSECT`, and `EXCEPT`.
- **Conditions:** Comparisons, `AND`, `OR`, and `NOT` under three-valued logic, `IS [NOT] NULL`, `BETWEEN`, `IN` with a list or a subquery, `LIKE` with `%` and `_`, `EXISTS`, `ANY` and `ALL` with every comparison, and scalar subqueries.
- **Expressions:** Arithmetic with `+`, `-`, `*`, `/`, and `%`, `||`, `CASE`, `ABS`, `ROUND`, `LOWER`, `UPPER`, `TRIM`, `LENGTH`, `COALESCE`, `NULLIF`, and `ROWNUM`.

## Run Statements and Save Results

```sh
./build/Test.exe sql --data ~/rqe-data -c "USE company" -c "SELECT * FROM employees"
./build/Test.exe sql --data ~/rqe-data -f examples/sql/company.sql
echo "USE company; SELECT COUNT(*) FROM employees;" | ./build/Test.exe sql --data ~/rqe-data
make demo-sql                                 # runs examples/sql/company.sql on a fresh data folder
```

At the interactive prompt, a statement or dot-command error prints a message and returns you to the prompt. An error in a `.read` file stops that file and returns you to the prompt. With `-c`, `-f`, or input from a pipe, the statements run in order and the first error stops them with exit status 1. Statements that already ran keep their changes, since there are no transactions. Statements on the same line are checked together first, so a syntax error anywhere on a line runs none of that line's statements. Argument errors exit with 2 before anything runs.

Ctrl-C stops the running statement and removes its temporary files, as far as the system allows. One Ctrl-C is enough, even while a statement waits on a named pipe or on output that nothing is reading. The statement makes no change, unless it had already started saving one, which then finishes. A result that was being printed is cut short, possibly in the middle of a line. In the interactive shell it returns you to the prompt. During `.read` it stops the whole file, even while the shell waits for more of the file from a named pipe. With `-c`, `-f`, or input from a pipe, no later statement runs, and the shell ends by the signal, which a calling shell reports as status 130. `SIGTERM` and `SIGHUP` stop a statement the same way and then end the shell. Pressing Ctrl-C again does not end the shell any sooner. On Windows, Ctrl-C ends the shell at once, without this cleanup.

| Command | Purpose |
|---|---|
| `.help` | List the commands, with examples |
| `.clear` | Clear the screen on supported interactive terminals and return to the current database prompt; no-op otherwise |
| `.databases`, `.tables`, `.schema TABLE` | List databases, or the current database's tables, or one table's columns |
| `.import FILE TABLE` | Create a table from a CSV or TSV file, inferring its types |
| `.read FILE` | Run the statements in a file |
| `.mode table\|csv\|tsv` | How results print |
| `.output FILE`, `.output stdout` | Send results to a new file, tab-separated for `.tsv`, or back to the terminal |
| `.timer on\|off`, `.stats on\|off` | Show each statement's time, or its full measurements |
| `.witness on\|off`, `.join merge\|hash`, `.memory BYTES` | Verify operators or not, choose the join method, and set the budget |
| `.quit`, `.exit` | Leave the shell |

`SELECT ... INTO 'result.csv';` saves one query's rows instead of printing them, tab-separated for a `.tsv` path. Neither `INTO` nor `.output` replaces an existing file. If a query fails or is stopped with Ctrl-C, `INTO` leaves no file, while `.output` keeps the rows it had already written.

## See What a Query Did

`.stats on` or `--stats` prints, after each statement that runs a plan, what its plans measured, including subqueries run while planning and the rows a change wrote. This query joins and groups the example tables:

```sql
SELECT d.floor, COUNT(*) AS people, AVG(e.salary) AS mean FROM employees e JOIN departments d ON e.dept = d.dept GROUP BY d.floor ORDER BY d.floor;
```

```text
Stats
  Time         2.2 ms
  Rows         10 scanned, 3 returned
  Comparisons  47 rows, 45 key columns, 2 settled by offset-value codes
  I/O          135 B read, 0 B written
  Memory       275.2 KiB peak of a 95.4 MiB budget (0%)
  Sort 1       6 rows, in memory, at least 10 comparisons by log2(N!)
  Sort 2       4 rows, in memory, at least 5 comparisons by log2(N!)
  Sort 3       5 -> 3 rows, in memory, at least 7 comparisons by log2(N!)
  Sort 4       3 rows, in memory, at least 3 comparisons by log2(N!)
```

The two join inputs are sorted first, the grouping sort merges five joined rows into three groups, and the last sort is the `ORDER BY`. On a terminal the prompt is green and elapsed time is magenta in both `.timer` and `.stats`. Other statistics labels are cyan, an in-memory step is green, and a spill is yellow. `NO_COLOR` turns colors off.

- **Sorts:** Each sort shows its rows, any merged by grouping or duplicate removal as `5 -> 3`, and whether it stayed in memory. A spilled sort also shows its runs, average run size, intermediate merges, final fan-in, and blocks read ahead.
- **Hash joins:** Each hash join shows its probe and build rows, partitions, and any spilled partitions and later passes.

## How Statements Run

- **Plans:** Statements are planned by rules, without a cost model, so joins run in the order `FROM` lists them.
- **Filters:** Conditions on one table move below the joins.
- **Joins:** Joins sort both inputs for a merge join, or hash with `.join hash` or `--hash`. An `INTEGER` key meeting a `DOUBLE` key is compared as `DOUBLE`.
- **Subqueries:** `IN` with a column on its left and `EXISTS`, in conditions joined by `AND`, become semi and anti joins. Other subqueries run once and become values.
- **Grouping and order:** Plain grouped aggregates and duplicate removal run inside Sort. For mixed aggregates, Sort orders all rows by the group keys and the DISTINCT argument. Each DISTINCT aggregate uses each non-NULL argument value once per group. Plain aggregates see every row. Set operations use MergeJoin, `ORDER BY` uses Sort, and `LIMIT` stops after its rows.
- **Verification:** Every sort, join, grouping, and filter runs between witnesses unless `.witness off` or `--no-witness`.
- **Memory:** Each statement runs under the budget, and operators spill to temporary files rather than exceed it.

## Rules and Limits

- **NULL order:** `ORDER BY` treats NULL as the smallest value, as SQLite does, so NULLs come first ascending and last descending unless `NULLS FIRST` or `LAST` says otherwise. The C++ `Sort` keeps its own default of NULLs last.
- **ORDER BY names:** `ORDER BY` can use a select alias, even one that reuses a column's name, as in SQLite. So `SELECT name, salary * 12 AS salary FROM employees ORDER BY salary` sorts by the yearly amount. If both joined tables have a column with the name you sort by, add the table, as in `ORDER BY e.dept`. With `SELECT DISTINCT`, sort only by selected columns.
- **ORDER BY after a set operation:** After `UNION`, `INTERSECT`, or `EXCEPT`, `ORDER BY` names a result column by its position or by the name the first `SELECT` gives it, as in `SELECT dept FROM employees UNION SELECT dept FROM departments ORDER BY dept`. A name from a later `SELECT`, a table prefix, or an expression is not accepted there.
- **NULL matching:** NULL keys never match in a join. Grouping, `DISTINCT`, and set operations treat NULLs as equal, and `COUNT(column)` skips NULLs.
- **Arithmetic:** Integer division truncates, and division by zero gives `NULL`, as in SQLite.
- **Text:** `LIKE` matches case. `ROWNUM` numbers rows before `ORDER BY`, as in Oracle. Set operations apply left to right.
- **Aggregates:** Plain and `DISTINCT` aggregates can appear together. All `DISTINCT` calls in the same query block must use the same expression. For example, `COUNT(*), COUNT(DISTINCT a), SUM(a)` counts all rows, counts distinct non-NULL values of `a`, and sums every non-NULL `a`.
- **Grouped queries:** Every selected column must be in `GROUP BY` or inside an aggregate, and `SELECT *` cannot be grouped.
- **Aliases:** Use a select alias on its own in `GROUP BY` or `ORDER BY`. In `WHERE`, `HAVING`, or a larger expression, repeat what the alias stands for, as in `HAVING COUNT(*) > 1`.
- **Joins:** A join needs at least one equality in `ON`, and an outer join only equalities. Cross joins and subqueries in `FROM` are not supported.
- **Correlated subqueries:** A subquery that refers to the outer query works as `EXISTS` in the `WHERE` condition of a `SELECT`, joined by `AND`, without `GROUP BY`, `HAVING`, aggregates, or `LIMIT`.
- **Nesting:** A statement can nest up to 500 levels deep. Each operator, function call, `CASE`, pair of parentheses, joined table, and `UNION`, `INTERSECT`, or `EXCEPT` adds a level, and each subquery adds 10. A chain such as `a = 1 OR a = 2 OR ...` adds a level for each `OR`, so write a long one as `a IN (1, 2, ...)`, which stays shallow however long the list is. A deeper statement fails with an error that gives its line and column.
- **Memory outside the budget:** An `IN` list built from a subquery holds up to 10,000 values outside the budget, and strings a condition makes while it decides one row are not charged either.
- **Not supported:** Transactions, indexes, concurrent access to one data folder, and a cost-based optimizer.

## Testing

`make test-sql` runs the parser tests, the shell over scripts with exact expected output, and the `sql` command's options and exit codes. The shell tests also rerun the queries at 64 KiB with hash joins and without witnesses, check that failed changes leave tables unchanged, and sweep budgets where a grouping over a join once ran out of memory.

`tests/sql/oracle.py` generates tables and random queries across joins, grouping, subqueries, and set operations, runs each under three shell settings, and compares the rows with SQLite's. A query that runs out of memory under a small budget is retried at twice and four times that budget and reported with the budget it needed. It runs in `make test-sql` when Python 3 with SQLite 3.30 or later is present, and runs more queries by hand:

```sh
python3 tests/sql/oracle.py --engine build/Test.exe --work /tmp/rqe-oracle --seed 2 --queries 500
```

## Troubleshooting

| Message | Cause and fix |
|---|---|
| `no database selected, so run USE name first` | Run `USE name;` or create one with `CREATE DATABASE name;` |
| `line L, column C: ...` | A syntax or naming error at that place in the statement |
| `unknown column 'x' (columns: ...)` | The message lists the columns in scope. Qualify a name that two tables share, as in `e.dept` |
| `... has no data rows, so its column types cannot be inferred` | Give the columns, as in `CREATE TABLE t (a INTEGER, b TEXT) FROM 'file.csv'` |
| `UNIQUE constraint failed ...`, `NOT NULL constraint failed ...` | The change was refused and the table is unchanged |
| `out of memory under a budget of N bytes, so raise it with .memory BYTES` | The plan needs more memory than the budget. Each join and sort needs some, so plans with many hash joins and witnesses need about 80 KiB or more |
| `a subquery that refers to the outer query is only supported as EXISTS ...` | Write it as `EXISTS` in `WHERE`, or as a join |
| `... already exists, and results never replace a file` | Choose a new path for `INTO` or `.output` |
| `cannot compare TEXT with INTEGER` | The two sides have different types. Compare like with like |
