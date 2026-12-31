#include "MemHierarchy.h"
#include "generated_relation.hpp"
#include "pipeline.hpp"
#include "query_plans.hpp"
#include "witnessing.hpp"
#include "rqe/data/column.hpp"
#include "rqe/data/hash.hpp"
#include "rqe/sql/shell.hpp"
#include "rqe/data/data_type.hpp"
#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/data/value.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/interrupt.hpp"
#include "rqe/execution/plan.hpp"
#include "rqe/expression/parse.hpp"
#include "rqe/operator/file_scan.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/operator/witness.hpp"
#include "rqe/project/execution_options.hpp"
#include "rqe/sort/merge_sort.hpp"
#include "rqe/sort/row_comparator.hpp"
#include "rqe/sort/sort_key.hpp"
#include "rqe/sort/sort_metrics.hpp"
#include "rqe/storage/csv.hpp"
#include "rqe/storage/interruptible_io.hpp"
#include "rqe/storage/result_writer.hpp"
#include "rqe/storage/run_file.hpp"
#include "rqe/storage/temp_run_file.hpp"
#include "rqe/storage/tier_run.hpp"

#include <algorithm>
#include <random>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <io.h>
#else
#include <csignal>
#include <unistd.h>
#endif

namespace {

bool supports_terminal_controls(int descriptor) {
    const char* term = std::getenv("TERM");
    if (term != nullptr && std::string_view{term} == "dumb") {
        return false;
    }
#if defined(_WIN32)
    return _isatty(descriptor) != 0;
#else
    return isatty(descriptor) != 0;
#endif
}

bool use_color(int descriptor) {
    return std::getenv("NO_COLOR") == nullptr && supports_terminal_controls(descriptor);
}

std::string paint(std::string_view text, std::string_view color, bool enabled) {
    return enabled ? std::string{color} + std::string{text} + "\x1b[0m" : std::string{text};
}

bool is_report_key(std::string_view text) {
    return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    });
}

// Writes a report, coloring the key of each key=value line, PASS lines, and the sweep table's header when color is on.
void emit(std::ostream& out, const std::string& report, bool color) {
    if (!color) {
        out << report;
        return;
    }
    std::size_t start = 0;
    while (start < report.size()) {
        const std::size_t end = std::min(report.find('\n', start), report.size());
        const std::string_view line{report.data() + start, end - start};
        const std::size_t equals = line.find('=');
        if (line.starts_with("PASS: ")) {
            out << paint(line, "\x1b[1;32m", true);
        } else if (line.starts_with("rows\t")) {
            out << paint(line, "\x1b[1m", true);
        } else if (equals != std::string_view::npos && is_report_key(line.substr(0, equals))) {
            out << paint(line.substr(0, equals), "\x1b[36m", true) << line.substr(equals);
        } else {
            out << line;
        }
        if (end < report.size()) {
            out << '\n';
        }
        start = end + 1;
    }
}

// std::cout does not throw when a write fails, so every command checks it before reporting success.
void require_stdout() {
    std::cout.flush();
    // Output that stopped waiting for a reader because of an interrupt reports the interrupt.
    if (!std::cout) {
        rqe::check_interrupt();
        throw std::runtime_error("Cannot write to standard output");
    }
}

void print_usage(std::ostream& output) {
    output << "Usage: Test.exe [scan|sort|witness|--help]\n"
           << "       Test.exe sort ROWS MEMORY_BYTES [DISTRIBUTION] [single|compound] [uncoded] [uncached]\n"
           << "                [synchronous] [ssd|hdd]\n"
           << "       Test.exe sort-sweep MEMORY_BYTES [DISTRIBUTION] [single|compound] [uncoded] [uncached]\n"
           << "                [synchronous] [ssd|hdd] [MAX_ROWS]\n"
           << "       Test.exe sort-bench ROWS MEMORY_BYTES [DISTRIBUTION] [single|compound] [uncoded]\n"
           << "       Test.exe read-ahead-bench ROWS MEMORY_BYTES [DISTRIBUTION] [single|compound] [uncoded]\n"
           << "                [uncached] [ssd|hdd]\n"
           << "       Test.exe sort-tiers ROWS MEMORY_BYTES [--ssd-bytes N] [--hdd-bytes N]\n"
           << "                [--ssd-dir DIR --hdd-dir DIR] [--model] [--require-both-tiers]\n"
           << "       Test.exe run --input FILE --schema SPEC [--where CONDITION] [OPERATION]\n"
           << "                    [--select COLUMNS] [--memory BYTES] [--output FILE] [--stats]\n"
           << "                    [--no-header] [--no-witness] [--no-offset-coding] [--no-cache-runs]\n"
           << "                    [--no-read-ahead]\n"
           << "           OPERATION is --sort KEYS, --distinct [KEYS], --group KEYS --agg AGGREGATES,\n"
           << "           or --join FILE --join-schema SPEC [--on PAIRS] [--mode MODE] [--hash], and --in-stream\n"
           << "           moves distinct or grouping out of the sort.\n"
           << "       Test.exe sql [--data DIR] [--memory BYTES] [-f SCRIPT]... [-c STATEMENT]... [--no-witness] [--hash]\n"
           << "                [--stats]\n"
           << "           opens a SQL shell over databases stored under DIR (default rqe-data), or runs the scripts\n"
           << "           and statements given. Type .help in the shell for examples.\n"
           << "       Test.exe join-bench ROWS MEMORY_BYTES [KEYS] [MODE]\n"
           << "       Test.exe file-demo OUTPUT\n"
           << "       Test.exe file-sort INPUT OUTPUT\n"
           << "       Test.exe query-1|query-2|query-3|query-4 [ROWS MEMORY_BYTES]\n"
           << "       Test.exe query-5 [in-stream|in-sort] [ROWS MEMORY_BYTES]\n"
           << "       Test.exe query-6 [in-sort|in-stream] [ROWS MEMORY_BYTES]\n"
           << "File commands use (key INT64, label STRING); OUTPUT must not exist.\n"
           << "Default: sort. Demos use twenty fixed rows with tied keys and verify their output.\n"
           << "sort without ROWS calls the standalone helper; witness uses the Sort iterator.\n"
           << "These are small in-memory demos, not budget or external-sort tests.\n"
           << "sort with ROWS generates sort_input(key, seq, payload) and sorts it under\n"
           << "MEMORY_BYTES (at most MEMORY_SIZE); DISTRIBUTION is random (default),\n"
           << "ascending, descending, duplicates, constant or nulls. sort-sweep finds the\n"
           << "largest in-memory and single-merge inputs and tabulates sorts around them.\n"
           << "uncoded, uncached and synchronous turn off offset-value coding, cache-sized runs\n"
           << "and merge read-ahead, and ssd or hdd makes run files wait as the device in\n"
           << "MemHierarchy.h would. sort-bench times one sort with and without cache-sized\n"
           << "runs, and read-ahead-bench with and without read-ahead.\n"
           << "sort-tiers puts Sort's runs on an SSD tier until it is full and then on an HDD\n"
           << "tier, in two directories of its own unless --ssd-dir and --hdd-dir are given.\n"
           << "Capacities default to SSD_SIZE and HDD_SIZE, where 0 disables the SSD and leaves\n"
           << "the HDD unlimited, and --model makes each tier wait as its device would.\n"
           << "Queries 1-4 read students, enrollment and courses; queries 5-6 read\n"
           << "T(A INT64, B STRING). Every operator in a query runs between witnesses.\n"
           << "Without ROWS a query runs its fixture and verifies the printed rows;\n"
           << "with ROWS it generates input under MEMORY_BYTES (at most MEMORY_SIZE),\n"
           << "so small budgets show spilled runs and merges.\n"
           << "run reads CSV (.csv, .tsv) or run files as SPEC, such as id:int64,name:string?\n"
           << "where ? marks a nullable column, and writes CSV to standard output unless\n"
           << "--output names a .csv, .tsv or run file. MODE is inner (default), left, right,\n"
           << "full, left-semi, right-semi, left-anti, right-anti, intersect, union or except.\n"
           << "--hash joins the inputs unsorted with a hash join instead of sorting both for a\n"
           << "merge join. join-bench joins two generated ROWS-row tables on KEYS distinct keys\n"
           << "(default ROWS) both ways under MEMORY_BYTES and times each.\n"
           << "Reports are colored on a terminal unless NO_COLOR is set or TERM is dumb.\n";
}

// Twenty rows whose tied keys carry first, second and third labels, so sorted output shows that ties keep input order.
std::vector<rqe::Row> demo_rows() {
    static const std::array<std::pair<int, const char*>, 20> rows{{
        {7, "seven-first"}, {3, "three-first"}, {9, "nine"}, {1, "one-first"}, {3, "three-second"},
        {5, "five-first"}, {1, "one-second"}, {8, "eight"}, {3, "three-third"}, {2, "two"},
        {6, "six-first"}, {4, "four"}, {6, "six-second"}, {10, "ten"}, {1, "one-third"},
        {7, "seven-second"}, {12, "twelve"}, {0, "zero"}, {11, "eleven"}, {5, "five-second"}}};
    std::vector<rqe::Row> result;
    for (const auto& [key, label] : rows) {
        result.push_back(rqe::Row{{rqe::Value{key}, rqe::Value{label}}});
    }
    return result;
}

// The demo rows in key order with ties in input order, computed with std::stable_sort rather than the engine.
std::vector<rqe::Row> sorted_demo_rows() {
    auto rows = demo_rows();
    std::stable_sort(rows.begin(), rows.end(), [](const rqe::Row& left, const rqe::Row& right) {
        return std::get<std::int64_t>(left.value(0).storage()) < std::get<std::int64_t>(right.value(0).storage());
    });
    return rows;
}

// Runs a plan to its end, handing each row to visit, and closes it even when a row or the visit fails.
template <typename Visit>
void for_each_row(const rqe::Plan& plan, rqe::ExecutionContext& context, Visit&& visit) {
    auto iterator = plan.make_iterator(context);
    try {
        iterator->open();
        rqe::Row row;
        while (iterator->next(row)) {
            visit(row);
        }
    } catch (...) {
        try {
            iterator->close();
        } catch (...) {}
        throw;
    }
    iterator->close();
}

std::vector<rqe::Row> collect_rows(const rqe::Plan& plan, rqe::ExecutionContext& context) {
    std::vector<rqe::Row> rows;
    for_each_row(plan, context, [&](rqe::Row& row) { rows.push_back(std::move(row)); });
    return rows;
}

// Each distinct or grouping witness pair charges four filters of filter_bits / 8 bytes, so small budgets get smaller filters.
std::size_t witness_filter_bits(std::size_t memory_bytes) {
    return std::clamp<std::size_t>(std::bit_floor(memory_bytes / 8), 64, std::size_t{1} << 15);
}

rqe::Schema demo_schema() {
    return rqe::Schema{{{"key", rqe::DataType::Int64}, {"label", rqe::DataType::String}}};
}

void verify_row(const rqe::Row& actual, const rqe::Row& expected) {
    if (actual.column_count() != expected.column_count()) {
        throw std::runtime_error("Demo returned an incorrect row width");
    }
    for (std::size_t i = 0; i < actual.column_count(); i++) {
        if (actual.value(i).type() != expected.value(i).type() ||
            actual.value(i).storage() != expected.value(i).storage()) {
            throw std::runtime_error("Demo output differs from the expected rows");
        }
    }
}

void verify_rows(const std::vector<rqe::Row>& actual,
                 const std::vector<rqe::Row>& expected) {
    if (actual.size() != expected.size()) {
        throw std::runtime_error("Demo returned an incorrect row count");
    }
    for (std::size_t i = 0; i < actual.size(); i++) {
        verify_row(actual[i], expected[i]);
    }
}

rqe::RunFileInfo file_sort(const std::filesystem::path& input, const std::filesystem::path& output,
                           rqe::ExecutionContext& context) {
    auto state = std::make_shared<rqe::WitnessState>();
    const rqe::SortKey key{rqe::KeyColumn{0}};
    auto scan = std::make_unique<rqe::FileScanPlan>(demo_schema(), input, rqe::project::ssd_page_bytes());
    auto input_witness = std::make_unique<rqe::WitnessPlan>(
        std::move(scan), state, rqe::WitnessRole::Input);
    auto sort = std::make_unique<rqe::SortPlan>(std::move(input_witness), key);
    const rqe::WitnessPlan output_witness{
        std::move(sort), state, rqe::WitnessRole::Output, key, true};
    return rqe::write_result(output_witness, output, context, rqe::project::ssd_page_bytes());
}

// Prints the most recent Sort pass's measurements.
// Lists are comma-separated and stay empty when their phase did not occur.
void print_sort_metrics(std::ostream& output, const rqe::ExecutionStats& stats) {
    if (stats.sort_metrics.empty()) {
        return;
    }
    const auto& metrics = stats.sort_metrics.back();
    output << "sort_input_rows=" << metrics.input_rows << '\n'
           << "sort_output_rows=" << metrics.output_rows << '\n'
           << "log2_input_factorial=" << rqe::log2_factorial(metrics.input_rows) << '\n'
           << "in_memory_rows=" << metrics.in_memory_rows << '\n'
           << "collapsed_rows=" << metrics.collapsed_rows << '\n'
           << "initial_runs=" << metrics.initial_run_count << '\n';
    const auto list = [&output](const char* name, const auto& entries, const auto& field) {
        output << name << '=';
        for (std::size_t i = 0; i < entries.size(); i++) {
            output << (i == 0 ? "" : ",") << field(entries[i]);
        }
        output << '\n';
    };
    list("initial_run_rows", metrics.initial_runs, [](const auto& run) { return run.rows; });
    list("initial_run_bytes", metrics.initial_runs, [](const auto& run) { return run.bytes; });
    output << "summed_run_rows=" << metrics.initial_run_rows << '\n'
           << "summed_run_bytes=" << metrics.initial_run_bytes << '\n'
           << "intermediate_merges=" << metrics.intermediate_merge_count << '\n';
    list("intermediate_fan_ins", metrics.intermediate_merges, [](const auto& merge) { return merge.fan_in; });
    list("intermediate_run_rows", metrics.intermediate_merges, [](const auto& merge) { return merge.produced.rows; });
    output << "final_fan_in=" << metrics.final_fan_in << '\n'
           << "chained_runs=" << metrics.chained_runs << '\n'
           << "cache_runs=" << metrics.cache_runs << '\n'
           << "merge_buffer_bytes=" << metrics.merge_buffer_bytes << '\n'
           << "read_ahead_buffers=" << metrics.read_ahead_buffers << '\n'
           << "demand_blocks=" << metrics.demand_blocks << '\n'
           << "prefetched_blocks=" << metrics.prefetched_blocks << '\n'
           << "forecast_comparisons=" << metrics.forecast_comparisons << '\n';
}

void print_hash_join_metrics(std::ostream& output, const rqe::ExecutionStats& stats) {
    if (stats.hash_join_metrics.empty()) {
        return;
    }
    const auto& metrics = stats.hash_join_metrics.back();
    output << "hash_join_probe_rows=" << metrics.probe_rows << '\n'
           << "hash_join_build_rows=" << metrics.build_rows << '\n'
           << "hash_join_partitions=" << metrics.partitions << '\n'
           << "hash_join_spilled_partitions=" << metrics.spilled_partitions << '\n'
           << "hash_join_spilled_rows=" << metrics.spilled_rows << '\n'
           << "hash_join_partition_passes=" << metrics.partition_passes << '\n'
           << "hash_join_deepest_pass=" << metrics.deepest_pass << '\n'
           << "hash_join_reversed_passes=" << metrics.reversed_passes << '\n'
           << "hash_join_single_key_partitions=" << metrics.single_key_partitions << '\n';
}

void print_file_summary(std::string_view mode, const std::filesystem::path& output,
                        const rqe::RunFileInfo& info, const rqe::ExecutionContext& context) {
    const auto& stats = context.stats();
    std::ostringstream report;
    report << "mode=" << mode << '\n'
           << "output=" << output.string() << '\n'
           << "rows_scanned=" << stats.rows_scanned << '\n'
           << "rows_output=" << info.row_count << '\n'
           << "row_comparisons=" << stats.row_comparisons << '\n'
           << "key_column_comparisons=" << stats.key_column_comparisons << '\n'
           << "offset_decided_comparisons=" << stats.offset_decided_comparisons << '\n';
    print_sort_metrics(report, stats);
    report << "peak_accounted_bytes=" << context.memory().peak_bytes() << '\n'
           << "bytes_read=" << stats.bytes_read << '\n'
           << "bytes_written=" << stats.bytes_written << '\n'
           << "PASS: " << mode << '\n';
    emit(std::cout, report.str(), use_color(1));
}

void run_file_demo(const std::filesystem::path& output) {
    const auto rows = demo_rows();
    const auto schema = demo_schema();
    rqe::ExecutionContext setup{rqe::project::make_execution_options()};
    auto input = rqe::TempRunFile::create(setup.options().temporary_directory);
    {
        rqe::RunWriter writer{input, schema, setup, rqe::project::ssd_page_bytes()};
        for (const auto& row : rows) {
            writer.append(row);
        }
        (void)writer.finish();
    }
    rqe::ExecutionContext context{rqe::project::make_execution_options()};
    const auto info = file_sort(input.path(), output, context);
    // Keep verification I/O separate from query counters.
    rqe::ExecutionContext verification{rqe::project::make_execution_options()};
    rqe::RunReader reader{output, schema, verification, rqe::project::ssd_page_bytes()};
    rqe::Row row;
    for (const auto& expected : sorted_demo_rows()) {
        if (!reader.next(row)) {
            throw std::runtime_error("File demo result ended early");
        }
        verify_row(row, expected);
    }
    if (reader.next(row) || info.row_count != rows.size() || context.stats().rows_scanned != rows.size()) {
        throw std::runtime_error("File demo returned an incorrect row count");
    }
    print_file_summary("file-demo", output, info, context);
}

void run_demo(std::string_view mode) {
    const auto schema = demo_schema();
    const auto input = demo_rows();
    rqe::ExecutionContext context{rqe::project::make_execution_options()};
    std::unique_ptr<rqe::Plan> plan;
    if (mode == "witness") {
        auto state = std::make_shared<rqe::WitnessState>();
        const rqe::SortKey key{rqe::KeyColumn{0}};
        auto scan = std::make_unique<rqe::ScanPlan>(schema, input);
        auto input_witness = std::make_unique<rqe::WitnessPlan>(
            std::move(scan), state, rqe::WitnessRole::Input);
        auto sort = std::make_unique<rqe::SortPlan>(std::move(input_witness), key);
        plan = std::make_unique<rqe::WitnessPlan>(
            std::move(sort), state, rqe::WitnessRole::Output, key, true);
    } else {
        plan = std::make_unique<rqe::ScanPlan>(schema, input);
    }
    auto rows = collect_rows(*plan, context);

    if (mode == "sort") {
        const rqe::RowComparator comparator{
            schema, rqe::SortKey{rqe::KeyColumn{0}}, context.stats()};
        rqe::stable_merge_sort(rows, comparator);
        // The expected order includes the labels, so tied rows must keep their input order.
        verify_rows(rows, sorted_demo_rows());
    } else if (mode == "witness") {
        verify_rows(rows, sorted_demo_rows());
    } else {
        verify_rows(rows, input);
    }

    const auto& stats = context.stats();
    if (stats.rows_scanned != input.size()) {
        throw std::runtime_error("Demo scan count is incorrect");
    }
    std::ostringstream report;
    report << "mode=" << mode << '\n';
    for (const auto& row : rows) {
        report << std::get<std::int64_t>(row.value(0).storage()) << '\t'
               << std::get<rqe::ValueString>(row.value(1).storage()) << '\n';
    }
    report << "rows_scanned=" << stats.rows_scanned << '\n'
           << "rows_output=" << rows.size() << '\n'
           << "row_comparisons=" << stats.row_comparisons << '\n'
           << "key_column_comparisons=" << stats.key_column_comparisons << '\n'
           << "offset_decided_comparisons=" << stats.offset_decided_comparisons << '\n'
           << "PASS: " << mode << '\n';
    emit(std::cout, report.str(), use_color(1));
}

struct SortArguments {
    std::uint64_t rows = 0;
    std::size_t memory_bytes = MEMORY_SIZE;
    rqe::queries::KeyDistribution distribution = rqe::queries::KeyDistribution::Random;
    bool compound = false;
    std::uint64_t max_rows = 200000;
    bool coding = true;
    bool cached = true;
    bool read_ahead = true;
    // The modeled device run files wait for: none, ssd or hdd.
    std::string_view device = "none";
};

struct QueryArguments {
    std::string_view mode;
    int query;
    rqe::queries::Placement placement;
    std::optional<std::uint64_t> rows;
    std::size_t memory_bytes = MEMORY_SIZE;
};

std::optional<std::uint64_t> parse_number(std::string_view text) {
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

constexpr std::array<std::pair<std::string_view, rqe::queries::KeyDistribution>, 6> distributions{{
    {"random", rqe::queries::KeyDistribution::Random},
    {"ascending", rqe::queries::KeyDistribution::Ascending},
    {"descending", rqe::queries::KeyDistribution::Descending},
    {"duplicates", rqe::queries::KeyDistribution::Duplicates},
    {"constant", rqe::queries::KeyDistribution::Constant},
    {"nulls", rqe::queries::KeyDistribution::Nulls},
}};

std::string_view distribution_name(rqe::queries::KeyDistribution distribution) {
    for (const auto& [name, value] : distributions) {
        if (value == distribution) {
            return name;
        }
    }
    return "unknown";
}

std::size_t parse_memory(std::string_view text, const char* name) {
    const auto memory = parse_number(text);
    if (!memory || *memory == 0 || *memory > MEMORY_SIZE) {
        throw std::invalid_argument(std::string{name} + " must be a whole number from 1 to " +
                                    std::to_string(MEMORY_SIZE) + " (MEMORY_SIZE), not '" + std::string{text} + "'");
    }
    return static_cast<std::size_t>(*memory);
}

std::uint64_t parse_rows(std::string_view text) {
    const auto rows = parse_number(text);
    if (!rows) {
        throw std::invalid_argument("ROWS must be a whole number, not '" + std::string{text} + "'");
    }
    return *rows;
}

// sort and the benches take ROWS and MEMORY_BYTES first, and sort-sweep takes MEMORY_BYTES first.
// The optional words after them may come in any order.
// Each bench times one setting both ways, so it does not take the word that turns that setting off.
SortArguments parse_sort_arguments(std::string_view mode, int argc, char* argv[]) {
    const bool sweep = mode == "sort-sweep";
    const bool bench = mode == "sort-bench";
    const bool read_bench = mode == "read-ahead-bench";
    const std::vector<std::string_view> rest(argv + 2, argv + argc);
    const std::size_t required = sweep ? 1 : 2;
    if (rest.size() < required) {
        throw std::invalid_argument(std::string{mode} + (sweep ? " needs MEMORY_BYTES" : " needs ROWS and MEMORY_BYTES"));
    }
    SortArguments arguments;
    if (!sweep) {
        arguments.rows = parse_rows(rest[0]);
    }
    arguments.memory_bytes = parse_memory(rest[required - 1], "MEMORY_BYTES");
    for (std::size_t i = required; i < rest.size(); i++) {
        const auto found = std::find_if(distributions.begin(), distributions.end(),
                                        [&](const auto& entry) { return entry.first == rest[i]; });
        if (found != distributions.end()) {
            arguments.distribution = found->second;
        } else if (rest[i] == "single" || rest[i] == "compound") {
            arguments.compound = rest[i] == "compound";
        } else if (rest[i] == "uncoded") {
            arguments.coding = false;
        } else if (rest[i] == "uncached" && !bench) {
            arguments.cached = false;
        } else if (rest[i] == "synchronous" && !bench && !read_bench) {
            arguments.read_ahead = false;
        } else if ((rest[i] == "ssd" || rest[i] == "hdd") && !bench) {
            arguments.device = rest[i] == "ssd" ? "ssd" : "hdd";
        } else if (const auto max_rows = parse_number(rest[i]); sweep && max_rows) {
            if (*max_rows == 0) {
                throw std::invalid_argument("MAX_ROWS must be positive");
            }
            arguments.max_rows = *max_rows;
        } else {
            throw std::invalid_argument("unknown option '" + std::string{rest[i]} +
                                        "' (options: random, ascending, descending, duplicates, constant, nulls, "
                                        "single, compound, uncoded" + (bench ? "" : ", uncached") +
                                        (bench || read_bench ? "" : ", synchronous") + (bench ? "" : ", ssd, hdd") +
                                        (sweep ? ", or a positive MAX_ROWS)" : ")"));
        }
    }
    return arguments;
}

bool is_query_mode(std::string_view mode) {
    return mode.size() == 7 && mode.substr(0, 6) == "query-" && mode[6] >= '1' && mode[6] <= '6';
}

// Queries 5 and 6 also take a placement: query 5 defaults to InStream grouping and query 6 to its two-operator in-sort distinct plan.
QueryArguments parse_query_arguments(std::string_view mode, int argc, char* argv[]) {
    QueryArguments arguments{mode, mode[6] - '0', rqe::queries::Placement::InStream, std::nullopt};
    if (arguments.query == 6) {
        arguments.placement = rqe::queries::Placement::InSort;
    }
    std::vector<std::string_view> rest(argv + 2, argv + argc);
    if (!rest.empty() && (rest.front() == "in-stream" || rest.front() == "in-sort")) {
        if (arguments.query < 5) {
            throw std::invalid_argument("in-stream and in-sort apply only to query-5 and query-6");
        }
        arguments.placement = rest.front() == "in-sort" ? rqe::queries::Placement::InSort
                                                        : rqe::queries::Placement::InStream;
        rest.erase(rest.begin());
    }
    if (rest.empty()) {
        return arguments;
    }
    if (rest.size() != 2) {
        const std::string reason = rest.size() == 1 ? " needs ROWS and MEMORY_BYTES together, not just '" +
                                                          std::string{rest[0]} + "'"
                                                    : std::string{" has too many arguments"};
        throw std::invalid_argument(std::string{mode} + reason);
    }
    arguments.rows = parse_rows(rest[0]);
    arguments.memory_bytes = parse_memory(rest[1], "MEMORY_BYTES");
    return arguments;
}

struct SortOutcome {
    rqe::SortMetrics metrics;
    std::uint64_t rows = 0;
    std::uint64_t comparisons = 0;
    std::uint64_t key_comparisons = 0;
    std::uint64_t offset_decided = 0;
    std::uint64_t bytes_read = 0;
    std::uint64_t bytes_written = 0;
    std::size_t peak_bytes = 0;
    // What each storage tier carried in a tiered sort, SSD first, and what it still held once the sort closed.
    struct Tier {
        std::filesystem::path root;
        std::uint64_t bytes_written = 0;
        std::uint64_t bytes_read = 0;
        std::uint64_t peak_bytes = 0;
        std::uint64_t final_bytes = 0;
    };
    std::array<Tier, 2> tiers{};
};

// The device parameters in MemHierarchy.h for ssd or hdd, and none for any other name.
void apply_device(rqe::ExecutionOptions& options, std::string_view device) {
    if (device == "ssd") {
        options.device_latency_seconds = SSD_LATENCY;
        options.device_bandwidth_bytes_per_second = SSD_BANDWIDTH;
    } else if (device == "hdd") {
        options.device_latency_seconds = HDD_LATENCY;
        options.device_bandwidth_bytes_per_second = HDD_BANDWIDTH;
    }
}

// Runs one witnessed sort of rows under the arguments' settings and independently checks key order and, among tied keys, the order seq requires.
// A sort held in memory reaches no other check, so each trial checks for an interrupt as it starts and for each row it checks.
SortOutcome sort_once(const SortArguments& arguments, std::uint64_t rows, bool witnessed = true,
                      const std::optional<rqe::StorageTierOptions>& tiers = std::nullopt) {
    rqe::check_interrupt();
    auto execution_options = rqe::project::make_execution_options(arguments.memory_bytes);
    execution_options.storage_tiers = tiers;
    execution_options.offset_value_coding = arguments.coding;
    if (!arguments.cached) {
        execution_options.cache_bytes = 0;
    }
    execution_options.read_ahead = arguments.read_ahead;
    apply_device(execution_options, arguments.device);
    rqe::ExecutionContext context{execution_options};
    rqe::queries::QueryOptions options;
    options.witnessed = witnessed;
    const bool compound = arguments.compound;
    const auto plan = rqe::queries::make_sort(rqe::queries::generated_sort_relation(rows, arguments.distribution),
                                              compound, options);
    std::uint64_t emitted = 0;
    std::optional<std::int64_t> previous_key;
    std::int64_t previous_seq = 0;
    const auto visit = [&](const rqe::Row& row) {
        rqe::check_interrupt();
        const auto& key = row.value(0);
        const auto current_key = key.is_null() ? std::nullopt
                                               : std::optional{std::get<std::int64_t>(key.storage())};
        const auto seq = std::get<std::int64_t>(row.value(1).storage());
        if (emitted > 0) {
            // NULL keys sort last, so a non-NULL key may never follow one.
            const bool ascending = !previous_key ? !current_key : !current_key || *previous_key <= *current_key;
            const bool tied = previous_key == current_key;
            if (!ascending || (tied && (compound ? previous_seq <= seq : previous_seq >= seq))) {
                throw std::runtime_error("Sort output is out of order or unstable");
            }
        }
        previous_key = current_key;
        previous_seq = seq;
        emitted++;
    };
    context.run_with_checked_storage([&] { for_each_row(*plan, context, visit); });
    if (emitted != rows) {
        throw std::runtime_error("Sort output has the wrong number of rows");
    }
    const auto& stats = context.stats();
    SortOutcome outcome{stats.sort_metrics.back(), emitted, stats.row_comparisons, stats.key_column_comparisons,
                        stats.offset_decided_comparisons, stats.bytes_read, stats.bytes_written, context.memory().peak_bytes()};
    if (tiers) {
        auto& storage = context.storage_tiers();
        const rqe::StorageTier* sides[] = {&storage.ssd(), &storage.hdd()};
        for (std::size_t i = 0; i < 2; i++) {
            outcome.tiers[i] = {sides[i]->root(), sides[i]->transfers().bytes_written, sides[i]->transfers().bytes_read,
                                sides[i]->quota().peak_bytes(), sides[i]->quota().live_bytes()};
        }
    }
    return outcome;
}

double comparison_ratio(const SortOutcome& outcome);

struct TierSortArguments {
    SortArguments sort;
    std::uint64_t ssd_bytes = SSD_SIZE;
    std::uint64_t hdd_bytes = HDD_SIZE;
    std::optional<std::filesystem::path> ssd_dir;
    std::optional<std::filesystem::path> hdd_dir;
    bool model = false;
    bool require_both = false;
};

TierSortArguments parse_sort_tiers_arguments(int argc, char* argv[]) {
    if (argc < 4) {
        throw std::invalid_argument("sort-tiers takes ROWS and MEMORY_BYTES, then its options");
    }
    TierSortArguments arguments;
    arguments.sort.rows = parse_rows(argv[2]);
    arguments.sort.memory_bytes = parse_memory(argv[3], "MEMORY_BYTES");
    for (int i = 4; i < argc; i++) {
        const std::string_view flag = argv[i];
        const auto value = [&]() -> std::string_view {
            if (i + 1 >= argc) {
                throw std::invalid_argument(std::string{flag} + " needs a value");
            }
            return argv[++i];
        };
        const auto bytes = [&] {
            const auto text = value();
            const auto number = parse_number(text);
            if (!number) {
                throw std::invalid_argument(std::string{flag} + " needs a byte count, not '" + std::string{text} + "'");
            }
            return *number;
        };
        if (flag == "--ssd-bytes") {
            arguments.ssd_bytes = bytes();
        } else if (flag == "--hdd-bytes") {
            arguments.hdd_bytes = bytes();
        } else if (flag == "--ssd-dir") {
            arguments.ssd_dir = std::filesystem::path{value()};
        } else if (flag == "--hdd-dir") {
            arguments.hdd_dir = std::filesystem::path{value()};
        } else if (flag == "--model") {
            arguments.model = true;
        } else if (flag == "--require-both-tiers") {
            arguments.require_both = true;
        } else {
            throw std::invalid_argument("unknown sort-tiers option '" + std::string{flag} + "'");
        }
    }
    if (arguments.ssd_dir.has_value() != arguments.hdd_dir.has_value()) {
        throw std::invalid_argument("--ssd-dir and --hdd-dir go together");
    }
    return arguments;
}

// Sorts generated rows with its runs on an SSD and an HDD tier, then checks each tier against its capacity and that both end empty.
// Without directories it makes two under the temporary directory and removes them afterwards, so the demo runs on one drive.
// With --require-both-tiers, as make sort-tiers runs it, both tiers must have been written and read.
void run_sort_tiers(const TierSortArguments& arguments) {
    namespace fs = std::filesystem;
    std::optional<fs::path> owned;
    fs::path ssd_dir = arguments.ssd_dir.value_or(fs::path{});
    fs::path hdd_dir = arguments.hdd_dir.value_or(fs::path{});
    if (!arguments.ssd_dir) {
        owned = fs::temp_directory_path() / ("rqe-tiers-" + std::to_string(std::random_device{}()));
        ssd_dir = *owned / "ssd";
        hdd_dir = *owned / "hdd";
        fs::create_directories(ssd_dir);
        fs::create_directories(hdd_dir);
    }
    struct Owned {
        std::optional<fs::path>& path;
        ~Owned() {
            if (path) {
                std::error_code ignored;
                fs::remove_all(*path, ignored);
            }
        }
    } cleanup{owned};
    const bool model = arguments.model;
    const rqe::StorageTierOptions tiers{{ssd_dir, arguments.ssd_bytes, SSD_PAGE_SIZE, model ? SSD_LATENCY : 0, model ? SSD_BANDWIDTH : 0},
                                        {hdd_dir, arguments.hdd_bytes, HDD_PAGE_SIZE, model ? HDD_LATENCY : 0, model ? HDD_BANDWIDTH : 0}};
    const auto outcome = sort_once(arguments.sort, arguments.sort.rows, true, tiers);
    const auto& ssd = outcome.tiers[0];
    const auto& hdd = outcome.tiers[1];
    if ((arguments.ssd_bytes && ssd.peak_bytes > arguments.ssd_bytes) || (arguments.hdd_bytes && hdd.peak_bytes > arguments.hdd_bytes)) {
        throw std::runtime_error("A storage tier held more than its capacity");
    }
    if (!arguments.ssd_bytes && (ssd.bytes_written || ssd.bytes_read)) {
        throw std::runtime_error("A disabled SSD tier carried run bytes");
    }
    if (ssd.final_bytes || hdd.final_bytes) {
        throw std::runtime_error("A storage tier still held run files after the sort");
    }
    const bool mixed = ssd.bytes_read > 0 && hdd.bytes_read > 0;
    if (arguments.require_both && (!ssd.bytes_written || !hdd.bytes_written || !mixed)) {
        throw std::runtime_error("The runs did not use both tiers, so the SSD capacity is too large or the input too small");
    }
    std::ostringstream report;
    report << "mode=sort-tiers\n"
           << "rows=" << arguments.sort.rows << '\n'
           << "memory_bytes=" << arguments.sort.memory_bytes << '\n'
           << "roots=" << (owned ? "demo directories, removed afterwards" : "given") << '\n'
           << "ssd_root=" << ssd.root.string() << '\n'
           << "ssd_capacity_bytes=" << arguments.ssd_bytes << (arguments.ssd_bytes ? "" : " (disabled)") << '\n'
           << "hdd_root=" << hdd.root.string() << '\n'
           << "hdd_capacity_bytes=" << arguments.hdd_bytes << (arguments.hdd_bytes ? "" : " (unlimited)") << '\n'
           << "modeled_io=" << (model ? "on" : "off") << '\n'
           << "rows_output=" << outcome.rows << '\n'
           << "initial_runs=" << outcome.metrics.initial_run_count << '\n'
           << "intermediate_merges=" << outcome.metrics.intermediate_merge_count << '\n'
           << "final_fan_in=" << outcome.metrics.final_fan_in << '\n'
           << "row_comparisons=" << outcome.comparisons << '\n'
           << "comparisons_per_log2_factorial=" << comparison_ratio(outcome) << '\n';
    for (const auto& [name, tier] : {std::pair{"ssd", &ssd}, std::pair{"hdd", &hdd}}) {
        report << name << "_bytes_written=" << tier->bytes_written << '\n'
               << name << "_bytes_read=" << tier->bytes_read << '\n'
               << name << "_peak_bytes=" << tier->peak_bytes << '\n'
               << name << "_final_bytes=" << tier->final_bytes << '\n';
    }
    report << "mixed_tier_merge=" << (mixed ? "yes" : "no") << '\n'
           << "peak_accounted_bytes=" << outcome.peak_bytes << '\n'
           << "PASS: sort-tiers\n";
    emit(std::cout, report.str(), use_color(1));
}

// Comparisons relative to the log2(N!) lower bound for distinct keys.
double comparison_ratio(const SortOutcome& outcome) {
    const double bound = rqe::log2_factorial(outcome.rows);
    return bound > 0 ? static_cast<double>(outcome.comparisons) / bound : 0.0;
}

void print_sort_header(std::ostream& output, std::string_view mode, const SortArguments& arguments) {
    output << "mode=" << mode << '\n'
           << "distribution=" << distribution_name(arguments.distribution) << '\n'
           << "key=" << (arguments.compound ? "compound" : "single") << '\n'
           << "memory_bytes=" << arguments.memory_bytes << '\n'
           << "offset_coding=" << (arguments.coding ? "on" : "off") << '\n'
           << "cache_size_runs=" << (mode == "sort-bench" ? "compared" : arguments.cached ? "on" : "off") << '\n'
           << "read_ahead=" << (mode == "read-ahead-bench" ? "compared" : arguments.read_ahead ? "on" : "off") << '\n'
           << "device=" << arguments.device << '\n';
}

void run_sort(const SortArguments& arguments) {
    const auto outcome = sort_once(arguments, arguments.rows);
    rqe::ExecutionStats stats;
    stats.sort_metrics.push_back(outcome.metrics);
    std::ostringstream report;
    print_sort_header(report, "sort", arguments);
    report << "rows_output=" << outcome.rows << '\n'
           << "row_comparisons=" << outcome.comparisons << '\n'
           << "key_column_comparisons=" << outcome.key_comparisons << '\n'
           << "offset_decided_comparisons=" << outcome.offset_decided << '\n'
           << "comparisons_per_log2_factorial=" << comparison_ratio(outcome) << '\n';
    print_sort_metrics(report, stats);
    report << "peak_accounted_bytes=" << outcome.peak_bytes << '\n'
           << "bytes_read=" << outcome.bytes_read << '\n'
           << "bytes_written=" << outcome.bytes_written << '\n'
           << "PASS: sort\n";
    emit(std::cout, report.str(), use_color(1));
}

// Largest row count in [low, max_rows] that holds, given that low holds.
// It assumes that holding is monotone in the row count.
template <typename Holds>
std::uint64_t largest_holding(std::uint64_t low, std::uint64_t max_rows, Holds&& holds) {
    std::uint64_t high = std::max<std::uint64_t>(low, 1);
    while (high < max_rows && holds(std::min(2 * high, max_rows))) {
        high = std::min(2 * high, max_rows);
    }
    if (high == max_rows) {
        return high;
    }
    std::uint64_t failing = std::min(2 * high, max_rows);
    while (failing - high > 1) {
        const std::uint64_t middle = high + (failing - high) / 2;
        if (holds(middle)) {
            high = middle;
        } else {
            failing = middle;
        }
    }
    return high;
}

// Sorts on both sides of the largest in-memory input and the largest single-merge input, so the table shows whether I/O and comparisons change smoothly.
// The boundary search runs without witnesses, since it only needs the metrics, and every table row is witnessed.
// Times one sort with cache-sized runs and with whole batches, five times each and alternating, after a witnessed sort of each checks the output.
// Medians vary between machines and builds, so they are reported but never asserted.
void run_sort_bench(const SortArguments& arguments) {
    const auto once = [&](bool cached, bool witnessed) {
        auto settings = arguments;
        settings.cached = cached;
        return sort_once(settings, arguments.rows, witnessed);
    };
    const auto cached = once(true, true);
    const auto whole = once(false, true);
    if (cached.rows != whole.rows || cached.bytes_written != whole.bytes_written) {
        throw std::runtime_error("Cache-sized runs changed the rows or the spills");
    }
    std::vector<double> cached_ms;
    std::vector<double> whole_ms;
    for (int round = 0; round < 5; round++) {
        for (const bool use_cache : {true, false}) {
            const auto start = std::chrono::steady_clock::now();
            (void)once(use_cache, false);
            (use_cache ? cached_ms : whole_ms)
                .push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        }
    }
    std::sort(cached_ms.begin(), cached_ms.end());
    std::sort(whole_ms.begin(), whole_ms.end());
    std::ostringstream report;
    print_sort_header(report, "sort-bench", arguments);
    report << std::fixed << std::setprecision(1) << "rows_output=" << cached.rows << '\n'
           << "cache_runs=" << cached.metrics.cache_runs << '\n'
           << "row_comparisons_cached=" << cached.comparisons << '\n'
           << "row_comparisons_whole=" << whole.comparisons << '\n'
           << "bytes_written=" << cached.bytes_written << '\n'
           << "median_ms_cached=" << cached_ms[2] << '\n'
           << "median_ms_whole=" << whole_ms[2] << '\n'
           << "faster_percent=" << 100 * (whole_ms[2] - cached_ms[2]) / whole_ms[2] << '\n'
           << "PASS: sort-bench\n";
    emit(std::cout, report.str(), use_color(1));
}

// Times one sort with read-ahead and with every block read on demand, five times each and alternating, after a witnessed sort of each checks the output.
// Both ways must compare, read and write exactly alike, and only the timing and the waits for prefetched blocks may differ.
// Medians vary between machines, builds and devices, so they are reported but never asserted.
void run_read_ahead_bench(const SortArguments& arguments) {
    const auto once = [&](bool read_ahead, bool witnessed) {
        auto settings = arguments;
        settings.read_ahead = read_ahead;
        return sort_once(settings, arguments.rows, witnessed);
    };
    const auto ahead = once(true, true);
    const auto demand = once(false, true);
    if (ahead.rows != demand.rows || ahead.comparisons != demand.comparisons ||
        ahead.bytes_read != demand.bytes_read || ahead.bytes_written != demand.bytes_written) {
        throw std::runtime_error("Read-ahead changed the rows, the comparisons or the bytes read or written");
    }
    std::vector<double> ahead_ms;
    std::vector<double> demand_ms;
    for (int round = 0; round < 5; round++) {
        for (const bool read_ahead : {true, false}) {
            const auto start = std::chrono::steady_clock::now();
            (void)once(read_ahead, false);
            (read_ahead ? ahead_ms : demand_ms)
                .push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        }
    }
    std::sort(ahead_ms.begin(), ahead_ms.end());
    std::sort(demand_ms.begin(), demand_ms.end());
    const auto& metrics = ahead.metrics;
    std::ostringstream report;
    print_sort_header(report, "read-ahead-bench", arguments);
    report << std::fixed << std::setprecision(1) << "rows_output=" << ahead.rows << '\n'
           << "initial_runs=" << metrics.initial_run_count << '\n'
           << "intermediate_merges=" << metrics.intermediate_merge_count << '\n'
           << "final_fan_in=" << metrics.final_fan_in << '\n'
           << "merge_buffer_bytes_read_ahead=" << metrics.merge_buffer_bytes << '\n'
           << "merge_buffer_bytes_on_demand=" << demand.metrics.merge_buffer_bytes << '\n'
           << "read_ahead_buffers=" << metrics.read_ahead_buffers << '\n'
           << "demand_blocks=" << metrics.demand_blocks << '\n'
           << "prefetched_blocks=" << metrics.prefetched_blocks << '\n'
           << "prefetch_waits=" << metrics.prefetch_waits << '\n'
           << "forecast_comparisons=" << metrics.forecast_comparisons << '\n'
           << "row_comparisons=" << ahead.comparisons << '\n'
           << "bytes_read=" << ahead.bytes_read << '\n'
           << "bytes_written=" << ahead.bytes_written << '\n'
           << "peak_accounted_bytes_read_ahead=" << ahead.peak_bytes << '\n'
           << "peak_accounted_bytes_on_demand=" << demand.peak_bytes << '\n'
           << "median_ms_read_ahead=" << ahead_ms[2] << '\n'
           << "median_ms_on_demand=" << demand_ms[2] << '\n'
           << "faster_percent=" << 100 * (demand_ms[2] - ahead_ms[2]) / demand_ms[2] << '\n'
           << "PASS: read-ahead-bench\n";
    emit(std::cout, report.str(), use_color(1));
}

void run_sort_sweep(const SortArguments& arguments) {
    const auto search = [&](std::uint64_t rows) {
        return sort_once(arguments, rows, false).metrics;
    };
    const std::uint64_t max_rows = arguments.max_rows;
    const std::uint64_t fit = largest_holding(1, max_rows, [&](std::uint64_t rows) {
        return search(rows).initial_run_count == 0;
    });
    const std::uint64_t single = fit == max_rows ? fit : largest_holding(fit + 1, max_rows, [&](std::uint64_t rows) {
        return search(rows).intermediate_merge_count == 0;
    });
    std::vector<std::uint64_t> sizes{0, 1, 2, 3, fit - 1, fit, fit + 1, fit + 2, fit + fit / 16, fit + fit / 4,
                                     fit + fit / 2, 2 * fit, 4 * fit, max_rows};
    if (single < max_rows) {
        sizes.insert(sizes.end(), {single - 1, single, single + 1, single + single / 8, 2 * single});
    }
    std::sort(sizes.begin(), sizes.end());
    sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
    std::erase_if(sizes, [&](std::uint64_t rows) { return rows > max_rows; });
    const auto boundary = [&](std::uint64_t rows) {
        return rows < max_rows ? std::to_string(rows)
                               : "at least " + std::to_string(rows) + " (raise MAX_ROWS to find it)";
    };

    std::ostringstream report;
    print_sort_header(report, "sort-sweep", arguments);
    report << "max_rows=" << max_rows << '\n'
           << "largest_in_memory_rows=" << boundary(fit) << '\n'
           << "largest_single_merge_rows=" << boundary(single) << '\n'
           << "rows\tinitial_runs\tspilled_rows\tresident_rows\tintermediate_merges\tfinal_fan_in"
           << "\tbytes_written\tcomparisons\tcomparisons_per_log2_factorial\tpeak_accounted_bytes\n";
    for (const auto rows : sizes) {
        const auto outcome = sort_once(arguments, rows);
        const auto& metrics = outcome.metrics;
        report << rows << '\t' << metrics.initial_run_count << '\t' << metrics.initial_run_rows << '\t'
               << metrics.in_memory_rows << '\t' << metrics.intermediate_merge_count << '\t'
               << metrics.final_fan_in << '\t' << outcome.bytes_written << '\t' << outcome.comparisons << '\t'
               << comparison_ratio(outcome) << '\t' << outcome.peak_bytes << '\n';
    }
    report << "PASS: sort-sweep\n";
    emit(std::cout, report.str(), use_color(1));
}

struct RunArguments {
    rqe::queries::PipelineSpec spec;
    std::size_t memory_bytes = MEMORY_SIZE;
    std::optional<std::filesystem::path> output;
    bool stats = false;
    bool witnessed = true;
    bool coding = true;
    bool cached = true;
    bool read_ahead = true;
};

rqe::MergeJoinMode parse_mode(std::string_view text) {
    static const std::array<std::pair<std::string_view, rqe::MergeJoinMode>, 11> modes{{
        {"inner", rqe::MergeJoinMode::Inner}, {"left", rqe::MergeJoinMode::LeftOuter},
        {"right", rqe::MergeJoinMode::RightOuter}, {"full", rqe::MergeJoinMode::FullOuter},
        {"left-semi", rqe::MergeJoinMode::LeftSemi}, {"right-semi", rqe::MergeJoinMode::RightSemi},
        {"left-anti", rqe::MergeJoinMode::LeftAnti}, {"right-anti", rqe::MergeJoinMode::RightAnti},
        {"intersect", rqe::MergeJoinMode::Intersect}, {"union", rqe::MergeJoinMode::Union},
        {"except", rqe::MergeJoinMode::Except}}};
    for (const auto& [name, mode] : modes) {
        if (name == text) {
            return mode;
        }
    }
    throw std::invalid_argument("unknown join mode '" + std::string{text} + "'");
}

// Flags may come in any order, and every flag takes one value except the switches and --distinct, whose key is optional.
RunArguments parse_run_arguments(int argc, char* argv[]) {
    namespace queries = rqe::queries;
    RunArguments arguments;
    auto& spec = arguments.spec;
    std::optional<std::string> input;
    std::optional<std::string> schema;
    std::optional<std::string> join_input;
    std::optional<std::string> join_schema;
    std::optional<std::string> mode;
    bool header = true;
    bool in_stream = false;
    int operations = 0;
    std::vector<std::string_view> seen;
    for (int i = 2; i < argc; i++) {
        const std::string_view flag = argv[i];
        // A repeated flag would silently replace the first, so it is rejected.
        if (std::find(seen.begin(), seen.end(), flag) != seen.end()) {
            throw std::invalid_argument(std::string{flag} + " is given twice");
        }
        seen.push_back(flag);
        const auto value = [&]() -> std::string {
            if (i + 1 >= argc) {
                throw std::invalid_argument(std::string{flag} + " needs a value");
            }
            return argv[++i];
        };
        const auto operation = [&](queries::Operation chosen) {
            spec.operation = chosen;
            operations++;
        };
        if (flag == "--input") {
            input = value();
        } else if (flag == "--schema") {
            schema = value();
        } else if (flag == "--where") {
            spec.where = value();
        } else if (flag == "--sort") {
            operation(queries::Operation::Sort);
            spec.keys = value();
        } else if (flag == "--distinct") {
            operation(queries::Operation::Distinct);
            if (i + 1 < argc && !std::string_view{argv[i + 1]}.starts_with("--")) {
                spec.keys = argv[++i];
            }
        } else if (flag == "--group") {
            operation(queries::Operation::Group);
            spec.keys = value();
        } else if (flag == "--agg") {
            spec.aggregates = value();
        } else if (flag == "--join") {
            operation(queries::Operation::Join);
            join_input = value();
        } else if (flag == "--join-schema") {
            join_schema = value();
        } else if (flag == "--on") {
            spec.on = value();
        } else if (flag == "--mode") {
            mode = value();
        } else if (flag == "--hash") {
            spec.hash = true;
        } else if (flag == "--select") {
            spec.select = value();
        } else if (flag == "--memory") {
            arguments.memory_bytes = parse_memory(value(), "--memory");
        } else if (flag == "--output") {
            arguments.output = value();
        } else if (flag == "--in-stream") {
            in_stream = true;
        } else if (flag == "--no-header") {
            header = false;
        } else if (flag == "--stats") {
            arguments.stats = true;
        } else if (flag == "--no-witness") {
            arguments.witnessed = false;
        } else if (flag == "--no-offset-coding") {
            arguments.coding = false;
        } else if (flag == "--no-cache-runs") {
            arguments.cached = false;
        } else if (flag == "--no-read-ahead") {
            arguments.read_ahead = false;
        } else {
            throw std::invalid_argument("unknown flag '" + std::string{flag} + "'");
        }
    }
    if (!input || !schema) {
        throw std::invalid_argument("run needs --input and --schema");
    }
    if (operations > 1) {
        throw std::invalid_argument("choose at most one of --sort, --distinct, --group and --join");
    }
    const bool joining = spec.operation == queries::Operation::Join;
    if (!spec.aggregates.empty() && spec.operation != queries::Operation::Group) {
        throw std::invalid_argument("--agg needs --group");
    }
    if (!joining && (join_schema || !spec.on.empty() || mode || spec.hash)) {
        throw std::invalid_argument("--join-schema, --on, --mode and --hash need --join");
    }
    if (in_stream && spec.operation != queries::Operation::Distinct && spec.operation != queries::Operation::Group) {
        throw std::invalid_argument("--in-stream needs --distinct or --group");
    }
    if (joining && !join_schema) {
        throw std::invalid_argument("--join needs --join-schema");
    }
    spec.input = queries::Source{*input, rqe::parse_schema(*schema), header};
    if (joining) {
        spec.right = queries::Source{*join_input, rqe::parse_schema(*join_schema), header};
        spec.mode = mode ? parse_mode(*mode) : rqe::MergeJoinMode::Inner;
    }
    spec.placement = in_stream ? rqe::queries::Placement::InStream : rqe::queries::Placement::InSort;
    return arguments;
}

// Streams the result as CSV to standard output, or to the --output file, and reports measurements on standard error.
void run_pipeline(const RunArguments& arguments, const rqe::Plan& plan, rqe::ExecutionContext& context,
                  std::size_t buffer_bytes) {
    rqe::CsvOptions csv;
    csv.header = arguments.spec.input.header;
    std::uint64_t rows = 0;
    if (arguments.output && rqe::queries::is_csv(*arguments.output)) {
        csv.delimiter = rqe::queries::csv_delimiter(*arguments.output);
        rows = rqe::write_csv(plan, *arguments.output, context, csv, buffer_bytes);
    } else if (arguments.output) {
        rows = rqe::write_result(plan, *arguments.output, context, buffer_bytes).row_count;
    } else {
        try {
            rows = rqe::write_csv(plan, std::cout, context, csv, buffer_bytes);
        } catch (const std::runtime_error& error) {
            // A rejected write to std::cout reports the same failure as every other command, unless an interrupt stopped it.
            if (!std::cout) {
                rqe::check_interrupt();
                throw std::runtime_error("Cannot write to standard output");
            }
            throw;
        }
    }
    if (arguments.stats) {
        const auto& stats = context.stats();
        std::ostringstream report;
        report << "rows_scanned=" << stats.rows_scanned << '\n'
               << "rows_output=" << rows << '\n'
               << "row_comparisons=" << stats.row_comparisons << '\n'
               << "key_column_comparisons=" << stats.key_column_comparisons << '\n'
               << "offset_decided_comparisons=" << stats.offset_decided_comparisons << '\n'
               << "sort_passes=" << stats.sort_metrics.size() << '\n';
        print_sort_metrics(report, stats);
        print_hash_join_metrics(report, stats);
        report << "peak_accounted_bytes=" << context.memory().peak_bytes() << '\n'
               << "bytes_read=" << stats.bytes_read << '\n'
               << "bytes_written=" << stats.bytes_written << '\n';
        emit(std::cerr, report.str(), use_color(2));
    }
}

// Argument and plan errors exit with 2 before anything runs, and failures while running exit with 1.
// Opens the SQL shell, or runs the given scripts and statements, with the budget capped at MEMORY_SIZE like every command.
int sql_command(int argc, char* argv[]) {
    rqe::sql::ShellOptions options;
    options.session.memory_bytes = MEMORY_SIZE;
    try {
        for (int i = 2; i < argc; i++) {
            const std::string_view flag = argv[i];
            const auto value = [&]() -> std::string {
                if (i + 1 >= argc) {
                    throw std::invalid_argument(std::string{flag} + " needs a value");
                }
                return argv[++i];
            };
            if (flag == "--data") {
                options.session.data_root = value();
            } else if (flag == "--memory") {
                options.session.memory_bytes = parse_memory(value(), "--memory");
            } else if (flag == "-f") {
                options.scripts.push_back(value());
            } else if (flag == "-c") {
                options.commands.push_back(value());
            } else if (flag == "--no-witness") {
                options.session.witnessed = false;
            } else if (flag == "--hash") {
                options.session.hash_joins = true;
            } else if (flag == "--stats") {
                options.stats = true;
            } else {
                throw std::invalid_argument("unknown option '" + std::string{flag} + "'");
            }
        }
    } catch (const std::exception& error) {
        std::cerr << "Invalid sql arguments: " << error.what() << "\nRun Test.exe --help for usage.\n";
        return 2;
    }
#if defined(_WIN32)
    options.interactive = options.commands.empty() && options.scripts.empty() && _isatty(_fileno(stdin));
#else
    options.interactive = options.commands.empty() && options.scripts.empty() && isatty(STDIN_FILENO);
#endif
    options.color = use_color(1);
    if (options.interactive) {
#if !defined(_WIN32)
        // ANSI screen clearing is supported on compatible Unix terminals.
        options.can_clear_screen = supports_terminal_controls(1);
#endif
        options.read_line = rqe::sql::terminal_line_reader(options.color);
    }
    try {
        return rqe::sql::run_shell(options, std::cin, std::cout, std::cerr);
    } catch (const std::exception& error) {
        std::cerr << "ERROR: " << error.what() << '\n';
        return 1;
    }
}

int run_command(int argc, char* argv[]) {
    RunArguments arguments;
    std::unique_ptr<rqe::Plan> plan;
    rqe::queries::QueryOptions options;
    std::size_t buffer_bytes = 0;
    try {
        arguments = parse_run_arguments(argc, argv);
        options.witnessed = arguments.witnessed;
        options.witness_filter_bits = witness_filter_bits(arguments.memory_bytes);
        buffer_bytes = std::clamp<std::size_t>(arguments.memory_bytes / 16, 64,
                                               std::max<std::size_t>(rqe::project::ssd_page_bytes(), 64));
        plan = rqe::queries::make_pipeline(arguments.spec, options, buffer_bytes);
    } catch (const std::invalid_argument& error) {
        std::cerr << paint("Invalid run arguments: ", "\x1b[1;31m", use_color(2)) << error.what()
                  << "\nRun Test.exe --help for usage.\n";
        return 2;
    }
    try {
        auto execution_options = rqe::project::make_execution_options(arguments.memory_bytes);
        execution_options.offset_value_coding = arguments.coding;
        if (!arguments.cached) {
            execution_options.cache_bytes = 0;
        }
        execution_options.read_ahead = arguments.read_ahead;
        rqe::ExecutionContext context{execution_options};
        run_pipeline(arguments, *plan, context, buffer_bytes);
        require_stdout();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << paint("ERROR: ", "\x1b[1;31m", use_color(2)) << error.what() << '\n';
        return 1;
    }
}

// Each fixture query's exact output in order, one tab-separated line per row.
std::vector<std::string_view> expected_fixture_lines(int query) {
    static const std::vector<std::string_view> query_1{
        "1\tAnn\tjunior\t1\t764\tA", "1\tAnn\tjunior\t1\t540\tD", "2\tBob\tsenior\t2\t764\tD",
        "2\tBob\tsenior\t2\t640\tB", "2\tBea\tjunior\t2\t764\tD", "2\tBea\tjunior\t2\t640\tB",
        "3\tCy\tjunior\t3\t540\tD", "3\tCy\tjunior\t3\t764\tNULL", "4\tDi\tNULL\t4\t999\tD"};
    switch (query) {
        case 1:
            return query_1;
        case 2:
            return {"1\tAnn\tjunior\t1\t540\tD", "2\tBea\tjunior\t2\t764\tD", "3\tCy\tjunior\t3\t540\tD"};
        case 3: {
            auto lines = query_1;
            lines.push_back("5\tEd\tjunior\tNULL\tNULL\tNULL");
            return lines;
        }
        case 4:
            return {"1\tAnn\tjunior\t1\t540\tD\t540\tAlgorithms", "3\tCy\tjunior\t3\t540\tD\t540\tAlgorithms",
                    "2\tBob\tsenior\t2\t640\tB\t640\tNetworks", "2\tBea\tjunior\t2\t640\tB\t640\tNetworks",
                    "1\tAnn\tjunior\t1\t764\tA\t764\tAdvanced DBMS", "2\tBob\tsenior\t2\t764\tD\t764\tAdvanced DBMS",
                    "2\tBea\tjunior\t2\t764\tD\t764\tAdvanced DBMS", "3\tCy\tjunior\t3\t764\tNULL\t764\tAdvanced DBMS"};
        case 5:
            return {"w\t3", "x\t3", "y\t0", "z\t1", "NULL\t2"};
        default:
            return {"w\t1", "x\t2", "y\t0", "z\t1", "NULL\t1"};
    }
}

std::string format_row(const rqe::Row& row) {
    std::string line;
    for (std::size_t i = 0; i < row.column_count(); i++) {
        if (i > 0) {
            line += '\t';
        }
        const auto& value = row.value(i);
        if (value.is_null()) {
            line += "NULL";
        } else if (const auto* integer = std::get_if<std::int64_t>(&value.storage())) {
            line += std::to_string(*integer);
        } else if (const auto* text = std::get_if<rqe::ValueString>(&value.storage())) {
            line.append(text->data(), text->size());
        } else if (const auto* number = std::get_if<double>(&value.storage())) {
            line += std::to_string(*number);
        } else {
            line += std::get<bool>(value.storage()) ? "true" : "false";
        }
    }
    return line;
}

// Generated inputs hold three enrollments per student and one course per twenty students, at least ten.
std::unique_ptr<rqe::Plan> build_query(const QueryArguments& arguments, const rqe::queries::QueryOptions& options) {
    namespace queries = rqe::queries;
    const auto scan = [](rqe::Schema schema, std::vector<rqe::Row> rows) -> std::unique_ptr<rqe::Plan> {
        return std::make_unique<rqe::ScanPlan>(std::move(schema), std::move(rows));
    };
    if (arguments.query >= 5) {
        auto relation = arguments.rows ?
            queries::generated_grouping_relation(*arguments.rows, *arguments.rows / 10 + 1) :
            scan(queries::grouping_relation_schema(), queries::grouping_relation_fixture());
        return arguments.query == 5 ? queries::make_query_5(std::move(relation), options)
                                    : queries::make_query_6(std::move(relation), options);
    }
    std::unique_ptr<rqe::Plan> students;
    std::unique_ptr<rqe::Plan> enrollment;
    std::unique_ptr<rqe::Plan> courses;
    if (arguments.rows) {
        const std::uint64_t count = *arguments.rows;
        const std::uint64_t course_count = std::max<std::uint64_t>(count / 20, 10);
        students = queries::generated_students(count);
        enrollment = queries::generated_enrollment(3 * count, count, course_count);
        courses = queries::generated_courses(course_count);
    } else {
        students = scan(queries::students_schema(), queries::students_fixture());
        enrollment = scan(queries::enrollment_schema(), queries::enrollment_fixture());
        courses = scan(queries::courses_schema(), queries::courses_fixture());
    }
    switch (arguments.query) {
        case 1:
            return queries::make_query_1(std::move(students), std::move(enrollment), options);
        case 2:
            return queries::make_query_2(std::move(students), std::move(enrollment), options);
        case 3:
            return queries::make_query_3(std::move(students), std::move(enrollment), options);
        default:
            return queries::make_query_4(std::move(students), std::move(enrollment), std::move(courses), options);
    }
}

void run_query(const QueryArguments& arguments) {
    rqe::ExecutionContext context{rqe::project::make_execution_options(arguments.memory_bytes)};
    rqe::queries::QueryOptions options;
    options.placement = arguments.placement;
    options.witness_filter_bits = witness_filter_bits(arguments.memory_bytes);
    const auto plan = build_query(arguments, options);
    const auto expected = expected_fixture_lines(arguments.query);

    // The report prints only after verification succeeds, so a failed run writes nothing to standard output.
    std::ostringstream report;
    report << "mode=" << arguments.mode << '\n';
    if (arguments.query >= 5) {
        report << "placement="
               << (arguments.placement == rqe::queries::Placement::InSort ? "in-sort" : "in-stream") << '\n';
    }
    std::uint64_t rows = 0;
    for_each_row(*plan, context, [&](const rqe::Row& row) {
        if (!arguments.rows) {
            const auto line = format_row(row);
            if (rows >= expected.size() || expected[rows] != line) {
                throw std::runtime_error("Query output differs from the fixture's expected rows");
            }
            report << line << '\n';
        }
        rows++;
    });
    if (!arguments.rows && rows != expected.size()) {
        throw std::runtime_error("Query output has the wrong number of rows");
    }
    const auto& stats = context.stats();
    std::uint64_t spilled_runs = 0;
    for (const auto& metrics : stats.sort_metrics) {
        spilled_runs += metrics.initial_run_count;
    }
    report << "rows_scanned=" << stats.rows_scanned << '\n'
           << "rows_output=" << rows << '\n'
           << "row_comparisons=" << stats.row_comparisons << '\n'
           << "key_column_comparisons=" << stats.key_column_comparisons << '\n'
           << "offset_decided_comparisons=" << stats.offset_decided_comparisons << '\n'
           << "sort_passes=" << stats.sort_metrics.size() << '\n'
           << "all_sorts_initial_runs=" << spilled_runs << '\n';
    // The detailed measurements below describe the query's last sort.
    print_sort_metrics(report, stats);
    report << "peak_accounted_bytes=" << context.memory().peak_bytes() << '\n'
           << "bytes_read=" << stats.bytes_read << '\n'
           << "bytes_written=" << stats.bytes_written << '\n'
           << "PASS: " << arguments.mode << '\n';
    emit(std::cout, report.str(), use_color(1));
}

struct JoinBenchArguments {
    std::uint64_t rows = 0;
    std::size_t memory_bytes = MEMORY_SIZE;
    std::uint64_t keys = 0;
    rqe::MergeJoinMode mode = rqe::MergeJoinMode::Inner;
};

// ROWS and MEMORY_BYTES come first, then optionally KEYS and a join MODE in either order.
JoinBenchArguments parse_join_bench_arguments(int argc, char* argv[]) {
    const std::vector<std::string_view> rest(argv + 2, argv + argc);
    if (rest.size() < 2 || rest.size() > 4) {
        throw std::invalid_argument("join-bench needs ROWS and MEMORY_BYTES, then optionally KEYS and MODE");
    }
    JoinBenchArguments arguments;
    arguments.rows = parse_rows(rest[0]);
    arguments.memory_bytes = parse_memory(rest[1], "MEMORY_BYTES");
    arguments.keys = arguments.rows;
    for (std::size_t i = 2; i < rest.size(); i++) {
        if (const auto keys = parse_number(rest[i])) {
            if (*keys == 0) {
                throw std::invalid_argument("KEYS must be at least 1");
            }
            arguments.keys = *keys;
        } else {
            arguments.mode = parse_mode(rest[i]);
            if (arguments.mode == rqe::MergeJoinMode::Intersect || arguments.mode == rqe::MergeJoinMode::Union ||
                arguments.mode == rqe::MergeJoinMode::Except) {
                throw std::invalid_argument("join-bench times joins, not set operations");
            }
        }
    }
    return arguments;
}

// Row i of one side: a key drawn from the side's own sequence and a 40-character payload naming the row.
std::unique_ptr<rqe::Plan> join_bench_input(const JoinBenchArguments& arguments, std::uint64_t side) {
    rqe::Schema schema{{{"key", rqe::DataType::Int64}, {side == 0 ? "left_payload" : "right_payload", rqe::DataType::String}}};
    const std::uint64_t keys = arguments.keys;
    return std::make_unique<rqe::queries::GeneratedRelationPlan>(std::move(schema), arguments.rows,
        [keys, side](std::uint64_t i, rqe::MemoryBudget& memory) {
            const auto key = static_cast<std::int64_t>(rqe::mix64(2 * i + side) % keys);
            std::string payload = (side == 0 ? "left-" : "right-") + std::to_string(i);
            payload.resize(40, '.');
            rqe::RowStorage values{rqe::BudgetAllocator<rqe::Value>{memory}};
            values.emplace_back(key);
            values.emplace_back(std::string_view{payload}, memory);
            return rqe::Row::from_storage(std::move(values));
        });
}

struct JoinOutcome {
    std::uint64_t rows = 0;
    std::uint64_t checksum = 0;
    std::uint64_t comparisons = 0;
    std::uint64_t bytes_read = 0;
    std::uint64_t bytes_written = 0;
    std::size_t peak_bytes = 0;
    std::size_t sorts = 0;
    std::optional<rqe::HashJoinMetrics> hash;
};

// A sum of per-row hashes, so two joins that emit the same rows in different orders agree.
std::uint64_t row_checksum(const rqe::Row& row) {
    std::uint64_t hash = 0;
    for (std::size_t i = 0; i < row.column_count(); i++) {
        const auto& storage = row.value(i).storage();
        std::uint64_t part = row.value(i).is_null() ? 0x5bd1e995ULL : 0;
        if (const auto* integer = std::get_if<std::int64_t>(&storage)) {
            part = static_cast<std::uint64_t>(*integer);
        } else if (const auto* text = std::get_if<rqe::ValueString>(&storage)) {
            for (const char character : *text) {
                part = part * 131 + static_cast<unsigned char>(character);
            }
        }
        hash = rqe::mix64(hash ^ rqe::mix64(part + i));
    }
    return hash;
}

// Runs the join once, as a hash join of the generated tables or as a merge join of both sorted, and sums its rows' checksums.
JoinOutcome join_once(const JoinBenchArguments& arguments, bool hash, bool witnessed) {
    rqe::ExecutionContext context{rqe::project::make_execution_options(arguments.memory_bytes)};
    rqe::queries::QueryOptions options;
    options.witnessed = witnessed;
    options.witness_filter_bits = witness_filter_bits(arguments.memory_bytes);
    const rqe::SortKey key{rqe::KeyColumn{0}};
    auto left = join_bench_input(arguments, 0);
    auto right = join_bench_input(arguments, 1);
    const auto plan = hash ? rqe::queries::witnessed_hash_join(std::move(left), std::move(right), key, key,
                                                               arguments.mode, options)
                           : rqe::queries::witnessed_join(rqe::queries::witnessed_sort(std::move(left), options, key),
                                                          rqe::queries::witnessed_sort(std::move(right), options, key),
                                                          key, key, arguments.mode, options);
    JoinOutcome outcome;
    for_each_row(*plan, context, [&](const rqe::Row& row) {
        outcome.rows++;
        outcome.checksum += row_checksum(row);
    });
    const auto& stats = context.stats();
    outcome.comparisons = stats.row_comparisons;
    outcome.bytes_read = stats.bytes_read;
    outcome.bytes_written = stats.bytes_written;
    outcome.peak_bytes = context.memory().peak_bytes();
    outcome.sorts = stats.sort_metrics.size();
    if (!stats.hash_join_metrics.empty()) {
        outcome.hash = stats.hash_join_metrics.back();
    }
    return outcome;
}

// A witnessed run of each join checks that both give the same rows, then each is timed five times, alternating, without witnesses.
// Medians vary between machines and builds, so they are reported but never asserted.
void run_join_bench(const JoinBenchArguments& arguments) {
    const auto hash = join_once(arguments, true, true);
    const auto merge = join_once(arguments, false, true);
    if (hash.rows != merge.rows || hash.checksum != merge.checksum) {
        throw std::runtime_error("The hash join and the merge join gave different rows");
    }
    std::vector<double> hash_ms;
    std::vector<double> merge_ms;
    for (int round = 0; round < 5; round++) {
        for (const bool use_hash : {true, false}) {
            const auto start = std::chrono::steady_clock::now();
            (void)join_once(arguments, use_hash, false);
            (use_hash ? hash_ms : merge_ms)
                .push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        }
    }
    std::sort(hash_ms.begin(), hash_ms.end());
    std::sort(merge_ms.begin(), merge_ms.end());
    const auto unwitnessed_hash = join_once(arguments, true, false);
    const auto unwitnessed_merge = join_once(arguments, false, false);
    rqe::ExecutionStats stats;
    stats.hash_join_metrics.push_back(*unwitnessed_hash.hash);
    std::ostringstream report;
    report << std::fixed << std::setprecision(1) << "mode=join-bench\n"
           << "rows_per_side=" << arguments.rows << '\n'
           << "distinct_keys=" << arguments.keys << '\n'
           << "memory_bytes=" << arguments.memory_bytes << '\n'
           << "rows_output=" << hash.rows << '\n';
    print_hash_join_metrics(report, stats);
    report << "hash_bytes_written=" << unwitnessed_hash.bytes_written << '\n'
           << "hash_bytes_read=" << unwitnessed_hash.bytes_read << '\n'
           << "hash_row_comparisons=" << unwitnessed_hash.comparisons << '\n'
           << "hash_peak_accounted_bytes=" << unwitnessed_hash.peak_bytes << '\n'
           << "merge_sorts=" << unwitnessed_merge.sorts << '\n'
           << "merge_bytes_written=" << unwitnessed_merge.bytes_written << '\n'
           << "merge_bytes_read=" << unwitnessed_merge.bytes_read << '\n'
           << "merge_row_comparisons=" << unwitnessed_merge.comparisons << '\n'
           << "merge_peak_accounted_bytes=" << unwitnessed_merge.peak_bytes << '\n'
           << "median_ms_hash=" << hash_ms[2] << '\n'
           << "median_ms_sort_merge=" << merge_ms[2] << '\n'
           << "faster_percent=" << 100 * (merge_ms[2] - hash_ms[2]) / merge_ms[2] << '\n'
           << "PASS: join-bench\n";
    emit(std::cout, report.str(), use_color(1));
}

int argument_error(const std::string& reason) {
    std::cerr << paint("Invalid arguments: ", "\x1b[1;31m", use_color(2)) << reason
              << "\nRun Test.exe --help for usage.\n";
    return 2;
}

}

int main(int argc, char* argv[]) {
#if !defined(_WIN32)
    // A reader that closes the pipe, as head does, then fails a write instead of ending the process, so its run files are removed.
    std::signal(SIGPIPE, SIG_IGN);
    // An interrupt ends output that waits on the reader of a pipe or terminal, so a reader that stops cannot hold the process.
    const rqe::StandardOutput standard_output;
#endif
    const std::string_view mode = argc >= 2 ? argv[1] : "sort";
    // Ctrl-C, SIGTERM and SIGHUP stop a command at its next check, so it unwinds and removes its files, and then the process ends by the signal.
    // The SQL shell defers them itself, only while its statements run, since nothing needs removing while it waits for input.
    if (mode == "run") {
        const rqe::InterruptScope interruptible;
        return rqe::end_if_interrupted(run_command(argc, argv));
    }
    if (mode == "sql") {
        return rqe::end_if_interrupted(sql_command(argc, argv));
    }
    const bool query = is_query_mode(mode);
    const bool sweep = mode == "sort-sweep";
    const bool bench = mode == "sort-bench";
    const bool read_bench = mode == "read-ahead-bench";
    const bool join_bench = mode == "join-bench";
    // sort without arguments stays the twenty-row demo.
    const bool generated_sort = sweep || bench || read_bench || (mode == "sort" && argc > 2);
    std::optional<QueryArguments> query_arguments;
    std::optional<SortArguments> sort_arguments;
    std::optional<JoinBenchArguments> join_arguments;
    std::optional<TierSortArguments> tier_arguments;
    try {
        if (mode == "sort-tiers") {
            tier_arguments = parse_sort_tiers_arguments(argc, argv);
        } else if (join_bench) {
            join_arguments = parse_join_bench_arguments(argc, argv);
        } else if (query) {
            query_arguments = parse_query_arguments(mode, argc, argv);
        } else if (generated_sort) {
            sort_arguments = parse_sort_arguments(mode, argc, argv);
        } else if (mode == "file-demo" || mode == "file-sort") {
            if (argc != (mode == "file-demo" ? 3 : 4)) {
                throw std::invalid_argument(mode == "file-demo" ? "file-demo takes one OUTPUT path"
                                                                : "file-sort takes an INPUT and an OUTPUT path");
            }
        } else if (mode == "scan" || mode == "sort" || mode == "witness" || mode == "--help") {
            if (argc > 2) {
                throw std::invalid_argument(std::string{mode} + " takes no arguments");
            }
        } else {
            throw std::invalid_argument("unknown command '" + std::string{mode} +
                                        "' (commands: scan, sort, sort-sweep, sort-bench, read-ahead-bench, sort-tiers, join-bench, witness, run, "
                                        "file-demo, file-sort, query-1 to query-6)");
        }
    } catch (const std::invalid_argument& error) {
        return argument_error(error.what());
    }
    const rqe::InterruptScope interruptible;
    int status = 0;
    try {
        if (mode == "--help") {
            print_usage(std::cout);
        } else if (query) {
            run_query(*query_arguments);
        } else if (sweep) {
            run_sort_sweep(*sort_arguments);
        } else if (bench) {
            run_sort_bench(*sort_arguments);
        } else if (read_bench) {
            run_read_ahead_bench(*sort_arguments);
        } else if (join_bench) {
            run_join_bench(*join_arguments);
        } else if (tier_arguments) {
            run_sort_tiers(*tier_arguments);
        } else if (generated_sort) {
            run_sort(*sort_arguments);
        } else if (mode == "file-demo") {
            run_file_demo(argv[2]);
        } else if (mode == "file-sort") {
            rqe::ExecutionContext context{rqe::project::make_execution_options()};
            const auto info = file_sort(argv[2], argv[3], context);
            print_file_summary(mode, argv[3], info, context);
        } else {
            run_demo(mode);
        }
        require_stdout();
    } catch (const std::exception& error) {
        std::cerr << paint("ERROR: ", "\x1b[1;31m", use_color(2)) << error.what() << '\n';
        status = 1;
    }
    return rqe::end_if_interrupted(status);
}
