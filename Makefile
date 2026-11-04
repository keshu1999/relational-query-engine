.DEFAULT_GOAL := all

CMAKE ?= cmake
CTEST ?= ctest
BUILD_DIR ?= build
BUILD_TYPE ?= Debug
JOBS ?= 2

.PHONY: all configure test test-unit test-sort test-storage test-driver demo-scan demo-sort demo-witness demo-file-sort help

configure:
	$(CMAKE) -S . -B "$(BUILD_DIR)" -DCMAKE_BUILD_TYPE="$(BUILD_TYPE)"

all: configure
	$(CMAKE) --build "$(BUILD_DIR)" --config "$(BUILD_TYPE)" --parallel "$(JOBS)"

test: all
	$(CTEST) --test-dir "$(BUILD_DIR)" -C "$(BUILD_TYPE)" --output-on-failure

test-unit: all
	$(CTEST) --test-dir "$(BUILD_DIR)" -C "$(BUILD_TYPE)" -L unit --output-on-failure

test-sort: all
	$(CTEST) --test-dir "$(BUILD_DIR)" -C "$(BUILD_TYPE)" -L sort --output-on-failure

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

help:
	@printf '%s\n' \
	  'make              Build the library, Test.exe driver, and tests' \
	  'make demo-scan    Run and verify the fixed in-memory Scan demo' \
	  'make demo-sort    Run and verify Scan + standalone stable merge sort' \
	  'make demo-witness Run Scan + Sort with input/output witnesses' \
	  'make demo-file-sort Write a witnessed file-sort demo (destination must be new)' \
	  'make test         Run all tests' \
	  'make test-unit    Run unit tests' \
	  'make test-sort    Run comparator, merge-sort, loser-tree, and Sort tests' \
	  'make test-storage Run codec, run-file, scan, and result-writing tests' \
	  'make test-driver  Run driver CLI/output tests' \
	  'Options: BUILD_DIR=build BUILD_TYPE=Debug JOBS=2' \
	  'Aggregation, joins, query plans, and SQL parsing are not ready yet.'
