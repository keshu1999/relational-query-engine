#include "rqe/operator/sort.hpp"
#include "rqe/operator/merge_join.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_context.hpp"
#include "common/file_helpers.hpp"
#include "common/generated_scan.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <new>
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
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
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
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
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
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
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
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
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

    ExecutionContext context{ExecutionOptions{8192, ".", 42, false}};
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
    constexpr std::int64_t count = 150;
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
    ExecutionContext context{ExecutionOptions{16384, ".", 42, false}};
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
    require(context.memory().peak_bytes() <= 16384, "external sort exceeded its budget");

    require(context.stats().sort_metrics.size() == 1, "external sort did not register metrics");
    const auto& metrics = context.stats().sort_metrics.back();
    require(metrics.input_rows == 150 && metrics.output_rows == 150,
            "metrics row counts are incorrect");
    require(metrics.in_memory_rows == 0 && metrics.initial_runs.size() >= 2,
            "external sort did not record its initial runs");
    std::uint64_t run_rows = 0;
    for (const auto& run : metrics.initial_runs) {
        require(run.rows > 0 && run.bytes > 0, "an initial run reported an empty size");
        run_rows += run.rows;
    }
    require(run_rows == 150, "initial run sizes do not sum to the input");
    require(metrics.final_fan_in >= 2 && metrics.merge_buffer_bytes > 0,
            "final merge metrics are missing");
    require(!metrics.intermediate_merges.empty(), "input did not need an intermediate merge");
    for (const auto& merge : metrics.intermediate_merges) {
        require(merge.fan_in >= 2 && merge.produced.rows <= 150 && merge.produced.rows > 0,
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

void test_external_sort_duplicate_and_constant_keys() {
    Schema schema{{{"key", DataType::Int64}, {"val", DataType::String}}};
    std::vector<Row> input;
    for (std::int64_t i = 0; i < 80; i++) {
        input.push_back(Row{{Value{std::int64_t{7}},
                             Value{std::string(220, 'k') + std::to_string(i)}}});
    }
    SortPlan plan{std::make_unique<ScanPlan>(schema, std::move(input)), SortKey{KeyColumn{0}}};
    ExecutionContext context{ExecutionOptions{16384, ".", 42, false}};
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
        // Rows already passed to the merge or the consumer stay unwritten.
        require(metrics.in_memory_rows <= 2 && metrics.initial_run_rows + metrics.in_memory_rows == static_cast<std::uint64_t>(count),
                "release did not move every held row to runs");
        require(drain_stable(*iterator) + 1 == static_cast<std::size_t>(count), "release changed the output");
        iterator->close();
        output = Row{};
        require(context.memory().used_bytes() == 0, "release leaked memory");
        require(std::filesystem::is_empty(directory.path()), "release left run files behind");
    }
}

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
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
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
        {"external sort duplicate and constant keys", test_external_sort_duplicate_and_constant_keys},
        {"external sort skewed row sizes", test_external_sort_skewed_row_sizes},
        {"oversized rows fail before merging", test_oversized_rows_fail_before_merging},
        {"many runs keep metadata bounded", test_many_runs_keep_metadata_bounded},
        {"spilling grows with the excess", test_spilling_grows_with_the_excess},
        {"release memory keeps order", test_release_memory_keeps_order},
        {"join inputs share memory", test_join_inputs_share_memory},
        {"plan validation and lifetime", test_plan_validation_and_lifetime},
        {"child failure cleanup", test_child_failure_cleanup},
    });
}
