#include "rqe/operator/scan.hpp"
#include "rqe/execution/execution_context.hpp"

#include "common/test_helpers.hpp"

#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using rqe::test::check_row;
using rqe::test::require;
using rqe::test::require_throws;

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
    auto iterator = plan.make_iterator(fixture.context);
    iterator->open();
    for (const auto& expected : rows) {
        require(iterator->next(fixture.output), "scan ended before all rows were emitted");
        check_row(fixture.output, expected);
    }
    require(!iterator->next(fixture.output), "scan emitted extra rows");
    require(fixture.context.stats().rows_scanned == rows.size(), "incorrect mixed-row count");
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
    for (int i = 0; i < 2; ++i) {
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
    for (int i = 0; i < 3; ++i) {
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
    for (int pass = 0; pass < 2; ++pass) {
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
    fixture.context.stats() = rqe::ExecutionStats{5, 7, 11, 13, 17};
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
    });
}
