.DEFAULT_GOAL := all

CMAKE ?= cmake
CTEST ?= ctest
BUILD_DIR ?= build
BUILD_TYPE ?= Debug
JOBS ?= 2
# The link to the built driver that make leaves in this directory.
DRIVER_LINK ?= Test.exe

.PHONY: all configure test test-unit test-sort test-grouping test-join test-sql test-witness test-boundaries test-queries test-query-1 test-query-2 test-query-3 test-query-4 test-query-5 test-query-6 test-storage test-driver demo-scan demo-sort demo-witness demo-file-sort demo-run demo-sql sql demo-joins demo-hash-joins demo-set-ops sort-spill sort-sweep sort-sweep-full sort-in-memory sort-distributions sort-coding sort-cache sort-read-ahead sort-tiers join-bench queries-spill query-1 query-2 query-3 query-4 query-5 query-6 clean help

configure:
	$(CMAKE) -S . -B "$(BUILD_DIR)" -DCMAKE_BUILD_TYPE="$(BUILD_TYPE)"

# The driver is also linked here, so ./Test.exe runs the build that make made last.
# A directory that cannot hold the link does not fail the build.
all: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --parallel "$(JOBS)"
	@dir="$$(cd "$(BUILD_DIR)" && pwd)" && ln -sfn "$$dir/Test.exe" "$(DRIVER_LINK)" 2>/dev/null || \
	  echo "Could not link $(DRIVER_LINK). Run $(BUILD_DIR)/Test.exe instead."

test: all
	$(CTEST) --test-dir "$(BUILD_DIR)" -C "$(BUILD_TYPE)" --output-on-failure

test-unit: all
	$(CTEST) --test-dir "$(BUILD_DIR)" -C "$(BUILD_TYPE)" -L unit --output-on-failure

test-sort: all
	$(CTEST) --test-dir "$(BUILD_DIR)" -C "$(BUILD_TYPE)" -L sort --output-on-failure

test-grouping: all
	$(CTEST) --test-dir "$(BUILD_DIR)" -C "$(BUILD_TYPE)" -L grouping --output-on-failure

test-join: all
	$(CTEST) --test-dir "$(BUILD_DIR)" -C "$(BUILD_TYPE)" -L join --output-on-failure

test-sql: all
	$(CTEST) --test-dir "$(BUILD_DIR)" -C "$(BUILD_TYPE)" -L sql --output-on-failure

test-witness: all
	$(CTEST) --test-dir "$(BUILD_DIR)" -C "$(BUILD_TYPE)" -L witness --output-on-failure

test-boundaries: all
	$(CTEST) --test-dir "$(BUILD_DIR)" -C "$(BUILD_TYPE)" -L boundary --output-on-failure --verbose

test-queries: all
	$(CTEST) --test-dir "$(BUILD_DIR)" -C "$(BUILD_TYPE)" -L queries --output-on-failure

# Each query plan's own test file, for example make test-query-4.
test-query-1 test-query-2 test-query-3 test-query-4 test-query-5 test-query-6: test-query-%: all
	$(CTEST) --test-dir "$(BUILD_DIR)" -C "$(BUILD_TYPE)" -R "^query_$*$$" --output-on-failure

test-storage: all
	$(CTEST) --test-dir "$(BUILD_DIR)" -C "$(BUILD_TYPE)" -L storage --output-on-failure

test-driver: all
	$(CTEST) --test-dir "$(BUILD_DIR)" -C "$(BUILD_TYPE)" -L driver --output-on-failure

demo-scan: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-scan --parallel "$(JOBS)"

demo-sort: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-sort --parallel "$(JOBS)"

demo-witness: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-witness --parallel "$(JOBS)"

demo-file-sort: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-file-sort --parallel "$(JOBS)"

demo-run: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-demo-run --parallel "$(JOBS)"

demo-sql: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-demo-sql --parallel "$(JOBS)"

# Opens the SQL shell on databases kept in rqe-data, created on first use.
sql: all
	"$(BUILD_DIR)/Test.exe" sql --data rqe-data

demo-joins: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-demo-joins --parallel "$(JOBS)"

demo-hash-joins: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-demo-hash-joins --parallel "$(JOBS)"

demo-set-ops: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-demo-set-ops --parallel "$(JOBS)"

sort-in-memory: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-sort-in-memory --parallel "$(JOBS)"

sort-distributions: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-sort-distributions --parallel "$(JOBS)"

sort-coding: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-sort-coding --parallel "$(JOBS)"

sort-cache: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-sort-cache --parallel "$(JOBS)"

sort-read-ahead: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-sort-read-ahead --parallel "$(JOBS)"

sort-tiers: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-sort-tiers --parallel "$(JOBS)"

join-bench: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-join-bench --parallel "$(JOBS)"

sort-sweep-full: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-sort-sweep-full --parallel "$(JOBS)"

queries-spill: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-queries-spill --parallel "$(JOBS)"

sort-spill: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-sort-spill --parallel "$(JOBS)"

sort-sweep: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-sort-sweep --parallel "$(JOBS)"

query-1: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-query-1 --parallel "$(JOBS)"

query-2: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-query-2 --parallel "$(JOBS)"

query-3: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-query-3 --parallel "$(JOBS)"

query-4: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-query-4 --parallel "$(JOBS)"

query-5: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-query-5 --parallel "$(JOBS)"

query-6: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --target run-query-6 --parallel "$(JOBS)"

# Removes every CMake build tree in the source directory, and BUILD_DIR wherever it is, but only directories holding a CMakeCache.txt and never the source directory itself.
# BUILD_DIR is then configured again without compiling, so the compile_commands.json that editors read stays current.
# The driver link goes with the builds it pointed into.
clean:
	@for dir in build build-* cmake-build-* out/* "$(BUILD_DIR)"; do \
	  if [ -f "$$dir/CMakeCache.txt" ] && [ "$$(cd "$$dir" && pwd -P)" != "$$(pwd -P)" ]; then \
	    echo "Removing $$dir"; rm -rf "$$dir"; \
	  fi; \
	done
	@rmdir out 2>/dev/null || true
	@if [ -L "$(DRIVER_LINK)" ]; then rm -f "$(DRIVER_LINK)"; fi
	@$(MAKE) --no-print-directory configure
	@ln -sfn "$(BUILD_DIR)/compile_commands.json" compile_commands.json

help:
	@printf '%s\n' \
	  'make              Build the library, Test.exe driver, and tests, and link the driver as ./Test.exe' \
	  'make demo-scan    Run and verify the fixed in-memory Scan demo' \
	  'make demo-sort    Run and verify Scan + standalone stable merge sort' \
	  'make demo-witness Run Scan + Sort with input/output witnesses' \
	  'make demo-file-sort Write a witnessed file-sort demo (destination must be new)' \
	  'make demo-run     Group the example employees CSV by department with the run command' \
	  'make demo-sql     Create, query and change tables from the example CSV files with SQL' \
	  'make sql          Open the SQL shell on databases kept in rqe-data' \
	  'make demo-joins   Run all eight join modes over the example employees and departments' \
	  'make demo-hash-joins Run the eight join modes again as hash joins of the unsorted inputs' \
	  'make demo-set-ops Run intersect, union and except over two years of office cities' \
	  'make sort-in-memory Sort 1,000 rows at the full budget, entirely in memory' \
	  'make sort-distributions Sort 50,000 rows in 1 MiB for each key distribution with a compound key' \
	  'make sort-coding  Sort 50,000 duplicate-heavy rows in 1 MiB with and without offset-value coding' \
	  'make sort-cache   Time 200,000 rows sorted in memory with and without cache-sized runs (use BUILD_TYPE=Release)' \
	  'make sort-read-ahead Time a spilling sort with and without merge read-ahead on the modeled SSD (use BUILD_TYPE=Release)' \
	  'make sort-tiers   Sort 20,000 rows in 64 KiB with runs filling a 128 KiB SSD tier and overflowing to an HDD tier' \
	  'make join-bench   Time a hash join and a sort-merge join of 100,000 by 100,000 rows in 4 MB (use BUILD_TYPE=Release)' \
	  'make sort-spill   Sort 20,000 generated rows under 64 KiB, spilling and merging runs' \
	  'make sort-sweep   Tabulate sorts around the in-memory and single-merge boundaries at 1 MiB' \
	  'make sort-sweep-full Sweep at the full 100 MB budget up to 700,000 rows (use BUILD_TYPE=Release)' \
	  'make queries-spill Run every example query on generated data under budgets that make the sorts spill' \
	  'make query-1      Run students joined with enrollment on id' \
	  'make query-2      Run query 1 for junior students with D grades' \
	  'make query-3      Run students left join enrollment on id' \
	  'make query-4      Run students, enrollment and courses with two merge joins' \
	  'make query-5      Run count(A) group by B, in-stream and in-sort' \
	  'make query-6      Run count(distinct A) group by B, in-stream and in-sort' \
	  'make test         Run all tests' \
	  'make configure    Configure BUILD_DIR without building' \
	  'make clean        Remove CMake build trees and the driver link, then configure BUILD_DIR again so compile_commands.json stays current' \
	  'make test-unit    Run unit tests' \
	  'make test-sort    Run comparator, merge-sort, loser-tree, Sort, and sort driver tests' \
	  'make test-grouping Run distinct/grouping tests for Sort, InStream, and Witness' \
	  'make test-join    Run MergeJoin, HashJoin, set operation, and join witness tests' \
	  'make test-sql     Run the SQL parser, shell, and command tests' \
	  'make test-witness Run the input/output witness tests' \
	  'make test-boundaries Run every operator through its witnesses over the boundary-input matrix' \
	  'make test-queries Run the six query plan tests and the query driver checks' \
	  'make test-query-N Run query N'"'"'s own test file (N = 1 to 6)' \
	  'make test-storage Run codec, run-file, CSV, file-scan, read-ahead, and result-writing tests' \
	  'make test-driver  Run driver CLI/output tests' \
	  'Options: BUILD_DIR=build BUILD_TYPE=Debug JOBS=2 DRIVER_LINK=Test.exe'
