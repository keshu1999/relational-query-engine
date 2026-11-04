#include "MemHierarchy.h"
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

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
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
           << "File commands use (key INT64, label STRING); OUTPUT must not exist.\n"
           << "Default: sort. Demos use four fixed rows and verify their output.\n"
           << "sort calls the standalone helper; witness uses the Sort iterator.\n"
           << "These are small in-memory demos, not budget or external-sort tests.\n";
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
void print_sort_metrics(const rqe::ExecutionStats& stats) {
    if (stats.sort_metrics.empty()) {
        return;
    }
    const auto& metrics = stats.sort_metrics.back();
    std::cout << "sort_input_rows=" << metrics.input_rows << '\n'
              << "sort_output_rows=" << metrics.output_rows << '\n'
              << "log2_input_factorial=" << rqe::log2_factorial(metrics.input_rows) << '\n'
              << "in_memory_rows=" << metrics.in_memory_rows << '\n'
              << "initial_runs=" << metrics.initial_runs.size() << '\n';
    std::uint64_t summed_rows = 0;
    std::uint64_t summed_bytes = 0;
    std::cout << "initial_run_rows=";
    for (std::size_t i = 0; i < metrics.initial_runs.size(); i++) {
        std::cout << (i == 0 ? "" : ",") << metrics.initial_runs[i].rows;
        summed_rows += metrics.initial_runs[i].rows;
    }
    std::cout << "\ninitial_run_bytes=";
    for (std::size_t i = 0; i < metrics.initial_runs.size(); i++) {
        std::cout << (i == 0 ? "" : ",") << metrics.initial_runs[i].bytes;
        summed_bytes += metrics.initial_runs[i].bytes;
    }
    std::cout << "\nsummed_run_rows=" << summed_rows << '\n'
              << "summed_run_bytes=" << summed_bytes << '\n'
              << "intermediate_merges=" << metrics.intermediate_merges.size() << '\n';
    std::cout << "intermediate_fan_ins=";
    for (std::size_t i = 0; i < metrics.intermediate_merges.size(); i++) {
        std::cout << (i == 0 ? "" : ",") << metrics.intermediate_merges[i].fan_in;
    }
    std::cout << "\nintermediate_run_rows=";
    for (std::size_t i = 0; i < metrics.intermediate_merges.size(); i++) {
        std::cout << (i == 0 ? "" : ",") << metrics.intermediate_merges[i].produced.rows;
    }
    std::cout << "\nfinal_fan_in=" << metrics.final_fan_in << '\n'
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
    print_sort_metrics(stats);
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

}

int main(int argc, char* argv[]) {
    const std::string_view mode = argc >= 2 ? argv[1] : "sort";
    const bool valid_arguments = mode == "file-demo" ? argc == 3 :
                                 mode == "file-sort" ? argc == 4 : argc <= 2;
    if (!valid_arguments) {
        std::cerr << "Incorrect number of arguments\n";
        print_usage(std::cerr);
        return 2;
    }
    if (mode == "--help") {
        print_usage(std::cout);
        return 0;
    }
    if (mode != "scan" && mode != "sort" && mode != "witness" &&
        mode != "file-demo" && mode != "file-sort") {
        std::cerr << "Unknown command: " << mode << '\n';
        print_usage(std::cerr);
        return 2;
    }
    try {
        if (mode == "file-demo") {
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
