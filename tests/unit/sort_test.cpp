#include "rqe/operator/sort.hpp"
#include "rqe/operator/merge_join.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/interrupt.hpp"
#include "common/file_helpers.hpp"
#include "common/generated_scan.hpp"
#include "common/interrupting_plan.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <csignal>
#include <cstdint>
#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/resource.h>
#endif
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {
using namespace rqe;
using rqe::test::check_row;
using rqe::test::require;
using rqe::test::require_throws;

Schema make_schema() {
    return Schema{{{"key", DataType::Int64}, {"id", DataType::Int64}}};
}

std::unique_ptr<Plan> scan(std::vector<Row> rows) {
    return std::make_unique<ScanPlan>(make_schema(), std::move(rows));
}

void test_order_stability_and_lifecycle() {
    const rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    SortPlan plan{scan({Row{{Value{2}, Value{0}}}, Row{{Value{1}, Value{1}}},
                        Row{{Value{2}, Value{2}}}, Row{{Value{1}, Value{3}}}}),
                  SortKey{KeyColumn{0}}};
    auto iterator = plan.make_iterator(context);
    Row output{{Value{99}, Value{99}}};
    require_throws<std::logic_error>([&] { (void)iterator->next(output); }, "next before open succeeded");
    iterator->close();
    iterator->open();
    require(context.stats().rows_scanned == 4 && context.stats().row_comparisons > 0,
            "open did not consume and sort input");
    require_throws<std::logic_error>([&] { iterator->open(); }, "double open succeeded");
    const std::int64_t ids[]{1, 3, 0, 2};
    for (auto id : ids) {
        require(iterator->next(output), "sort ended early");
        require(std::get<std::int64_t>(output.value(1).storage()) == id,
                "sort order or stability is incorrect");
    }
    const auto saved = output;
    require(!iterator->next(output) && !iterator->next(output), "sort emitted extra rows");
    check_row(output, saved);
    iterator->close();
    iterator->close();
    require_throws<std::logic_error>([&] { (void)iterator->next(output); }, "next after close succeeded");
    iterator->open();
    require(iterator->next(output), "reopened sort did not emit rows");
    require(std::get<std::int64_t>(output.value(1).storage()) == 1, "reopen did not restart sort");
    iterator->close();
    require(context.stats().rows_scanned == 8, "reopen reset scan statistics");
    require(context.stats().sort_metrics.size() == 2, "each open must register sort metrics");
    const auto& metrics = context.stats().sort_metrics.front();
    require(metrics.input_rows == 4 && metrics.output_rows == 4,
            "in-memory metrics row counts are incorrect");
    require(metrics.in_memory_rows == 4 && metrics.initial_runs.empty() &&
            metrics.final_fan_in == 0,
            "in-memory sort metrics are incorrect");
}

void test_empty_and_retained_output() {
    const rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    SortPlan empty{scan({}), SortKey{KeyColumn{0}}};
    auto iterator = empty.make_iterator(context);
    Row output{{Value{8}, Value{9}}};
    const auto sentinel = output;
    iterator->open();
    require(!iterator->next(output), "empty sort produced a row");
    check_row(output, sentinel);
    iterator->close();
    require(context.memory().used_bytes() == 0, "empty sort used retained memory");

    SortPlan plan{scan({Row{{Value{1}, Value{0}}}, Row{{Value{2}, Value{1}}}}), SortKey{KeyColumn{0}}};
    iterator = plan.make_iterator(context);
    iterator->open();
    require(iterator->next(output), "sort missed first row");
    iterator->close();
    require(context.memory().used_bytes() > 0, "close released caller-owned output");
    require(std::get<std::int64_t>(output.value(0).storage()) == 1, "close corrupted retained output");
    output = Row{};
    require(context.memory().used_bytes() == 0, "close or output destruction leaked memory");
}

void test_budget_failure_cleanup_and_retry() {
    const rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    SortPlan plan{scan({Row{{Value{2}, Value{0}}}, Row{{Value{1}, Value{1}}}}), SortKey{KeyColumn{0}}};
    auto iterator = plan.make_iterator(context);
    auto occupied = context.memory().reserve(context.memory().remaining_bytes());
    require_throws<std::bad_alloc>([&] { iterator->open(); }, "sort ignored exhausted budget");
    require(context.memory().used_bytes() == occupied.bytes(), "failed open leaked storage");
    Row output;
    require_throws<std::logic_error>([&] { (void)iterator->next(output); }, "failed open left iterator open");
    occupied.reset();
    iterator->open();
    require(iterator->next(output), "sort could not retry after budget release");
    require(std::get<std::int64_t>(output.value(0).storage()) == 1, "retry produced wrong row");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "retry leaked memory");
}

void test_plan_validation_and_lifetime() {
    require_throws<std::invalid_argument>([] { SortPlan plan{nullptr, {}}; }, "null child accepted");
    require_throws<std::invalid_argument>([] {
        SortPlan plan{scan({}), SortKey{KeyColumn{2}}};
    }, "invalid sort key accepted");
    const rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    auto iterator = [&] {
        SortPlan plan{scan({Row{{Value{2}, Value{0}}}, Row{{Value{1}, Value{1}}}}), SortKey{KeyColumn{0}}};
        require(plan.schema().column_count() == 2, "sort schema changed");
        return plan.make_iterator(context);
    }();
    iterator->open();
    Row output;
    require(iterator->next(output), "iterator lost child after plan destruction");
    require(std::get<std::int64_t>(output.value(0).storage()) == 1, "iterator lost key after plan destruction");
    iterator->close();
}

void test_failure_after_input_releases_buffers() {
    const std::vector<Row> input{
        Row{{Value{3}, Value{std::string(100, 'x')}}},
        Row{{Value{2}, Value{std::string(100, 'y')}}}
    };
    Schema schema{{{"key", DataType::Int64}, {"val", DataType::String}}};
    SortPlan plan{std::make_unique<ScanPlan>(schema, input), SortKey{KeyColumn{0}}};

    const rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{8192, directory.path(), 42, false}};
    auto iterator = plan.make_iterator(context);

    // Reserve most of the budget so the child can still clone the first row but the sort's admission check fails, which guarantees rows_scanned > 0.
    auto occupied = context.memory().reserve(7000);

    require_throws<std::bad_alloc>([&] { iterator->open(); }, "sort exceeded its budget");
    require(context.stats().rows_scanned > 0, "failure did not occur after consuming input");
    require(context.memory().used_bytes() == occupied.bytes(), "failure leaked buffered rows or scratch");

    occupied.reset();
    iterator->open();
    Row output;
    require(iterator->next(output), "retry after partial input failed");
    require(std::get<std::int64_t>(output.value(0).storage()) == 2, "retry output is incorrect");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "retry leaked buffered memory");
}

void test_external_sort_spills_merges_and_reopens() {
    Schema schema{{{"key", DataType::Int64}, {"val", DataType::String}}};
    // Large enough to need intermediate merges and a final merge of two or more runs for any temporary path up to 320 characters.
    constexpr std::int64_t count = 300;
    constexpr auto rows = static_cast<std::uint64_t>(count);
    constexpr std::size_t budget = 24576;
    std::vector<Row> input;
    std::vector<std::pair<std::int64_t, std::string>> expected;
    for (std::int64_t i = 0; i < count; i++) {
        const std::int64_t key = (i * 37) % 11;
        std::string payload(200, static_cast<char>('a' + i % 26));
        payload += std::to_string(i);
        expected.emplace_back(key, payload);
        input.push_back(Row{{Value{key}, Value{payload}}});
    }
    std::stable_sort(expected.begin(), expected.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });

    // The input is several times larger than the budget, forcing several spilled runs, intermediate merges past the final fan-in, and a streamed merge.
    SortPlan plan{std::make_unique<ScanPlan>(schema, std::move(input)), SortKey{KeyColumn{0}}};
    const rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{budget, directory.path(), 42, false}};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    require(context.stats().bytes_written > 0, "external sort did not spill runs");

    Row output;
    for (const auto& [key, payload] : expected) {
        require(iterator->next(output), "external sort ended early");
        require(std::get<std::int64_t>(output.value(0).storage()) == key,
                "external sort order is incorrect");
        const auto* stored = std::get_if<ValueString>(&output.value(1).storage());
        require(stored != nullptr &&
                std::string_view{stored->data(), stored->size()} == payload,
                "external sort lost stability or corrupted a payload");
    }
    require(!iterator->next(output) && !iterator->next(output), "external sort emitted extra rows");
    require(context.memory().peak_bytes() <= budget, "external sort exceeded its budget");

    require(context.stats().sort_metrics.size() == 1, "external sort did not register metrics");
    const auto& metrics = context.stats().sort_metrics.back();
    require(metrics.input_rows == rows && metrics.output_rows == rows,
            "metrics row counts are incorrect");
    require(metrics.in_memory_rows == 0 && metrics.initial_runs.size() >= 2,
            "external sort did not record its initial runs");
    std::uint64_t run_rows = 0;
    for (const auto& run : metrics.initial_runs) {
        require(run.rows > 0 && run.bytes > 0, "an initial run reported an empty size");
        run_rows += run.rows;
    }
    require(run_rows == rows, "initial run sizes do not sum to the input");
    require(metrics.final_fan_in >= 2 && metrics.merge_buffer_bytes > 0,
            "final merge metrics are missing");
    require(!metrics.intermediate_merges.empty(), "input did not need an intermediate merge");
    for (const auto& merge : metrics.intermediate_merges) {
        require(merge.fan_in >= 2 && merge.produced.rows <= rows && merge.produced.rows > 0,
                "intermediate merge metrics are invalid");
    }
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "external sort leaked memory");

    iterator->open();
    require(iterator->next(output), "reopened external sort did not emit rows");
    require(std::get<std::int64_t>(output.value(0).storage()) == expected.front().first,
            "reopened external sort did not restart");
    require(context.stats().sort_metrics.size() == 2, "reopen did not register fresh metrics");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "reopened external sort leaked memory");
}

// An interrupt stops a sort that spills, while it writes runs or while it merges them, and its run files go as it unwinds.
void test_interrupts_remove_spilled_runs() {
    const Schema schema{{{"key", DataType::Int64}, {"val", DataType::String}}};
    std::vector<Row> input;
    for (std::int64_t i = 0; i < 300; i++) {
        input.push_back(Row{{Value{(i * 37) % 11}, Value{std::string(200, 'a') + std::to_string(i)}}});
    }
    for (const bool read_ahead : {true, false}) {
        for (const bool merging : {false, true}) {
            const rqe::test::TemporaryDirectory directory;
            ExecutionOptions options{24576, directory.path(), 42, false};
            options.read_ahead = read_ahead;
            ExecutionContext context{options};
            // Halfway through the input the interrupt arrives while runs are written, and otherwise after the merge's first row.
            const std::size_t interrupt_at = merging ? input.size() + 1 : input.size() / 2;
            const SortPlan plan{std::make_unique<rqe::test::InterruptingPlan>(std::make_unique<ScanPlan>(schema, input), interrupt_at),
                                SortKey{KeyColumn{0}}};
            auto iterator = plan.make_iterator(context);
            Row output;
            require_throws<Interrupted>([&] {
                iterator->open();
                if (merging) {
                    require(context.stats().bytes_written > 0 && iterator->next(output), "the sort did not spill and merge");
                    request_interrupt(SIGINT);
                }
                while (iterator->next(output)) {
                }
            }, "a spilled sort ignored a pending interrupt");
            clear_interrupt();
            iterator->close();
            output = Row{};
            require(std::filesystem::is_empty(directory.path()), "an interrupted sort left run files behind");
            require(context.memory().used_bytes() == 0, "an interrupted sort leaked memory");
        }
    }
}

void test_external_sort_duplicate_and_constant_keys() {
    Schema schema{{{"key", DataType::Int64}, {"val", DataType::String}}};
    std::vector<Row> input;
    for (std::int64_t i = 0; i < 80; i++) {
        input.push_back(Row{{Value{std::int64_t{7}},
                             Value{std::string(220, 'k') + std::to_string(i)}}});
    }
    SortPlan plan{std::make_unique<ScanPlan>(schema, std::move(input)), SortKey{KeyColumn{0}}};
    const rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{16384, directory.path(), 42, false}};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    require(context.stats().bytes_written > 0, "constant-key input did not spill");
    Row output;
    for (std::int64_t i = 0; i < 80; i++) {
        require(iterator->next(output), "constant-key sort ended early");
        const auto* stored = std::get_if<ValueString>(&output.value(1).storage());
        const std::string payload = std::string(220, 'k') + std::to_string(i);
        require(stored != nullptr &&
                std::string_view{stored->data(), stored->size()} == payload,
                "constant keys lost their input order across runs");
    }
    require(!iterator->next(output), "constant-key sort emitted extra rows");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "constant-key sort leaked memory");
}

using ExpectedRows = std::vector<std::pair<std::int64_t, std::string>>;

// Rare large rows make the average row size understate the largest one.
// Each payload starts with its input index without changing its length, so output order also proves stability.
std::unique_ptr<Plan> skewed_scan(int count, std::size_t small, std::size_t large, int large_every,
                                  ExpectedRows& expected) {
    Schema schema{{{"key", DataType::Int64}, {"val", DataType::String}}};
    std::vector<Row> rows;
    for (int i = 0; i < count; i++) {
        std::string payload(i % large_every == large_every - 1 ? large : small, 'x');
        const auto digits = std::to_string(i);
        payload.replace(0, digits.size(), digits);
        const std::int64_t key = (i * 37) % 101;
        expected.emplace_back(key, payload);
        rows.push_back(Row{{Value{key}, Value{payload}}});
    }
    std::stable_sort(expected.begin(), expected.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    return std::make_unique<ScanPlan>(schema, std::move(rows));
}

void require_output(Iterator& iterator, const ExpectedRows& expected) {
    Row output;
    for (const auto& [key, payload] : expected) {
        require(iterator.next(output), "skewed sort ended early");
        require(std::get<std::int64_t>(output.value(0).storage()) == key, "skewed sort order is incorrect");
        const auto* stored = std::get_if<ValueString>(&output.value(1).storage());
        require(stored != nullptr && std::string_view{stored->data(), stored->size()} == payload,
                "skewed sort lost stability or corrupted a payload");
    }
    require(!iterator.next(output), "skewed sort emitted extra rows");
}

void test_external_sort_skewed_row_sizes() {
    // The first case stresses decoding a large row mid-merge, and the second encoding one during a spill.
    struct Scenario { std::size_t budget; int count; std::size_t small; std::size_t large; int large_every; };
    for (const auto& scenario : {Scenario{16384, 600, 40, 1750, 30}, Scenario{65536, 3000, 60, 9000, 50}}) {
        rqe::test::TemporaryDirectory directory;
        ExpectedRows expected;
        SortPlan plan{skewed_scan(scenario.count, scenario.small, scenario.large, scenario.large_every, expected),
                      SortKey{KeyColumn{0}}};
        ExecutionContext context{ExecutionOptions{scenario.budget, directory.path(), 42, false}};
        auto iterator = plan.make_iterator(context);
        iterator->open();
        require_output(*iterator, expected);
        require(context.memory().peak_bytes() <= scenario.budget, "skewed sort exceeded its budget");
        const auto& metrics = context.stats().sort_metrics.back();
        require(metrics.initial_runs.size() >= 2 && !metrics.intermediate_merges.empty(),
                "skewed input did not exercise spilling and intermediate merging");
        iterator->close();
        require(context.memory().used_bytes() == 0, "skewed sort leaked memory");
        require(std::filesystem::is_empty(directory.path()), "skewed sort left run files behind");
    }
}

// Sorts keys with indexed payloads under a budget, checks order and tie order against a stable sort, and returns the metrics.
SortMetrics sort_keys_externally(
    const std::vector<std::int64_t>& keys,
    const std::string& label,
    std::size_t budget,
    std::size_t payload_bytes = 200
) {
    Schema schema{{{"key", DataType::Int64}, {"val", DataType::String}}};
    std::vector<Row> rows;
    ExpectedRows expected;
    for (std::size_t i = 0; i < keys.size(); i++) {
        std::string payload(payload_bytes, 'p');
        const auto digits = std::to_string(i);
        payload.replace(0, digits.size(), digits);
        expected.emplace_back(keys[i], payload);
        rows.push_back(Row{{Value{keys[i]}, Value{payload}}});
    }
    std::stable_sort(expected.begin(), expected.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    rqe::test::TemporaryDirectory directory;
    SortPlan plan{std::make_unique<ScanPlan>(schema, std::move(rows)), SortKey{KeyColumn{0}}};
    ExecutionContext context{ExecutionOptions{budget, directory.path().string(), 42, false}};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row output;
    for (const auto& [key, payload] : expected) {
        require(iterator->next(output), (label + ": sort ended early").c_str());
        const auto* stored = std::get_if<ValueString>(&output.value(1).storage());
        require(std::get<std::int64_t>(output.value(0).storage()) == key && stored != nullptr &&
                std::string_view{stored->data(), stored->size()} == payload,
                (label + ": rows are out of order or ties lost their input order").c_str());
    }
    require(!iterator->next(output), (label + ": sort emitted extra rows").c_str());
    require(context.stats().bytes_written > 0, (label + ": input did not spill").c_str());
    const SortMetrics metrics = context.stats().sort_metrics.back();
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, (label + ": sort leaked memory").c_str());
    require(context.memory().peak_bytes() <= budget, (label + ": sort exceeded its budget").c_str());
    require(std::filesystem::is_empty(directory.path()), (label + ": sort left run files behind").c_str());
    return metrics;
}

// Sorts rows whose string key is width bytes, cycling through 23 leading letters or rising, and checks every key byte, row identity and cleanup.
SortMetrics sort_string_keys(std::size_t budget, std::size_t width, int count, bool rising) {
    const std::string label = "string keys of " + std::to_string(width) + " bytes under " + std::to_string(budget);
    Schema schema{{{"key", DataType::String}, {"id", DataType::Int64}}};
    std::vector<Row> rows;
    std::vector<std::pair<std::string, std::int64_t>> expected;
    for (int i = 0; i < count; i++) {
        std::string key(width, 'x');
        const auto digits = std::to_string(1000000 + i);
        rising ? key.replace(0, digits.size(), digits) : key.replace(0, 1, 1, static_cast<char>('a' + i % 23));
        expected.emplace_back(key, i);
        rows.push_back(Row{{Value{key}, Value{std::int64_t{i}}}});
    }
    std::stable_sort(expected.begin(), expected.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    rqe::test::TemporaryDirectory directory;
    SortPlan plan{std::make_unique<ScanPlan>(schema, std::move(rows)), SortKey{KeyColumn{0}}};
    ExecutionContext context{ExecutionOptions{budget, directory.path().string(), 42, false}};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row output;
    for (const auto& [key, id] : expected) {
        require(iterator->next(output), (label + ": sort ended early").c_str());
        const auto& stored = std::get<ValueString>(output.value(0).storage());
        require(std::string_view{stored.data(), stored.size()} == key && std::get<std::int64_t>(output.value(1).storage()) == id,
                (label + ": rows are out of order, changed or lost their input order").c_str());
    }
    require(!iterator->next(output), (label + ": sort emitted extra rows").c_str());
    const SortMetrics metrics = context.stats().sort_metrics.back();
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, (label + ": sort leaked memory").c_str());
    require(context.memory().peak_bytes() <= budget, (label + ": sort exceeded its budget").c_str());
    require(std::filesystem::is_empty(directory.path()), (label + ": sort left run files behind").c_str());
    return metrics;
}

// Wide keys and wide rows sort under the budgets that sufficed before chaining, which stops for them instead of crowding the batch.
// Presorted inputs show the switch: wide keys or rows that few fit in memory are not chained, while narrow ones still are.
void test_chaining_gives_way_to_wide_keys_and_rows() {
    const std::vector<std::pair<std::size_t, std::size_t>> cases = {
        {16384, 1500}, {16384, 1750}, {24576, 3000},
        {32768, 4000}, {49152, 6000}, {65536, 8000},
        {131072, 16000}
    };
    for (const auto& [budget, width] : cases) {
        sort_string_keys(budget, width, 500, false);
    }
    sort_string_keys(1048576, 8000, 3000, false);
    const auto wide_keys = sort_string_keys(65536, 8000, 500, true);
    require(wide_keys.initial_run_count > 1 && wide_keys.chained_runs == 0, "presorted wide keys were chained");
    // Keys of 3,000 bytes still leave sixteen rows room in 64 KiB, but four copies would take more than an eighth of it.
    const auto copy_bound_keys = sort_string_keys(65536, 3000, 500, true);
    require(copy_bound_keys.initial_run_count > 1 && copy_bound_keys.chained_runs == 0,
            "presorted keys too costly to copy were chained");
    const auto narrow_keys = sort_string_keys(65536, 40, 20000, true);
    require(narrow_keys.chained_runs > 0 && narrow_keys.final_fan_in == 1, "presorted narrow string keys were not chained");
    std::vector<std::int64_t> rising;
    for (std::int64_t i = 0; i < 300; i++) {
        rising.push_back(i);
    }
    const auto wide_rows = sort_keys_externally(rising, "rising keys with wide rows", 16384, 1500);
    require(wide_rows.initial_run_count > 1 && wide_rows.chained_runs == 0, "presorted rows too wide to chain were chained");
}

// Runs found in key order are read back to back as one merge input, rising or falling.
// Past the runs whose descriptors fit in an eighth of the budget, runs merge early, and a merge inside one chain keeps it whole.
// Falling keys with ties and turns in direction must keep the output exact at every size, wherever a run boundary splits a group of ties.
void test_presorted_runs_chain() {
    struct Scenario { std::int64_t rows; std::size_t budget; bool merges_early; };
    for (const auto& scenario : {Scenario{1500, 65536, false}, Scenario{3000, 16384, true}}) {
        for (const bool falling : {false, true}) {
            std::vector<std::int64_t> keys;
            for (std::int64_t i = 0; i < scenario.rows; i++) {
                keys.push_back(falling ? scenario.rows - i : i);
            }
            const std::string label = std::string{falling ? "falling " : "rising "} + std::to_string(scenario.rows);
            const auto metrics = sort_keys_externally(keys, label, scenario.budget);
            require(metrics.initial_run_count >= 8 && metrics.final_fan_in == 1,
                    (label + " runs were not read as one chain").c_str());
            require(scenario.merges_early ? metrics.intermediate_merge_count > 0 :
                                            metrics.intermediate_merge_count == 0 &&
                                            metrics.chained_runs + 1 == metrics.initial_run_count,
                    (label + " runs merged on the wrong side of the descriptor limit").c_str());
        }
    }
    // Just past the fit, rows still in memory outnumber those written, so the last spill cuts through them and can split a group of ties.
    for (std::int64_t count = 129; count <= 300; count++) {
        for (const std::int64_t group : {3, 7}) {
            std::vector<std::int64_t> keys;
            for (std::int64_t i = 0; i < count; i++) {
                keys.push_back((count - i) / group);
            }
            sort_keys_externally(keys, "falling in groups of " + std::to_string(group) + " at " + std::to_string(count) + " rows",
                                 65536);
        }
    }
    for (std::int64_t count = 200; count <= 900; count += 70) {
        std::vector<std::vector<std::int64_t>> inputs(3);
        for (std::int64_t i = 0; i < count; i++) {
            inputs[0].push_back((count - i) / 3);
            inputs[1].push_back(i < count / 2 ? count - 2 * i : 2 * i - count);
            inputs[2].push_back(i < count / 2 ? 2 * i : 2 * (count - i));
        }
        const std::string size = " at " + std::to_string(count) + " rows";
        sort_keys_externally(inputs[0], "falling in threes" + size, 16384);
        sort_keys_externally(inputs[1], "valley" + size, 16384);
        sort_keys_externally(inputs[2], "peak" + size, 16384);
    }
}

// A row's values as text, so outputs with and without coding compare whatever their schema.
std::string row_text(const Row& row) {
    std::string text;
    for (std::size_t i = 0; i < row.column_count(); i++) {
        const auto& value = row.value(i);
        if (value.is_null()) {
            text += "NULL|";
        } else if (const auto* number = std::get_if<std::int64_t>(&value.storage())) {
            text += std::to_string(*number) + '|';
        } else if (const auto* real = std::get_if<double>(&value.storage())) {
            text += std::to_string(*real) + '|';
        } else {
            const auto& stored = std::get<ValueString>(value.storage());
            text += std::string{stored.data(), stored.size()} + '|';
        }
    }
    return text;
}

struct CodingRun {
    std::vector<std::string> rows;
    ExecutionStats stats;
    std::size_t peak_bytes = 0;
};

// Runs one sort, optionally grouping, with or without offset-value coding, and checks its memory and cleanup.
// Run files charge memory by path length, so runs being compared share a directory and spill at the same rows.
CodingRun run_with_coding(const std::vector<Row>& input, const Schema& schema, const SortKey& key, std::size_t budget,
                          const std::optional<Grouping>& grouping, bool coding,
                          const rqe::test::TemporaryDirectory& directory,
                          std::size_t cache_bytes = config::default_cache_bytes, bool read_ahead = true,
                          std::size_t page_bytes = config::default_page_bytes) {
    auto scan = std::make_unique<ScanPlan>(schema, input);
    const SortPlan plan = grouping ? SortPlan{std::move(scan), key, *grouping} : SortPlan{std::move(scan), key};
    ExecutionOptions options{budget, directory.path().string(), 42, false};
    options.offset_value_coding = coding;
    options.cache_bytes = cache_bytes;
    options.read_ahead = read_ahead;
    options.page_bytes = page_bytes;
    ExecutionContext context{options};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    CodingRun run;
    Row row;
    while (iterator->next(row)) {
        run.rows.push_back(row_text(row));
    }
    iterator->close();
    row = Row{};
    require(context.memory().peak_bytes() <= budget && context.memory().used_bytes() == 0 &&
            std::filesystem::is_empty(directory.path()), "a coded sort broke its budget or cleanup");
    run.stats = context.stats();
    run.peak_bytes = context.memory().peak_bytes();
    return run;
}

// One of the coding test's input shapes.
// Shapes 0 to 3 mix ties and order, and 4 and 5 rise or fall strictly and then repeat the same keys shuffled.
// Shapes 6 and 7 rise or fall with each key seven times, and 8 rises with each key three times.
std::vector<Row> coding_input(int shape, std::int64_t rows) {
    const char* texts[] = {"x", "xy", "y"};
    // Under b descending with NULLs first, each a's four rows rise as NULL, y, xy, x.
    const char* rising[] = {nullptr, "y", "xy", "x"};
    std::vector<Row> input;
    const std::int64_t half = rows / 2;
    for (std::int64_t n = 0; n < rows; n++) {
        if (shape == 4 || shape == 5) {
            const std::int64_t p = n >= half ? ((n - half) * 7919) % half : shape == 4 ? n : half - 1 - n;
            const char* text = rising[p % 4];
            input.push_back(Row{{Value{p / 4}, text ? Value{text} : Value::null(DataType::String), Value{n}}});
            continue;
        }
        std::int64_t a = 0;
        switch (shape) {
        case 0: a = (n * 7) % 5; break;
        case 1: a = n / 7; break;
        case 2: a = (rows - n) / 7; break;
        case 3: a = (n * 7) % 401; break;
        case 6: a = n / 7; break;
        case 7: a = (rows - n) / 7; break;
        default: a = n / 3; break;
        }
        const auto b = shape >= 6 ? 0 : (n * 13) % 4;
        input.push_back(Row{{Value{a}, b == 3 ? Value::null(DataType::String) : Value{texts[b]}, Value{n}}});
    }
    return input;
}

// Offset-value coding changes how many key columns a sort reads and how often a grouping compares, never its rows or spills.
// Spills with early merges, rising and falling chains with rows held in memory and ties, and grouping inside the sort all take part.
// Chains merging beside runs that share their leading keys, and distinct over chains whose keys span run boundaries, read the offsets where runs join.
// Run structure depends on the platform's row sizes and the temporary path, so such a case tries sizes in turn until one shows what it needs.
void test_offset_value_coding_changes_column_reads_only() {
    const Schema schema{{{"a", DataType::Int64}, {"b", DataType::String, true}, {"id", DataType::Int64}}};
    const SortKey key{KeyColumn{0}, KeyColumn{1, SortDirection::Descending, NullOrder::First}};
    // needs lists what a case must show for its joints to matter: a chain, other merge inputs, resident rows, and early merges.
    enum Need { chain = 1, beside = 2, resident = 4, merged = 8 };
    using Sizes = std::vector<std::pair<std::int64_t, std::size_t>>;
    struct Case { const char* label; int shape; Sizes sizes; int grouping; int needs = 0; };
    const Sizes beside_sizes{{3000, 131072}, {1000, 131072}, {600, 65536}, {1400, 98304}};
    const std::vector<Case> cases{
        {"duplicates", 0, {{3000, 16384}}, 0}, {"rising with ties", 1, {{1500, 65536}}, 0},
        {"falling with ties", 2, {{1500, 65536}}, 0}, {"distinct", 3, {{4000, 16384}}, 1}, {"grouping", 3, {{4000, 16384}}, 2},
        {"rising chain beside runs", 4, beside_sizes, 0, chain | beside},
        {"falling chain beside runs", 5, beside_sizes, 0, chain | beside},
        {"rising chain beside runs after early merges", 4, {{1000, 32768}, {4600, 65536}, {4600, 49152}, {600, 24576}}, 0,
         chain | beside | merged},
        {"distinct over a rising chain after early merges", 8, {{2200, 16384}, {1400, 16384}, {1800, 16384}}, 1, chain | merged},
        {"distinct over a rising chain with resident rows", 6, {{3000, 131072}, {1000, 49152}, {1400, 65536}, {1800, 98304}}, 1,
         chain | resident},
        {"distinct over a falling chain with resident rows", 7, {{1500, 65536}, {1000, 49152}, {1400, 65536}, {1800, 98304}}, 1,
         chain | resident}};
    for (const auto& item : cases) {
        std::optional<Grouping> grouping;
        if (item.grouping == 1) {
            grouping = Grouping::distinct();
        } else if (item.grouping == 2) {
            grouping = Grouping::aggregate({Aggregate::count_rows("n"), Aggregate::sum(2, "s")});
        }
        bool shown = false;
        for (const auto& [rows, budget] : item.sizes) {
            const std::string label = std::string{item.label} + " at " + std::to_string(rows) + " rows";
            const auto input = coding_input(item.shape, rows);
            const rqe::test::TemporaryDirectory directory;
            const auto coded = run_with_coding(input, schema, key, budget, grouping, true, directory);
            const auto plain = run_with_coding(input, schema, key, budget, grouping, false, directory);
            require(coded.rows == plain.rows, (label + ": coding changed the sorted rows").c_str());
            require(coded.stats.bytes_written > 0, (label + ": the sort did not spill").c_str());
            require(coded.stats.bytes_written == plain.stats.bytes_written &&
                    coded.stats.sort_metrics.back().intermediate_merge_count == plain.stats.sort_metrics.back().intermediate_merge_count,
                    (label + ": coding changed the spills").c_str());
            // A grouping reads ties from offsets instead of comparing, while a plain sort makes exactly the same matches.
            if (grouping) {
                require(coded.stats.row_comparisons < plain.stats.row_comparisons, (label + ": grouping still compared every tie").c_str());
            } else {
                require(coded.stats.row_comparisons == plain.stats.row_comparisons, (label + ": coding changed the matches").c_str());
            }
            require(coded.stats.key_column_comparisons < plain.stats.key_column_comparisons,
                    (label + ": coding saved no column reads").c_str());
            require(plain.stats.offset_decided_comparisons == 0 &&
                    (coded.stats.offset_decided_comparisons > 0 || (item.shape != 0 && item.shape != 3)),
                    (label + ": offsets settled comparisons only with coding on").c_str());
            const auto& shape = coded.stats.sort_metrics.back();
            shown = ((item.needs & chain) == 0 || shape.chained_runs > 0) && ((item.needs & beside) == 0 || shape.final_fan_in > 1) &&
                    ((item.needs & resident) == 0 || shape.in_memory_rows > 0) &&
                    ((item.needs & merged) == 0 || shape.intermediate_merge_count > 0);
            if (shown) {
                break;
            }
        }
        require(shown, (std::string{item.label} + ": no size joins runs the way this case needs").c_str());
    }
}

// Cache-sized runs change how a batch is sorted in memory, never the rows, the spills, or the merges.
// Batches here exceed the 1 MiB cache, in memory, spilling, and with distinct inside the sort.
void test_cache_runs_change_only_the_in_memory_sort() {
    const Schema schema{{{"a", DataType::Int64}, {"b", DataType::String, true}, {"id", DataType::Int64}}};
    const SortKey key{KeyColumn{0}, KeyColumn{1, SortDirection::Descending, NullOrder::First}};
    struct Case { const char* label; int shape; std::int64_t rows; std::size_t budget; bool distinct; };
    const Case cases[] = {{"in memory", 3, 30000, 16 * 1024 * 1024, false}, {"spilling", 0, 60000, 2 * 1024 * 1024, false},
                          {"distinct", 3, 60000, 2 * 1024 * 1024, true}};
    for (const auto& item : cases) {
        const auto input = coding_input(item.shape, item.rows);
        const std::optional<Grouping> grouping = item.distinct ? std::optional<Grouping>{Grouping::distinct()} : std::nullopt;
        const rqe::test::TemporaryDirectory directory;
        const auto cached = run_with_coding(input, schema, key, item.budget, grouping, true, directory);
        const auto whole = run_with_coding(input, schema, key, item.budget, grouping, true, directory, 0);
        const std::string label = item.label;
        const auto& on = cached.stats.sort_metrics.back();
        const auto& off = whole.stats.sort_metrics.back();
        require(cached.rows == whole.rows, (label + ": cache runs changed the sorted rows").c_str());
        require(cached.stats.bytes_written == whole.stats.bytes_written && on.initial_run_count == off.initial_run_count &&
                on.intermediate_merge_count == off.intermediate_merge_count,
                (label + ": cache runs changed the spills or merges").c_str());
        require(on.cache_runs > 0 && off.cache_runs == 0, (label + ": cache runs were not used exactly when enabled").c_str());
    }
}

// Reading ahead changes only how large the merge buffers are and how long inputs wait, never the rows, comparisons, spills or bytes read.
// Its spare buffers come out of the memory planned for the inputs' buffers, so peak memory never rises.
// Each run's first block is read on demand, and where no input ends early, most later blocks are read ahead.
void test_read_ahead_changes_only_buffers_and_waits() {
    const Schema schema{{{"a", DataType::Int64}, {"b", DataType::String, true}, {"id", DataType::Int64}}};
    const SortKey key{KeyColumn{0}, KeyColumn{1, SortDirection::Descending, NullOrder::First}};
    struct Case { const char* label; int shape; std::int64_t rows; std::size_t budget; bool distinct; bool inputs_end_late; };
    const Case cases[] = {{"intermediate merges", 0, 60000, 256 * 1024, false, true},
                          {"rising chains", 6, 60000, 512 * 1024, false, true},
                          {"falling chains", 7, 60000, 2 * 1024 * 1024, false, false},
                          {"distinct", 3, 60000, 256 * 1024, true, true}};
    for (const auto& item : cases) {
        const auto input = coding_input(item.shape, item.rows);
        const std::optional<Grouping> grouping = item.distinct ? std::optional<Grouping>{Grouping::distinct()} : std::nullopt;
        const rqe::test::TemporaryDirectory directory;
        const auto ahead = run_with_coding(input, schema, key, item.budget, grouping, true, directory);
        const auto demand = run_with_coding(input, schema, key, item.budget, grouping, true, directory,
                                            config::default_cache_bytes, false);
        const std::string label = item.label;
        const auto& on = ahead.stats.sort_metrics.back();
        const auto& off = demand.stats.sort_metrics.back();
        require(ahead.rows == demand.rows, (label + ": read-ahead changed the sorted rows").c_str());
        require(ahead.stats.row_comparisons == demand.stats.row_comparisons &&
                ahead.stats.key_column_comparisons == demand.stats.key_column_comparisons &&
                ahead.stats.bytes_read == demand.stats.bytes_read && ahead.stats.bytes_written == demand.stats.bytes_written &&
                on.initial_run_count == off.initial_run_count && on.intermediate_merge_count == off.intermediate_merge_count &&
                on.final_fan_in == off.final_fan_in && on.chained_runs == off.chained_runs,
                (label + ": read-ahead changed the comparisons, runs, merges or bytes").c_str());
        require(ahead.peak_bytes <= demand.peak_bytes, (label + ": read-ahead raised peak memory").c_str());
        require(on.read_ahead_buffers > 0 && on.prefetched_blocks > 0 && off.read_ahead_buffers == 0 &&
                off.prefetched_blocks == 0 && off.demand_blocks == 0,
                (label + ": read-ahead was not used exactly when enabled").c_str());
        require(on.demand_blocks >= on.initial_run_count + on.intermediate_merge_count && on.prefetched_blocks > 0 &&
                (!item.inputs_end_late || on.prefetched_blocks > on.demand_blocks),
                (label + ": too few blocks were read ahead").c_str());
        require(item.shape != 0 || on.intermediate_merge_count > 0, (label + ": the case merged no runs early").c_str());
        require(item.shape < 6 || on.chained_runs > 0, (label + ": the case chained no runs").c_str());
    }
}

// Run file buffers stop at one storage page, so a smaller page shrinks them and never changes the rows.
// A page below the smallest buffer leaves the smallest buffer, so even a one-byte page sorts correctly.
// At 4 KiB eight small rows spill into two runs whose merge the worst-case estimates rule out, yet it fits, so the sort completes.
// Before the merge was tried anyway, these rows sorted only from about 4.2 KiB, entirely in memory.
void test_merge_below_the_estimates() {
    const Schema schema{{{"id", DataType::String, true}, {"name", DataType::String, true}, {"year", DataType::String, true}}};
    const char* years[] = {"junior", "senior", "sophomore", "freshman"};
    std::vector<Row> rows;
    std::vector<std::pair<std::string, int>> expected;
    for (int i = 0; i < 8; i++) {
        const std::string id = std::to_string(1007 - i * 3 % 7);
        rows.push_back(Row{{Value{id}, Value{"name" + std::to_string(i)}, Value{years[i % 4]}}});
        expected.emplace_back(id, i);
    }
    std::stable_sort(expected.begin(), expected.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{4096, directory.path(), 42, false}};
    SortPlan plan{std::make_unique<ScanPlan>(schema, rows), SortKey{KeyColumn{0}}};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row row;
    for (const auto& [id, position] : expected) {
        require(iterator->next(row), "the sort ended early");
        const auto& name = std::get<ValueString>(row.value(1).storage());
        require(std::string{name.data(), name.size()} == "name" + std::to_string(position), "the sort lost order or stability");
    }
    require(!iterator->next(row), "the sort emitted extra rows");
    iterator->close();
    row = Row{};
    require(context.stats().sort_metrics.back().initial_runs.size() == 2, "the rows did not spill into two runs");
    require(context.memory().peak_bytes() <= 4096 && context.memory().used_bytes() == 0, "the sort broke its budget or leaked");
    require(std::filesystem::is_empty(directory.path()), "the sort left run files behind");
}

void test_page_size_caps_io_buffers() {
    const Schema schema{{{"a", DataType::Int64}, {"b", DataType::String, true}, {"id", DataType::Int64}}};
    const SortKey key{KeyColumn{0}, KeyColumn{1, SortDirection::Descending, NullOrder::First}};
    const auto input = coding_input(0, 30000);
    const std::size_t budget = 1024 * 1024;
    const std::size_t small_page = 8 * 1024;
    const rqe::test::TemporaryDirectory directory;
    const auto full = run_with_coding(input, schema, key, budget, std::nullopt, true, directory);
    const auto paged = run_with_coding(input, schema, key, budget, std::nullopt, true, directory,
                                       config::default_cache_bytes, true, small_page);
    const auto tiny = run_with_coding(input, schema, key, budget, std::nullopt, true, directory,
                                      config::default_cache_bytes, true, 1);
    require(full.rows == paged.rows && full.rows == tiny.rows, "the page size changed the sorted rows");
    require(full.stats.bytes_written > 0, "the page size case did not spill");
    const auto& wide = full.stats.sort_metrics.back();
    const auto& narrow = paged.stats.sort_metrics.back();
    require(wide.merge_buffer_bytes > small_page && narrow.merge_buffer_bytes > 0 && narrow.merge_buffer_bytes <= small_page,
            "the page size did not cap the merge buffers");
}

void test_oversized_rows_fail_before_merging() {
    // Rows near a fifth of the budget leave no guaranteed two-way merge, so planning rejects them before any merge starts.
    rqe::test::TemporaryDirectory directory;
    ExpectedRows expected;
    SortPlan plan{skewed_scan(300, 40, 1400, 25, expected), SortKey{KeyColumn{0}}};
    ExecutionContext context{ExecutionOptions{8192, directory.path(), 42, false}};
    auto iterator = plan.make_iterator(context);
    require_throws<std::bad_alloc>([&] { iterator->open(); }, "oversized rows were not rejected");
    require(context.stats().bytes_written > 0, "rejection did not happen after spilling runs");
    require(context.memory().used_bytes() == 0, "rejected sort leaked memory");
    require(std::filesystem::is_empty(directory.path()), "rejected sort left run files behind");
    Row output;
    require_throws<std::logic_error>([&] { (void)iterator->next(output); }, "rejected sort stayed open");
    iterator->close();

    ExecutionContext larger{ExecutionOptions{32768, directory.path(), 42, false}};
    iterator = plan.make_iterator(larger);
    iterator->open();
    require_output(*iterator, expected);
    require(larger.memory().peak_bytes() <= 32768, "larger budget run exceeded its budget");
    iterator->close();
    require(std::filesystem::is_empty(directory.path()), "larger budget run left run files behind");
}

void test_many_runs_keep_metadata_bounded() {
    // Hundreds of runs under 16 KiB exceed the run limit, so early merges must keep the charged run list inside the budget.
    rqe::test::TemporaryDirectory directory;
    constexpr std::size_t rows = 8000;
    SortPlan plan{std::make_unique<rqe::test::GeneratedScanPlan>(
                      Schema{{{"k", DataType::Int64}, {"s", DataType::String}}}, rows),
                  SortKey{KeyColumn{0}}};
    ExecutionContext context{ExecutionOptions{16384, directory.path(), 42, false}};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row output;
    std::size_t emitted = 0;
    std::int64_t previous = std::numeric_limits<std::int64_t>::min();
    while (iterator->next(output)) {
        const auto key = std::get<std::int64_t>(output.value(0).storage());
        require(previous <= key, "many-run sort output is out of order");
        previous = key;
        emitted++;
    }
    iterator->close();
    output = Row{};
    const auto& metrics = context.stats().sort_metrics.back();
    require(emitted == rows && metrics.initial_run_rows == rows, "many-run sort lost rows");
    require(metrics.initial_run_count >= 100 && metrics.initial_run_count == metrics.initial_runs.size(),
            "many-run sort did not write the expected runs");
    require(metrics.intermediate_merge_count >= metrics.initial_run_count / 4, "run formation never merged early");
    require(context.memory().peak_bytes() <= 16384, "charged run metadata exceeded the budget");
    require(context.memory().used_bytes() == 0, "many-run sort leaked memory");
    require(std::filesystem::is_empty(directory.path()), "many-run sort left run files behind");
}

// Rows (key, id, payload) with tied keys, so output order also proves stability through id.
std::vector<Row> tied_rows(std::int64_t count) {
    std::vector<Row> rows;
    for (std::int64_t i = 0; i < count; i++) {
        rows.push_back(Row{{Value{(i * 37) % 101}, Value{i}, Value{std::string(40, static_cast<char>('a' + i % 26))}}});
    }
    return rows;
}

Schema tied_schema() {
    return Schema{{{"key", DataType::Int64}, {"id", DataType::Int64}, {"payload", DataType::String}}};
}

// Drains the iterator, requiring ascending keys with ids increasing among ties, and returns the row count.
std::size_t drain_stable(Iterator& iterator) {
    Row output;
    std::size_t rows = 0;
    std::int64_t key = std::numeric_limits<std::int64_t>::min();
    std::int64_t id = -1;
    while (iterator.next(output)) {
        const auto next_key = std::get<std::int64_t>(output.value(0).storage());
        const auto next_id = std::get<std::int64_t>(output.value(1).storage());
        require(key < next_key || (key == next_key && id < next_id), "sort output is out of order or unstable");
        key = next_key;
        id = next_id;
        rows++;
    }
    return rows;
}

SortMetrics sort_rows(std::int64_t count, std::size_t budget, const std::filesystem::path& directory) {
    SortPlan plan{std::make_unique<ScanPlan>(tied_schema(), tied_rows(count)), SortKey{KeyColumn{0}}};
    ExecutionContext context{ExecutionOptions{budget, directory, 42, false}};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    require(drain_stable(*iterator) == static_cast<std::size_t>(count), "sort lost rows");
    iterator->close();
    require(context.memory().peak_bytes() <= budget && context.memory().used_bytes() == 0, "sort broke its budget");
    return context.stats().sort_metrics.back();
}

// The largest input this budget sorts entirely in memory, found by search because row sizes depend on the standard library.
std::int64_t largest_in_memory(std::size_t budget, const std::filesystem::path& directory) {
    std::int64_t fit = 1;
    while (sort_rows(2 * fit, budget, directory).initial_run_count == 0) {
        fit *= 2;
    }
    std::int64_t failing = 2 * fit;
    while (failing - fit > 1) {
        const std::int64_t middle = fit + (failing - fit) / 2;
        if (sort_rows(middle, budget, directory).initial_run_count == 0) {
            fit = middle;
        } else {
            failing = middle;
        }
    }
    return fit;
}

void test_spilling_grows_with_the_excess() {
    // Input one row beyond memory writes only part of it, and writes grow steadily with the excess instead of jumping to the whole input.
    rqe::test::TemporaryDirectory directory;
    constexpr std::size_t budget = 262144;
    const std::int64_t fit = largest_in_memory(budget, directory.path());
    const auto just_beyond = sort_rows(fit + 1, budget, directory.path());
    require(just_beyond.initial_run_count > 0 && just_beyond.in_memory_rows > 0, "input just beyond memory kept no rows resident");
    require(just_beyond.initial_run_rows < static_cast<std::uint64_t>(fit) / 2, "input just beyond memory wrote most of its rows");
    require(just_beyond.initial_run_rows + just_beyond.in_memory_rows == static_cast<std::uint64_t>(fit + 1),
            "spilled and resident rows do not add up to the input");
    std::uint64_t previous = just_beyond.initial_run_rows;
    for (const std::int64_t count : {fit + fit / 4, fit + fit / 2, 2 * fit, 3 * fit}) {
        const auto metrics = sort_rows(count, budget, directory.path());
        require(metrics.initial_run_rows >= previous && metrics.initial_run_rows <= static_cast<std::uint64_t>(count),
                "spilled rows did not grow steadily with the input");
        previous = metrics.initial_run_rows;
    }
    require(std::filesystem::is_empty(directory.path()), "graceful spilling left run files behind");
}

void test_release_memory_keeps_order() {
    // Releasing memory moves the tail of the held rows to runs, in memory-only and resident cases, without changing the output.
    rqe::test::TemporaryDirectory directory;
    const std::int64_t fit = largest_in_memory(262144, directory.path());
    for (const std::int64_t count : {fit / 2, fit + 1}) {
        SortPlan plan{std::make_unique<ScanPlan>(tied_schema(), tied_rows(count)), SortKey{KeyColumn{0}}};
        ExecutionContext context{ExecutionOptions{262144, directory.path(), 42, false}};
        auto iterator = plan.make_iterator(context);
        require(iterator->release_memory(1024) == 0, "a closed sort released memory");
        iterator->open();
        require(context.stats().sort_metrics.back().in_memory_rows > 0, "the sort held no rows to release");
        Row output;
        require(iterator->next(output), "sort ended early");
        const std::size_t used = context.memory().used_bytes();
        const std::size_t freed = iterator->release_memory(used / 2);
        require(freed > 0 && context.memory().used_bytes() + freed <= used, "release freed nothing");
        // Only held rows can move, so a sort with merge readers frees less than one holding everything in memory.
        require(count > fit || freed >= used / 4, "an in-memory sort released too little");
        // Many tiny requests each write a small run, so the charged run list grows several times.
        for (int i = 0; i < 40; i++) {
            (void)iterator->release_memory(1);
        }
        require(context.memory().peak_bytes() <= 262144, "releasing memory exceeded the budget");
        (void)iterator->release_memory(std::size_t{1} << 30);
        const auto& metrics = context.stats().sort_metrics.back();
        // A run must free twice the memory its path keeps, so the last few rows can stay when the temporary path is long.
        // The release still has to keep every row exactly once, move most of them, and stop only when no further run would pay.
        require(metrics.initial_run_rows + metrics.in_memory_rows == static_cast<std::uint64_t>(count),
                "release lost or duplicated rows");
        require(metrics.in_memory_rows < static_cast<std::uint64_t>(count) / 10,
                ("release left too many rows in memory: " + std::to_string(metrics.in_memory_rows) + " of " +
                 std::to_string(count)).c_str());
        require(iterator->release_memory(std::size_t{1} << 30) == 0, "a release stopped while another run would still pay");
        require(drain_stable(*iterator) + 1 == static_cast<std::size_t>(count), "release changed the output");
        iterator->close();
        output = Row{};
        require(context.memory().used_bytes() == 0, "release leaked memory");
        require(std::filesystem::is_empty(directory.path()), "release left run files behind");

        // A fresh sort whose first release is unlimited must do all the moving in that one call.
        SortPlan fresh_plan{std::make_unique<ScanPlan>(tied_schema(), tied_rows(count)), SortKey{KeyColumn{0}}};
        ExecutionContext fresh_context{ExecutionOptions{262144, directory.path(), 42, false}};
        auto fresh = fresh_plan.make_iterator(fresh_context);
        fresh->open();
        require(fresh->next(output), "sort ended early");
        const auto held = fresh_context.stats().sort_metrics.back().in_memory_rows;
        (void)fresh->release_memory(std::size_t{1} << 30);
        const auto& moved = fresh_context.stats().sort_metrics.back();
        require(moved.in_memory_rows < held / 10,
                ("an unlimited release left too many rows in memory: " + std::to_string(moved.in_memory_rows) + " of " +
                 std::to_string(held)).c_str());
        require(fresh->release_memory(std::size_t{1} << 30) == 0, "an unlimited release stopped while another run would pay");
        require(drain_stable(*fresh) + 1 == static_cast<std::size_t>(count), "an unlimited release changed the output");
        fresh->close();
        output = Row{};
        require(fresh_context.memory().used_bytes() == 0 && std::filesystem::is_empty(directory.path()),
                "an unlimited release leaked memory or run files");
    }
}

void test_release_memory_reports_net_bytes() {
    // A release returns exactly what it freed after the bookkeeping its runs keep, and never leaves memory use higher, even under pressure.
    rqe::test::TemporaryDirectory directory;
    const auto open_sort = [&](ExecutionContext& context, std::size_t width) {
        std::vector<Row> rows;
        for (std::int64_t i = 0; i < 20; i++) {
            rows.push_back(Row{{Value{i % 7}, Value{i}, Value{std::string(width, 'x')}}});
        }
        SortPlan plan{std::make_unique<ScanPlan>(tied_schema(), std::move(rows)), SortKey{KeyColumn{0}}};
        auto iterator = plan.make_iterator(context);
        iterator->open();
        return iterator;
    };
    const auto release = [](ExecutionContext& context, Iterator& iterator, std::size_t bytes) {
        const std::size_t before = context.memory().used_bytes();
        const std::size_t reported = iterator.release_memory(bytes);
        const std::size_t after = context.memory().used_bytes();
        require(after <= before && reported == before - after, "release reported other than the bytes it freed");
    };
    const auto finish = [&](ExecutionContext& context, Iterator& iterator) {
        require(drain_stable(iterator) == 20, "release changed the output");
        iterator.close();
        require(context.memory().used_bytes() == 0, "release leaked memory");
        require(std::filesystem::is_empty(directory.path()), "release left run files behind");
    };
    for (const std::size_t width : {0, 32, 256, 512}) {
        for (const std::size_t request : {1, 100, 500, 2000, 8000}) {
            for (const int earlier : {0, 3, 4, 7}) {
                ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
                auto iterator = open_sort(context, width);
                for (int i = 0; i < earlier; i++) {
                    release(context, *iterator, 1);
                }
                release(context, *iterator, request);
                finish(context, *iterator);
            }
        }
        for (std::size_t spare = 1200; spare <= 5000; spare += 400) {
            ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
            auto iterator = open_sort(context, width);
            {
                auto pressure = context.memory().reserve(context.memory().remaining_bytes() - spare);
                release(context, *iterator, 1);
            }
            finish(context, *iterator);
        }
    }
}

void test_release_under_symlinked_directory() {
    // Runs land under the resolved directory, so a short symlink to a long path must not make a release cost more than it frees.
    rqe::test::TemporaryDirectory directory;
    // The real path stays under 900 characters, within every filesystem's limit, however long the temporary directory already is.
    auto deep = directory.path();
    for (int i = 0; i < 4 && deep.native().size() + 181 <= 900; i++) {
        deep /= std::string(180, static_cast<char>('a' + i));
    }
    if (deep == directory.path()) {
        deep /= "aa";
    }
    std::filesystem::create_directories(deep);
    const auto alias = directory.path() / "short";
    std::filesystem::create_directory_symlink(deep, alias);
    for (const std::size_t columns : {1, 2, 3}) {
        std::vector<Column> schema_columns;
        for (std::size_t c = 0; c < columns; c++) {
            schema_columns.emplace_back("c" + std::to_string(c), DataType::Int64);
        }
        std::vector<Row> rows;
        for (std::int64_t i = 0; i < 40; i++) {
            std::vector<Value> values(columns, Value{i});
            rows.emplace_back(std::move(values));
        }
        SortPlan plan{std::make_unique<ScanPlan>(Schema{schema_columns}, std::move(rows)), SortKey{KeyColumn{0}}};
        ExecutionContext context{ExecutionOptions{65536, alias, 42, false}};
        auto iterator = plan.make_iterator(context);
        iterator->open();
        const std::size_t before = context.memory().used_bytes();
        const std::size_t reported = iterator->release_memory(1);
        const std::size_t after = context.memory().used_bytes();
        require(after <= before && reported == before - after, "a release through a symlink raised memory use or misreported");
        Row output;
        std::int64_t expected = 0;
        while (iterator->next(output)) {
            require(std::get<std::int64_t>(output.value(0).storage()) == expected++, "release changed the output");
        }
        output = Row{};
        iterator->close();
        require(expected == 40 && context.memory().used_bytes() == 0, "release leaked memory");
        require(std::filesystem::is_empty(deep), "release left run files behind");
    }
}

#if !defined(_WIN32)
// Descriptors this process already holds beyond standard input, output, and error, which a lowered limit must leave room for.
std::size_t inherited_descriptors() {
    std::size_t open = 0;
    for (int descriptor = 3; descriptor < 1024; descriptor++) {
        open += fcntl(descriptor, F_GETFD) != -1 ? 1 : 0;
    }
    return open;
}

// Lowers the open-file limit after a sort has already run, so the cap must be read again, and resident rows must not count as a file.
// A process that inherited more descriptors than the sort's reserve of 16 leaves would run out of files, so it skips the check.
void test_descriptor_limit_is_read_per_sort() {
    if (const std::size_t inherited = inherited_descriptors(); inherited > 8) {
        std::cerr << "skipped: " << inherited << " inherited descriptors leave too few under a limit of 32\n";
        return;
    }
    rqe::test::TemporaryDirectory directory;
    const std::size_t budget = 262144;
    const std::int64_t fit = largest_in_memory(budget, directory.path());
    const auto sort = [&](std::int64_t count) {
        SortPlan plan{std::make_unique<ScanPlan>(tied_schema(), tied_rows(count)), SortKey{KeyColumn{0}}};
        ExecutionContext context{ExecutionOptions{budget, directory.path(), 42, false}};
        auto iterator = plan.make_iterator(context);
        iterator->open();
        require(drain_stable(*iterator) == static_cast<std::size_t>(count), "sort lost rows");
        iterator->close();
        require(context.memory().used_bytes() == 0 && std::filesystem::is_empty(directory.path()), "sort leaked");
        return context.stats().sort_metrics.back();
    };
    const auto before = sort(40 * fit);
    // The decisive input has exactly four runs and a resident tail: the runs fill the four-file allowance, and the tail opens no file.
    // The fourth run must be the end-of-input spill, which holds as many rows as all earlier runs, so that all four exist when the cap is checked.
    std::optional<std::int64_t> four_runs;
    for (std::int64_t count = fit + 1; count <= 4 * fit && !four_runs; count += std::max<std::int64_t>(1, fit / 128)) {
        const auto metrics = sort(count);
        const auto& runs = metrics.initial_runs;
        if (runs.size() == 4 && metrics.in_memory_rows > 0 && metrics.intermediate_merge_count == 0 &&
            runs[3].rows == runs[0].rows + runs[1].rows + runs[2].rows) {
            four_runs = count;
        }
    }
    require(four_runs.has_value(), "no input with four runs and a resident tail was found");
    const auto baseline = sort(*four_runs);
    rlimit saved{};
    require(getrlimit(RLIMIT_NOFILE, &saved) == 0, "cannot read the open-file limit");
    rlimit lowered = saved;
    lowered.rlim_cur = 32;
    require(setrlimit(RLIMIT_NOFILE, &lowered) == 0, "cannot lower the open-file limit");
    try {
        // Four readers are allowed, so the four runs still merge with the resident tail in one step.
        const auto small = sort(*four_runs);
        require(small.initial_run_count == 4 && small.in_memory_rows == baseline.in_memory_rows &&
                small.intermediate_merge_count == 0,
                "a low descriptor limit spilled resident rows that open no file");
        const auto large = sort(40 * fit);
        require(large.final_fan_in <= 5 && large.intermediate_merge_count > before.intermediate_merge_count,
                "a limit lowered after the first sort was not applied to the next");
    } catch (...) {
        (void)setrlimit(RLIMIT_NOFILE, &saved);
        throw;
    }
    require(setrlimit(RLIMIT_NOFILE, &saved) == 0, "cannot restore the open-file limit");
}
#endif

void test_join_inputs_share_memory() {
    // Each input alone needs most of the budget, so the join's right sort runs only after the left releases its excess.
    rqe::test::TemporaryDirectory directory;
    constexpr std::int64_t count = 300;
    const auto plan = [&] {
        return std::make_unique<MergeJoinPlan>(
            std::make_unique<SortPlan>(std::make_unique<ScanPlan>(tied_schema(), tied_rows(count)), SortKey{KeyColumn{1}}),
            std::make_unique<SortPlan>(std::make_unique<ScanPlan>(tied_schema(), tied_rows(count)), SortKey{KeyColumn{1}}),
            SortKey{KeyColumn{1}}, SortKey{KeyColumn{1}}, MergeJoinMode::Inner);
    };
    constexpr std::size_t budget = 131072;
    ExecutionContext probe{ExecutionOptions{budget, directory.path(), 42, false}};
    {
        SortPlan alone{std::make_unique<ScanPlan>(tied_schema(), tied_rows(count)), SortKey{KeyColumn{1}}};
        auto iterator = alone.make_iterator(probe);
        iterator->open();
        require(probe.memory().used_bytes() > budget / 2 && probe.stats().sort_metrics.back().initial_run_count == 0,
                "one input does not fit in memory while needing most of the budget");
        iterator->close();
    }
    ExecutionContext context{ExecutionOptions{budget, directory.path(), 42, false}};
    auto iterator = plan()->make_iterator(context);
    iterator->open();
    Row output;
    std::int64_t expected_id = 0;
    while (iterator->next(output)) {
        require(std::get<std::int64_t>(output.value(1).storage()) == expected_id &&
                std::get<std::int64_t>(output.value(4).storage()) == expected_id, "join paired the wrong rows");
        expected_id++;
    }
    require(expected_id == count, "join lost rows");
    require(context.stats().sort_metrics.front().initial_run_rows > 0, "the left sort did not release memory");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0 && std::filesystem::is_empty(directory.path()), "join leaked resources");
}

struct Probe { int closes = 0; bool fail_close = false; bool fail_open = false; };
class FailingIterator final : public Iterator {
public:
    explicit FailingIterator(Probe& probe) : probe_(probe) {}
    void open() override { if (probe_.fail_open) throw std::runtime_error("open failure"); }
    bool next(Row&) override { throw std::runtime_error("next failure"); }
    void close() override { probe_.closes++; if (probe_.fail_close) throw std::runtime_error("close failure"); }
private:
    Probe& probe_;
};
class FailingPlan final : public Plan {
public:
    explicit FailingPlan(Probe& probe) : probe_(probe) {}
    const Schema& schema() const noexcept override { return schema_; }
    std::unique_ptr<Iterator> make_iterator(ExecutionContext&) const override {
        return std::make_unique<FailingIterator>(probe_);
    }
private:
    Probe& probe_;
    Schema schema_ = make_schema();
};

void test_child_failure_cleanup() {
    const rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    Probe probe;
    probe.fail_close = true;
    SortPlan plan{std::make_unique<FailingPlan>(probe), SortKey{KeyColumn{0}}};
    auto iterator = plan.make_iterator(context);
    try {
        iterator->open();
        throw std::logic_error("failure was not propagated");
    } catch (const std::runtime_error& error) {
        require(std::string{error.what()} == "next failure", "cleanup replaced original failure");
    }
    require(probe.closes == 1 && context.memory().used_bytes() == 0, "child failure was not cleaned up");
    iterator->close();
    probe.fail_close = false;
    probe.fail_open = true;
    require_throws<std::runtime_error>([&] { iterator->open(); }, "child open failure was not propagated");
    require(probe.closes == 2 && context.memory().used_bytes() == 0, "failed child open was not cleaned up");
}
}

int main() {
    return rqe::test::run_tests({
        {"order, stability and lifecycle", test_order_stability_and_lifecycle},
        {"empty and retained output", test_empty_and_retained_output},
        {"budget failure cleanup and retry", test_budget_failure_cleanup_and_retry},
        {"failure after input releases buffers", test_failure_after_input_releases_buffers},
        {"external sort spills, merges and reopens", test_external_sort_spills_merges_and_reopens},
        {"interrupts remove spilled runs", test_interrupts_remove_spilled_runs},
        {"external sort duplicate and constant keys", test_external_sort_duplicate_and_constant_keys},
        {"external sort skewed row sizes", test_external_sort_skewed_row_sizes},
        {"presorted runs chain", test_presorted_runs_chain},
        {"chaining gives way to wide keys and rows", test_chaining_gives_way_to_wide_keys_and_rows},
        {"offset-value coding changes column reads only", test_offset_value_coding_changes_column_reads_only},
        {"cache runs change only the in-memory sort", test_cache_runs_change_only_the_in_memory_sort},
        {"read-ahead changes only buffers and waits", test_read_ahead_changes_only_buffers_and_waits},
        {"merge below the estimates", test_merge_below_the_estimates},
        {"page size caps I/O buffers", test_page_size_caps_io_buffers},
        {"oversized rows fail before merging", test_oversized_rows_fail_before_merging},
        {"many runs keep metadata bounded", test_many_runs_keep_metadata_bounded},
        {"spilling grows with the excess", test_spilling_grows_with_the_excess},
        {"release memory keeps order", test_release_memory_keeps_order},
        {"release memory reports net bytes", test_release_memory_reports_net_bytes},
        {"release under symlinked directory", test_release_under_symlinked_directory},
#if !defined(_WIN32)
        {"descriptor limit is read per sort", test_descriptor_limit_is_read_per_sort},
#endif
        {"join inputs share memory", test_join_inputs_share_memory},
        {"plan validation and lifetime", test_plan_validation_and_lifetime},
        {"child failure cleanup", test_child_failure_cleanup},
    });
}
