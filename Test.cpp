#include "MemHierarchy.h"
#include "query_plans.hpp"
#include "rqe/data/column.hpp"
#include "rqe/data/data_type.hpp"
#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/data/value.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/plan.hpp"
#include "rqe/operator/file_scan.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/operator/witness.hpp"
#include "rqe/project/execution_options.hpp"
#include "rqe/sort/merge_sort.hpp"
#include "rqe/sort/row_comparator.hpp"
#include "rqe/sort/sort_key.hpp"
#include "rqe/sort/sort_metrics.hpp"
#include "rqe/storage/result_writer.hpp"
#include "rqe/storage/run_file.hpp"
#include "rqe/storage/temp_run_file.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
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

namespace {

void print_usage(std::ostream& output) {
    output << "Usage: Test.exe [scan|sort|witness|--help]\n"
           << "       Test.exe file-demo OUTPUT\n"
           << "       Test.exe file-sort INPUT OUTPUT\n"
           << "       Test.exe query-5 [in-stream|in-sort] [ROWS MEMORY_BYTES]\n"
           << "       Test.exe query-6 [in-sort|in-stream] [ROWS MEMORY_BYTES]\n"
           << "File commands use (key INT64, label STRING); OUTPUT must not exist.\n"
           << "Default: sort. Demos use four fixed rows and verify their output.\n"
           << "sort calls the standalone helper; witness uses the Sort iterator.\n"
           << "These are small in-memory demos, not budget or external-sort tests.\n"
           << "Queries read T(A INT64, B STRING) with witnesses on every operator.\n"
           << "Without ROWS they run a 13-row fixture and verify the printed groups;\n"
           << "with ROWS they generate that many rows under MEMORY_BYTES (at most\n"
           << "MEMORY_SIZE), so small budgets show spilled runs and merges.\n";
}

std::vector<rqe::Row> demo_rows() {
    return {
        rqe::Row{{rqe::Value{3}, rqe::Value{"three"}}},
        rqe::Row{{rqe::Value{1}, rqe::Value{"one"}}},
        rqe::Row{{rqe::Value{2}, rqe::Value{"two-first"}}},
        rqe::Row{{rqe::Value{2}, rqe::Value{"two-second"}}},
    };
}

// Collector for small demo fixtures.
std::vector<rqe::Row> collect_rows(
    const rqe::Plan& plan, rqe::ExecutionContext& context
) {
    auto iterator = plan.make_iterator(context);
    std::vector<rqe::Row> rows;
    try {
        iterator->open();
        rqe::Row output;
        while (iterator->next(output)) {
            rows.push_back(std::move(output));
        }
    } catch (...) {
        try {
            iterator->close();
        } catch (...) {}
        throw;
    }
    iterator->close();
    return rows;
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
    auto scan = std::make_unique<rqe::FileScanPlan>(demo_schema(), input, SSD_PAGE_SIZE);
    auto input_witness = std::make_unique<rqe::WitnessPlan>(
        std::move(scan), state, rqe::WitnessRole::Input);
    auto sort = std::make_unique<rqe::SortPlan>(std::move(input_witness), key);
    const rqe::WitnessPlan output_witness{
        std::move(sort), state, rqe::WitnessRole::Output, key, true};
    return rqe::write_result(output_witness, output, context, SSD_PAGE_SIZE);
}

// Reports the rubric's sort measurements for the most recent Sort pass.
// List values are comma-separated, and a list is empty when its phase did not occur.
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
              << "initial_runs=" << metrics.initial_runs.size() << '\n';
    std::uint64_t summed_rows = 0;
    std::uint64_t summed_bytes = 0;
    output << "initial_run_rows=";
    for (std::size_t i = 0; i < metrics.initial_runs.size(); i++) {
        output << (i == 0 ? "" : ",") << metrics.initial_runs[i].rows;
        summed_rows += metrics.initial_runs[i].rows;
    }
    output << "\ninitial_run_bytes=";
    for (std::size_t i = 0; i < metrics.initial_runs.size(); i++) {
        output << (i == 0 ? "" : ",") << metrics.initial_runs[i].bytes;
        summed_bytes += metrics.initial_runs[i].bytes;
    }
    output << "\nsummed_run_rows=" << summed_rows << '\n'
              << "summed_run_bytes=" << summed_bytes << '\n'
              << "intermediate_merges=" << metrics.intermediate_merges.size() << '\n';
    output << "intermediate_fan_ins=";
    for (std::size_t i = 0; i < metrics.intermediate_merges.size(); i++) {
        output << (i == 0 ? "" : ",") << metrics.intermediate_merges[i].fan_in;
    }
    output << "\nintermediate_run_rows=";
    for (std::size_t i = 0; i < metrics.intermediate_merges.size(); i++) {
        output << (i == 0 ? "" : ",") << metrics.intermediate_merges[i].produced.rows;
    }
    output << "\nfinal_fan_in=" << metrics.final_fan_in << '\n'
              << "merge_buffer_bytes=" << metrics.merge_buffer_bytes << '\n';
}

void print_file_summary(std::string_view mode, const std::filesystem::path& output,
                        const rqe::RunFileInfo& info, const rqe::ExecutionContext& context) {
    const auto& stats = context.stats();
    std::cout << "mode=" << mode << '\n'
              << "output=" << output.string() << '\n'
              << "rows_scanned=" << stats.rows_scanned << '\n'
              << "rows_output=" << info.row_count << '\n'
              << "row_comparisons=" << stats.row_comparisons << '\n'
              << "key_column_comparisons=" << stats.key_column_comparisons << '\n';
    print_sort_metrics(std::cout, stats);
    std::cout << "peak_accounted_bytes=" << context.memory().peak_bytes() << '\n'
              << "bytes_read=" << stats.bytes_read << '\n'
              << "bytes_written=" << stats.bytes_written << '\n'
              << "PASS: " << mode << '\n';
}

void run_file_demo(const std::filesystem::path& output) {
    const auto rows = demo_rows();
    const auto schema = demo_schema();
    rqe::ExecutionContext setup{rqe::project::make_execution_options()};
    auto input = rqe::TempRunFile::create(setup.options().temporary_directory);
    {
        rqe::RunWriter writer{input, schema, setup, SSD_PAGE_SIZE};
        for (const auto& row : rows) {
            writer.append(row);
        }
        (void)writer.finish();
    }
    rqe::ExecutionContext context{rqe::project::make_execution_options()};
    const auto info = file_sort(input.path(), output, context);
    // Keep verification I/O separate from query counters.
    rqe::ExecutionContext verification{rqe::project::make_execution_options()};
    rqe::RunReader reader{output, schema, verification, SSD_PAGE_SIZE};
    rqe::Row row;
    for (std::size_t index : std::array<std::size_t, 4>{1, 2, 3, 0}) {
        if (!reader.next(row)) {
            throw std::runtime_error("File demo result ended early");
        }
        verify_row(row, rows[index]);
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
        // Independent expected order includes payloads to check tied-row stability.
        verify_rows(rows, {input[1], input[2], input[3], input[0]});
    } else if (mode == "witness") {
        verify_rows(rows, {input[1], input[2], input[3], input[0]});
    } else {
        verify_rows(rows, input);
    }

    const auto& stats = context.stats();
    if (stats.rows_scanned != input.size()) {
        throw std::runtime_error("Demo scan count is incorrect");
    }
    std::cout << "mode=" << mode << '\n';
    for (const auto& row : rows) {
        std::cout << std::get<std::int64_t>(row.value(0).storage()) << '\t'
                  << std::get<rqe::ValueString>(row.value(1).storage()) << '\n';
    }
    std::cout << "rows_scanned=" << stats.rows_scanned << '\n'
              << "rows_output=" << rows.size() << '\n'
              << "row_comparisons=" << stats.row_comparisons << '\n'
              << "key_column_comparisons=" << stats.key_column_comparisons << '\n'
              << "PASS: " << mode << '\n';
}

struct QueryArguments {
    std::string_view mode;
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

// Query 5 defaults to InStream grouping and query 6 to its two-operator in-sort distinct plan.
std::optional<QueryArguments> parse_query_arguments(std::string_view mode, int argc, char* argv[]) {
    if (argc != 2 && argc != 3 && argc != 5) {
        return std::nullopt;
    }
    QueryArguments arguments{mode, mode == "query-5" ? rqe::queries::Placement::InStream
                                                     : rqe::queries::Placement::InSort, std::nullopt};
    if (argc >= 3) {
        const std::string_view placement = argv[2];
        if (placement == "in-stream") {
            arguments.placement = rqe::queries::Placement::InStream;
        } else if (placement == "in-sort") {
            arguments.placement = rqe::queries::Placement::InSort;
        } else {
            return std::nullopt;
        }
    }
    if (argc == 5) {
        arguments.rows = parse_number(argv[3]);
        const auto memory = parse_number(argv[4]);
        if (!arguments.rows || !memory || *memory == 0 || *memory > MEMORY_SIZE) {
            return std::nullopt;
        }
        arguments.memory_bytes = static_cast<std::size_t>(*memory);
    }
    return arguments;
}

// The fixture's documented groups in output order, with an empty name standing for NULL B.
std::vector<std::pair<std::string_view, std::int64_t>> expected_fixture_groups(std::string_view mode) {
    if (mode == "query-5") {
        return {{"w", 3}, {"x", 3}, {"y", 0}, {"z", 1}, {"", 2}};
    }
    return {{"w", 1}, {"x", 2}, {"y", 0}, {"z", 1}, {"", 1}};
}

void run_query(const QueryArguments& arguments) {
    rqe::ExecutionContext context{rqe::project::make_execution_options(arguments.memory_bytes)};
    rqe::queries::QueryOptions options;
    options.placement = arguments.placement;
    // Each witness pair charges four filters of filter_bits / 8 bytes, so small budgets get smaller filters.
    options.witness_filter_bits = std::clamp<std::size_t>(std::bit_floor(arguments.memory_bytes / 8), 64,
                                                          std::size_t{1} << 15);
    auto relation = arguments.rows ?
        rqe::queries::generated_grouping_relation(*arguments.rows, *arguments.rows / 10 + 1) :
        std::make_unique<rqe::ScanPlan>(rqe::queries::grouping_relation_schema(),
                                        rqe::queries::grouping_relation_fixture());
    const auto plan = arguments.mode == "query-5" ? rqe::queries::make_query_5(std::move(relation), options)
                                                  : rqe::queries::make_query_6(std::move(relation), options);
    const auto expected = expected_fixture_groups(arguments.mode);

    // The report prints only after verification succeeds, so a failed run writes nothing to standard output.
    std::ostringstream report;
    report << "mode=" << arguments.mode << '\n'
           << "placement=" << (arguments.placement == rqe::queries::Placement::InSort ? "in-sort" : "in-stream")
           << '\n';
    auto iterator = plan->make_iterator(context);
    std::uint64_t groups = 0;
    try {
        iterator->open();
        rqe::Row row;
        while (iterator->next(row)) {
            const auto& b = row.value(0);
            const std::string_view name = b.is_null() ? std::string_view{} :
                std::string_view{std::get<rqe::ValueString>(b.storage()).data(),
                                 std::get<rqe::ValueString>(b.storage()).size()};
            const auto count = std::get<std::int64_t>(row.value(1).storage());
            if (!arguments.rows) {
                if (groups >= expected.size() || expected[groups].first != name || expected[groups].second != count) {
                    throw std::runtime_error("Query output differs from the fixture's expected groups");
                }
                report << (b.is_null() ? std::string_view{"NULL"} : name) << '\t' << count << '\n';
            }
            groups++;
        }
    } catch (...) {
        try {
            iterator->close();
        } catch (...) {}
        throw;
    }
    iterator->close();
    if (!arguments.rows && groups != expected.size()) {
        throw std::runtime_error("Query output has the wrong number of groups");
    }
    const auto& stats = context.stats();
    report << "rows_scanned=" << stats.rows_scanned << '\n'
           << "rows_output=" << groups << '\n'
           << "row_comparisons=" << stats.row_comparisons << '\n'
           << "key_column_comparisons=" << stats.key_column_comparisons << '\n';
    print_sort_metrics(report, stats);
    report << "peak_accounted_bytes=" << context.memory().peak_bytes() << '\n'
           << "bytes_read=" << stats.bytes_read << '\n'
           << "bytes_written=" << stats.bytes_written << '\n'
           << "PASS: " << arguments.mode << '\n';
    std::cout << report.str();
}

}

int main(int argc, char* argv[]) {
    const std::string_view mode = argc >= 2 ? argv[1] : "sort";
    const bool query = mode == "query-5" || mode == "query-6";
    const auto query_arguments = query ? parse_query_arguments(mode, argc, argv) : std::nullopt;
    const bool valid_arguments = mode == "file-demo" ? argc == 3 :
                                 mode == "file-sort" ? argc == 4 :
                                 query ? query_arguments.has_value() : argc <= 2;
    if (!valid_arguments) {
        std::cerr << (query ? "Invalid query arguments\n" : "Incorrect number of arguments\n");
        print_usage(std::cerr);
        return 2;
    }
    if (mode == "--help") {
        print_usage(std::cout);
        return 0;
    }
    if (mode != "scan" && mode != "sort" && mode != "witness" &&
        mode != "file-demo" && mode != "file-sort" && !query) {
        std::cerr << "Unknown command: " << mode << '\n';
        print_usage(std::cerr);
        return 2;
    }
    try {
        if (query) {
            run_query(*query_arguments);
        } else if (mode == "file-demo") {
            run_file_demo(argv[2]);
        } else if (mode == "file-sort") {
            rqe::ExecutionContext context{rqe::project::make_execution_options()};
            const auto info = file_sort(argv[2], argv[3], context);
            print_file_summary(mode, argv[3], info, context);
        } else {
            run_demo(mode);
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "ERROR: " << error.what() << '\n';
        return 1;
    }
}
