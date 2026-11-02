#include "rqe/data/column.hpp"
#include "rqe/data/data_type.hpp"
#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/data/value.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/plan.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/operator/witness.hpp"
#include "rqe/project/execution_options.hpp"
#include "rqe/sort/merge_sort.hpp"
#include "rqe/sort/row_comparator.hpp"
#include "rqe/sort/sort_key.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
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

// Bounded demo collector only. Large inputs will use a streaming result sink.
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
        } catch (...) { }
        throw;
    }
    iterator->close();
    return rows;
}

void verify_rows(const std::vector<rqe::Row>& actual,
                 const std::vector<rqe::Row>& expected) {
    if (actual.size() != expected.size()) {
        throw std::runtime_error("Demo returned an incorrect row count");
    }
    for (std::size_t i = 0; i < actual.size(); i++) {
        if (actual[i].column_count() != expected[i].column_count()) {
            throw std::runtime_error("Demo returned an incorrect row width");
        }
        for (std::size_t j = 0; j < actual[i].column_count(); j++) {
            if (actual[i].value(j).type() != expected[i].value(j).type() ||
                actual[i].value(j).storage() != expected[i].value(j).storage()) {
                throw std::runtime_error("Demo output differs from the expected rows");
            }
        }
    }
}

void run_demo(std::string_view mode) {
    const rqe::Schema schema{std::vector<rqe::Column>{
        {"key", rqe::DataType::Int64}, {"label", rqe::DataType::String},
    }};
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
    if (argc > 2) {
        std::cerr << "Expected at most one command\n";
        print_usage(std::cerr);
        return 2;
    }
    const std::string_view mode = argc == 2 ? argv[1] : "sort";
    if (mode == "--help") {
        print_usage(std::cout);
        return 0;
    }
    if (mode != "scan" && mode != "sort" && mode != "witness") {
        std::cerr << "Unknown command: " << mode << '\n';
        print_usage(std::cerr);
        return 2;
    }
    try {
        run_demo(mode);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "ERROR: " << error.what() << '\n';
        return 1;
    }
}
