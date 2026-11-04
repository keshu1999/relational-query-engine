#include "rqe/operator/scan.hpp"
#include "rqe/execution/execution_context.hpp"

#include "common/test_helpers.hpp"

#include <cstddef>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using rqe::test::check_row;
using rqe::test::require;
using rqe::test::require_throws;

// Measure the row representation without assuming allocator header/string sizes.
std::size_t row_charge(const rqe::Row& source) {
    rqe::MemoryBudget budget{65536};
    std::size_t charge;
    {
        const auto copy = source.clone(budget);
        charge = budget.used_bytes();
    }
    require(budget.used_bytes() == 0, "row charge measurement leaked storage");
    return charge;
}

struct ScanFixture {
    rqe::ExecutionContext context{rqe::ExecutionOptions{1024, ".", 42, false}};
    const rqe::Row first{std::vector<rqe::Value>{rqe::Value{10}}};
    const rqe::Row second{std::vector<rqe::Value>{rqe::Value{20}}};
    const rqe::ScanPlan plan{
        rqe::Schema{std::vector<rqe::Column>{{"id", rqe::DataType::Int64}}},
        std::vector<rqe::Row>{first, second}
    };
    std::unique_ptr<rqe::Iterator> iterator = plan.make_iterator(context);
    rqe::Row output{std::vector<rqe::Value>{rqe::Value{"sentinel"}}};
};

void test_empty_scan() {
    ScanFixture fixture;
    const rqe::ScanPlan plan{fixture.plan.schema(), std::vector<rqe::Row>{}};
    auto iterator = plan.make_iterator(fixture.context);
    const auto sentinel = fixture.output;
    iterator->open();
    require(!iterator->next(fixture.output), "empty scan emitted a row");
    require(!iterator->next(fixture.output), "empty scan must remain exhausted");
    check_row(fixture.output, sentinel);
    require(fixture.context.stats().rows_scanned == 0, "empty scan incremented row count");
    iterator->close();
}

void test_single_row_and_schema() {
    ScanFixture fixture;
    const rqe::ScanPlan plan{fixture.plan.schema(), std::vector<rqe::Row>{fixture.first}};
    const rqe::Plan& base = plan;
    require(base.schema().column_count() == 1, "scan lost schema columns");
    const auto& column = base.schema().column(0);
    require(column.name == "id" && column.type == rqe::DataType::Int64 && !column.nullable,
            "scan changed schema metadata");
    auto iterator = base.make_iterator(fixture.context);
    iterator->open();
    require(iterator->next(fixture.output), "single row was not emitted");
    check_row(fixture.output, fixture.first);
    require(!iterator->next(fixture.output), "single-row scan emitted extra rows");
    check_row(fixture.output, fixture.first);
    require(fixture.context.stats().rows_scanned == 1, "single row was not counted exactly once");
    iterator->close();
}

void test_mixed_values_nulls_and_order() {
    ScanFixture fixture;
    rqe::ExecutionContext context{rqe::ExecutionOptions{65536, ".", 42, false}};
    const rqe::Schema schema{std::vector<rqe::Column>{
        {"id", rqe::DataType::Int64, true},
        {"score", rqe::DataType::Double, true},
        {"active", rqe::DataType::Boolean, true},
        {"name", rqe::DataType::String, true},
    }};
    const std::vector<rqe::Row> rows{
        rqe::Row{std::vector<rqe::Value>{
            rqe::Value{2},
            rqe::Value{3.5},
            rqe::Value{true},
            rqe::Value{std::string(1000, 'x')},
        }},
        rqe::Row{std::vector<rqe::Value>{
            rqe::Value::null(rqe::DataType::Int64),
            rqe::Value::null(rqe::DataType::Double),
            rqe::Value::null(rqe::DataType::Boolean),
            rqe::Value::null(rqe::DataType::String),
        }},
        rqe::Row{std::vector<rqe::Value>{
            rqe::Value{1}, rqe::Value{-2.5},
            rqe::Value{false},
            rqe::Value{std::string{"a\0b", 3}},
        }},
    };
    const rqe::ScanPlan plan{schema, rows};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    for (const auto& expected : rows) {
        require(iterator->next(fixture.output), "scan ended before all rows were emitted");
        check_row(fixture.output, expected);
    }
    require(!iterator->next(fixture.output), "scan emitted extra rows");
    require(context.stats().rows_scanned == rows.size(), "incorrect mixed-row count");
    iterator->close();
}

void test_zero_column_rows() {
    ScanFixture fixture;
    const rqe::ScanPlan plan{
        rqe::Schema{
            std::vector<rqe::Column>{}
        },
        std::vector<rqe::Row>{
            rqe::Row{},
            rqe::Row{}
        }
    };
    auto iterator = plan.make_iterator(fixture.context);
    iterator->open();
    for (int i = 0; i < 2; i++) {
        require(iterator->next(fixture.output), "zero-column row mistaken for end-of-stream");
        require(fixture.output.column_count() == 0, "zero-column row did not replace output");
    }
    require(!iterator->next(fixture.output), "zero-column scan emitted extra rows");
    require(fixture.context.stats().rows_scanned == 2, "zero-column rows were not counted");
    iterator->close();
}

void test_missing_columns_rejected() {
    ScanFixture fixture;
    require_throws<std::invalid_argument>([&] {
        const rqe::ScanPlan plan{fixture.plan.schema(), {
            fixture.first,
            rqe::Row{}
        }};
    }, "scan must reject a later row with missing columns during construction");
}

void test_extra_columns_rejected() {
    ScanFixture fixture;
    require_throws<std::invalid_argument>([&] {
        const rqe::ScanPlan plan{fixture.plan.schema(), {
            rqe::Row{std::vector<rqe::Value>{
                rqe::Value{1},
                rqe::Value{2}
            }}
        }};
    }, "scan must reject a row with extra columns during construction");
}

void test_wrong_type_rejected() {
    ScanFixture fixture;
    require_throws<std::invalid_argument>([&] {
        const rqe::ScanPlan plan{fixture.plan.schema(), {
            fixture.first,
            fixture.output}
        };
    }, "scan must validate the type of every input row");
}

void test_nonnullable_null_rejected() {
    ScanFixture fixture;
    require_throws<std::invalid_argument>([&] {
        const rqe::ScanPlan plan{fixture.plan.schema(), {
            rqe::Row{std::vector<rqe::Value>{
                rqe::Value::null(rqe::DataType::Int64)
            }}
        }};
    }, "scan must reject NULL in a non-nullable column");
}

void test_wrong_typed_null_rejected() {
    require_throws<std::invalid_argument>([] {
        const rqe::ScanPlan plan{
            rqe::Schema{std::vector<rqe::Column>{
                {"id", rqe::DataType::Int64, true}
            }},
            {rqe::Row{std::vector<rqe::Value>{
                rqe::Value::null(rqe::DataType::String)
            }}}
        };
    }, "scan must reject a NULL with the wrong declared type");
}

void test_next_before_open() {
    ScanFixture fixture;
    const auto sentinel = fixture.output;
    require_throws<std::logic_error>([&] {
        (void)fixture.iterator->next(fixture.output);
    },
    "next before open must throw");
    check_row(fixture.output, sentinel);
    require(fixture.context.stats().rows_scanned == 0, "invalid next changed statistics");
    fixture.iterator->open();
    require(fixture.iterator->next(fixture.output), "invalid next consumed the first row");
    check_row(fixture.output, fixture.first);
}

void test_next_after_close() {
    ScanFixture fixture;
    fixture.iterator->open();
    require(fixture.iterator->next(fixture.output), "missing first row");
    fixture.iterator->close();
    require_throws<std::logic_error>([&] {
        (void)fixture.iterator->next(fixture.output);
    },
    "next after close must throw");
    check_row(fixture.output, fixture.first);
    require(fixture.context.stats().rows_scanned == 1, "next after close changed statistics");
}

void test_double_open_preserves_position() {
    ScanFixture fixture;
    fixture.iterator->open();
    require(fixture.iterator->next(fixture.output), "missing first row");
    require_throws<std::logic_error>([&] {
        fixture.iterator->open();
    },
    "double open must throw");
    require(fixture.iterator->next(fixture.output), "double open lost the second row");
    check_row(fixture.output, fixture.second);
    require(fixture.context.stats().rows_scanned == 2, "double open reset counters");
    fixture.iterator->close();
}

void test_repeated_exhaustion() {
    ScanFixture fixture;
    fixture.iterator->open();
    require(fixture.iterator->next(fixture.output), "missing first row");
    require(fixture.iterator->next(fixture.output), "missing second row");
    for (int i = 0; i < 3; i++) {
        require(!fixture.iterator->next(fixture.output), "exhausted scan returned true");
        check_row(fixture.output, fixture.second);
    }
    require_throws<std::logic_error>([&] {
        fixture.iterator->open();
    },
    "exhaustion must not implicitly close the iterator");
    require(fixture.context.stats().rows_scanned == 2, "exhaustion changed counters");
    fixture.iterator->close();
}

void test_close_is_idempotent() {
    ScanFixture fixture;
    fixture.iterator->close();
    fixture.iterator->close();
    fixture.iterator->open();
    fixture.iterator->close();
    fixture.iterator->close();
    require(fixture.context.stats().rows_scanned == 0, "open or close counted unread rows");
    fixture.iterator->open();
    require(fixture.iterator->next(fixture.output), "closing without reading lost input");
    check_row(fixture.output, fixture.first);
    fixture.iterator->close();
}

void test_reopen_after_partial_scan() {
    ScanFixture fixture;
    fixture.iterator->open();
    require(fixture.iterator->next(fixture.output), "missing first row");
    fixture.iterator->close();
    fixture.iterator->open();
    require(fixture.iterator->next(fixture.output), "reopened scan missing first row");
    check_row(fixture.output, fixture.first);
    require(fixture.iterator->next(fixture.output), "reopened scan missing second row");
    check_row(fixture.output, fixture.second);
    require(!fixture.iterator->next(fixture.output), "reopened scan emitted extra rows");
    require(fixture.context.stats().rows_scanned == 3, "reopen reset cumulative statistics");
    fixture.iterator->close();
}

void test_reopen_after_exhaustion() {
    ScanFixture fixture;
    for (int pass = 0; pass < 2; pass++) {
        fixture.iterator->open();
        require(fixture.iterator->next(fixture.output), "missing first row on repeated scan");
        check_row(fixture.output, fixture.first);
        require(fixture.iterator->next(fixture.output), "missing second row on repeated scan");
        check_row(fixture.output, fixture.second);
        require(!fixture.iterator->next(fixture.output), "repeated scan emitted extra rows");
        fixture.iterator->close();
    }
    require(fixture.context.stats().rows_scanned == 4, "repeated scans lost cumulative statistics");
}

void test_independent_iterators() {
    ScanFixture fixture;
    auto other = fixture.plan.make_iterator(fixture.context);
    fixture.iterator->open();
    other->open();
    require(fixture.iterator->next(fixture.output), "first iterator missing first row");
    require(fixture.iterator->next(fixture.output), "first iterator missing second row");
    require(other->next(fixture.output), "second iterator was advanced by the first");
    check_row(fixture.output, fixture.first);
    fixture.iterator->close();
    require(other->next(fixture.output), "closing first iterator affected second iterator");
    check_row(fixture.output, fixture.second);
    require(!other->next(fixture.output), "second iterator emitted extra rows");
    require(fixture.context.stats().rows_scanned == 4, "shared context did not count both iterators");
    other->close();
}

void test_independent_contexts_and_unrelated_counters() {
    ScanFixture fixture;
    rqe::ExecutionContext other_context{rqe::ExecutionOptions{1024, ".", 42, false}};
    auto other = fixture.plan.make_iterator(other_context);
    fixture.context.stats() = rqe::ExecutionStats{5, 7, 11, 13, 17, {}};
    fixture.iterator->open();
    require(fixture.iterator->next(fixture.output), "missing first-context row");
    other->open();
    require(other->next(fixture.output), "missing second-context row");
    require(other->next(fixture.output), "missing second-context second row");
    fixture.iterator->close();
    other->close();
    const auto& stats = fixture.context.stats();
    require(stats.rows_scanned == 6 && other_context.stats().rows_scanned == 2,
            "scan counters leaked between contexts or reset existing totals");
    require(stats.row_comparisons == 7 && stats.key_column_comparisons == 11 &&
            stats.bytes_read == 13 && stats.bytes_written == 17,
            "in-memory scan changed unrelated statistics");
}

void test_plan_owns_input() {
    ScanFixture fixture;
    auto schema = fixture.plan.schema();
    std::vector<rqe::Row> rows{fixture.first, fixture.second};
    const rqe::ScanPlan plan{schema, rows};
    schema = rqe::Schema{std::vector<rqe::Column>{}};
    rows[0] = fixture.output;
    rows.clear();
    require(plan.schema().column_count() == 1, "source mutation changed plan schema");
    auto iterator = plan.make_iterator(fixture.context);
    iterator->open();
    require(iterator->next(fixture.output), "source mutation lost first row");
    check_row(fixture.output, fixture.first);
    require(iterator->next(fixture.output), "source mutation lost second row");
    check_row(fixture.output, fixture.second);
    require(!iterator->next(fixture.output), "source mutation changed row count");
    iterator->close();
}

void test_iterator_outlives_plan() {
    ScanFixture fixture;
    auto iterator = [&] {
        rqe::Schema schema = fixture.plan.schema();
        std::vector<rqe::Row> rows{fixture.first, fixture.second};
        const rqe::ScanPlan plan{std::move(schema), std::move(rows)};
        return plan.make_iterator(fixture.context);
    }();
    iterator->open();
    require(iterator->next(fixture.output), "plan destruction lost first row");
    check_row(fixture.output, fixture.first);
    require(iterator->next(fixture.output), "plan destruction lost second row");
    check_row(fixture.output, fixture.second);
    require(!iterator->next(fixture.output), "plan destruction changed row count");
    iterator->close();
}

void test_output_ownership() {
    ScanFixture fixture;
    fixture.iterator->open();
    require(fixture.iterator->next(fixture.output), "missing first output row");
    const rqe::Row saved = fixture.output;
    require(fixture.iterator->next(fixture.output), "missing second output row");
    check_row(saved, fixture.first);
    check_row(fixture.output, fixture.second);
    fixture.output = rqe::Row{};
    fixture.iterator->close();
    fixture.iterator->open();
    require(fixture.iterator->next(fixture.output), "output mutation changed stored input");
    check_row(fixture.output, fixture.first);
    fixture.iterator.reset();
    check_row(fixture.output, fixture.first);
    check_row(saved, fixture.first);
}

void test_output_storage_is_charged_until_released() {
    const rqe::Row source{{rqe::Value{std::string(1024, 'x')},
                           rqe::Value::null(rqe::DataType::Int64)}};
    const auto charge = row_charge(source);
    rqe::ExecutionContext context{rqe::ExecutionOptions{charge, ".", 42, false}};
    const rqe::ScanPlan plan{
        rqe::Schema{{{"text", rqe::DataType::String}, {"id", rqe::DataType::Int64, true}}},
        {source}
    };
    auto iterator = plan.make_iterator(context);
    iterator->open();
    require(context.memory().used_bytes() == 0, "opening scan charged caller-owned input");
    rqe::Row output;
    require(iterator->next(output), "missing budgeted output");
    check_row(output, source);
    require(context.memory().used_bytes() == charge && context.memory().remaining_bytes() == 0,
            "scan did not charge both the value array and string buffer");
    require(std::get<rqe::ValueString>(output.value(0).storage()).get_allocator()
                == rqe::BudgetAllocator<char>{context.memory()},
            "scan output string retained the fixture allocator");
    require(!iterator->next(output), "exhausted scan tried to allocate another row");
    iterator->close();
    iterator.reset();
    require(context.memory().used_bytes() == charge, "closing scan released caller-retained output");
    check_row(output, source);
    output = rqe::Row{};
    require(context.memory().used_bytes() == 0 && context.memory().peak_bytes() == charge,
            "releasing output lost current or peak accounting");
}

void test_replacement_overlap_failure_and_retry() {
    const rqe::Row first{{rqe::Value{10}}};
    const rqe::Row second{{rqe::Value{20}}};
    const auto charge = row_charge(first);
    rqe::ExecutionContext context{rqe::ExecutionOptions{charge, ".", 42, false}};
    const rqe::ScanPlan plan{rqe::Schema{{{"id", rqe::DataType::Int64}}}, {first, second}};
    auto iterator = plan.make_iterator(context);
    rqe::Row output;
    iterator->open();
    require(iterator->next(output), "exact-fit first row was rejected");
    require_throws<std::bad_alloc>([&] { (void)iterator->next(output); },
                                  "replacement ignored the still-live previous output");
    check_row(output, first);
    require(context.stats().rows_scanned == 1 && context.memory().used_bytes() == charge,
            "failed replacement advanced statistics or changed accounting");
    output = rqe::Row{};
    require(context.memory().used_bytes() == 0, "clearing output did not make room for retry");
    require(iterator->next(output), "retry skipped the second row");
    check_row(output, second);
    require(context.stats().rows_scanned == 2, "retry did not count exactly one new row");
    require(!iterator->next(output), "retry duplicated a row");
    iterator->close();
}

void test_successful_replacement_accounts_for_overlap() {
    const rqe::Row first{{rqe::Value{10}}};
    const rqe::Row second{{rqe::Value{20}}};
    const auto charge = row_charge(first);
    rqe::ExecutionContext context{rqe::ExecutionOptions{2 * charge, ".", 42, false}};
    const rqe::ScanPlan plan{rqe::Schema{{{"id", rqe::DataType::Int64}}}, {first, second}};
    auto iterator = plan.make_iterator(context);
    rqe::Row output;
    iterator->open();
    require(iterator->next(output) && iterator->next(output), "replacement failed with enough space");
    check_row(output, second);
    require(context.memory().used_bytes() == charge && context.memory().peak_bytes() == 2 * charge,
            "replacement did not account for simultaneous old and new row storage");
    iterator->close();
    output = rqe::Row{};
    require(context.memory().used_bytes() == 0, "replacement leaked old or new storage");
}

void test_partial_string_failure_preserves_position_and_counters() {
    const std::string text(1024, 'x');
    const rqe::Row source{{rqe::Value{text}, rqe::Value{text}}};
    const rqe::Row partial{{rqe::Value{text}, rqe::Value::null(rqe::DataType::String)}};
    const auto charge = row_charge(source);
    const auto partial_charge = row_charge(partial);
    require(charge > partial_charge, "fixture must require two separately allocated strings");
    rqe::ExecutionContext context{rqe::ExecutionOptions{charge, ".", 42, false}};
    const rqe::ScanPlan plan{
        rqe::Schema{{{"first", rqe::DataType::String}, {"second", rqe::DataType::String}}},
        {source}
    };
    auto iterator = plan.make_iterator(context);
    auto occupied = context.memory().reserve(charge - partial_charge);
    const auto occupied_bytes = occupied.bytes();
    const rqe::Row sentinel{{rqe::Value{7}}};
    rqe::Row output = sentinel;
    context.stats() = rqe::ExecutionStats{5, 7, 11, 13, 17, {}};
    iterator->open();
    require_throws<std::bad_alloc>([&] { (void)iterator->next(output); },
                                  "scan should fail while cloning the second string");
    check_row(output, sentinel);
    require(context.memory().used_bytes() == occupied_bytes
                && context.memory().peak_bytes() == charge,
            "partially cloned row leaked storage or did not reach the intended failure point");
    const auto& stats = context.stats();
    require(stats.rows_scanned == 5 && stats.row_comparisons == 7
                && stats.key_column_comparisons == 11 && stats.bytes_read == 13 && stats.bytes_written == 17,
            "failed next changed statistics");
    occupied.reset();
    require(iterator->next(output), "failed clone consumed the row");
    check_row(output, source);
    require(context.stats().rows_scanned == 6, "successful retry was not counted once");
    require(!iterator->next(output), "successful retry duplicated the row");
    iterator->close();
    output = rqe::Row{};
    require(context.memory().used_bytes() == 0, "retry leaked row storage");
}

void test_iterators_share_output_budget() {
    const rqe::Row source{{rqe::Value{10}}};
    const auto charge = row_charge(source);
    rqe::ExecutionContext context{rqe::ExecutionOptions{charge, ".", 42, false}};
    const rqe::ScanPlan plan{rqe::Schema{{{"id", rqe::DataType::Int64}}}, {source}};
    auto first = plan.make_iterator(context);
    auto second = plan.make_iterator(context);
    rqe::Row first_output;
    rqe::Row second_output;
    first->open();
    second->open();
    require(first->next(first_output), "first iterator missing output");
    first->close();
    require_throws<std::bad_alloc>([&] { (void)second->next(second_output); },
                                  "second iterator bypassed the shared budget");
    require(second_output.column_count() == 0 && context.stats().rows_scanned == 1,
            "failed second iterator changed output or counters");
    first_output = rqe::Row{};
    require(second->next(second_output), "released output did not make room for second iterator");
    check_row(second_output, source);
    require(context.stats().rows_scanned == 2, "shared scan counter is incorrect");
    second->close();
    second_output = rqe::Row{};
    require(context.memory().used_bytes() == 0, "shared iterators leaked a charge");
}

void test_empty_and_zero_column_scans_need_no_row_allocation() {
    rqe::ExecutionContext context{rqe::ExecutionOptions{1, ".", 42, false}};
    auto occupied = context.memory().reserve(1);
    const rqe::Row sentinel{{rqe::Value{7}}};
    rqe::Row output = sentinel;
    const rqe::ScanPlan empty{rqe::Schema{{}}, {}};
    auto iterator = empty.make_iterator(context);
    iterator->open();
    require(!iterator->next(output), "empty scan produced a row");
    check_row(output, sentinel);
    iterator->close();
    const rqe::ScanPlan zero_columns{rqe::Schema{{}}, {rqe::Row{}}};
    iterator = zero_columns.make_iterator(context);
    iterator->open();
    require(iterator->next(output), "zero-column row required memory despite empty storage");
    require(output.column_count() == 0, "zero-column row did not replace output");
    require(!iterator->next(output), "zero-column scan emitted extra rows");
    iterator->close();
    require(context.memory().used_bytes() == 1 && context.memory().peak_bytes() == 1
                && context.stats().rows_scanned == 1,
            "allocation-free scan changed accounting or counted exhaustion");
}

void test_scan_output_outlives_context() {
    const rqe::Row source{{rqe::Value{std::string(1024, 'x')}}};
    const auto output = [&] {
        rqe::ExecutionContext context{rqe::ExecutionOptions{65536, ".", 42, false}};
        const rqe::ScanPlan plan{rqe::Schema{{{"text", rqe::DataType::String}}}, {source}};
        auto iterator = plan.make_iterator(context);
        rqe::Row row;
        iterator->open();
        require(iterator->next(row), "scan did not produce its retained output");
        iterator->close();
        return row;
    }();
    check_row(output, source);
    const auto copy = output;
    check_row(copy, source);
}

}

int main() {
    return rqe::test::run_tests({
        {"empty scan", test_empty_scan},
        {"single row and schema", test_single_row_and_schema},
        {"mixed values, NULLs, and order", test_mixed_values_nulls_and_order},
        {"zero-column rows", test_zero_column_rows},
        {"missing columns rejected", test_missing_columns_rejected},
        {"extra columns rejected", test_extra_columns_rejected},
        {"wrong type rejected", test_wrong_type_rejected},
        {"non-nullable NULL rejected", test_nonnullable_null_rejected},
        {"wrong typed NULL rejected", test_wrong_typed_null_rejected},
        {"next before open", test_next_before_open},
        {"next after close", test_next_after_close},
        {"double open preserves position", test_double_open_preserves_position},
        {"repeated exhaustion", test_repeated_exhaustion},
        {"close is idempotent", test_close_is_idempotent},
        {"reopen after partial scan", test_reopen_after_partial_scan},
        {"reopen after exhaustion", test_reopen_after_exhaustion},
        {"independent iterators", test_independent_iterators},
        {"independent contexts and unrelated counters", test_independent_contexts_and_unrelated_counters},
        {"plan owns input", test_plan_owns_input},
        {"iterator outlives plan", test_iterator_outlives_plan},
        {"output ownership", test_output_ownership},
        {"output storage charged until released", test_output_storage_is_charged_until_released},
        {"replacement overlap failure and retry", test_replacement_overlap_failure_and_retry},
        {"successful replacement accounts for overlap", test_successful_replacement_accounts_for_overlap},
        {"partial string failure preserves position and counters", test_partial_string_failure_preserves_position_and_counters},
        {"iterators share output budget", test_iterators_share_output_budget},
        {"empty and zero-column scans need no allocation", test_empty_and_zero_column_scans_need_no_row_allocation},
        {"scan output outlives context", test_scan_output_outlives_context},
    });
}
