#include "common/generated_scan.hpp"

#include "common/execution_helpers.hpp"
#include "common/test_helpers.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace {

using rqe::test::check_row;
using rqe::test::check_rows;
using rqe::test::execute;
using rqe::test::require;
using rqe::test::require_throws;

rqe::Schema generated_schema(bool nullable = false) {
    return rqe::Schema{std::vector<rqe::Column>{
        {"id", rqe::DataType::Int64, nullable},
        {"score", rqe::DataType::Double, nullable},
        {"active", rqe::DataType::Boolean, nullable},
        {"name", rqe::DataType::String, nullable},
    }};
}

struct Fixture {
    rqe::ExecutionContext context{rqe::ExecutionOptions{
        1048576,
        ".",
        42,
        false
    }};
    const rqe::test::GeneratedScanPlan plan{
        generated_schema(true),
        32
    };
    std::unique_ptr<rqe::Iterator> iterator = plan.make_iterator(context);
    rqe::Row output{std::vector<rqe::Value>{rqe::Value{"sentinel"}}};
};

void test_zero_rows() {
    Fixture fixture;
    const rqe::test::GeneratedScanPlan plan{
        generated_schema(),
        0
    };
    auto iterator = plan.make_iterator(fixture.context);
    const auto sentinel = fixture.output;
    iterator->open();

    for (int i = 0; i < 3; i++) {
        require(!iterator->next(fixture.output), "zero-row plan emitted output");
        check_row(fixture.output, sentinel);
    }
    iterator->close();
    require(execute(plan, fixture.context).empty(), "zero-row collector was not empty");
    require(fixture.context.stats().rows_scanned == 0, "zero-row scan incremented statistics");
}

void test_single_row_and_schema() {
    Fixture fixture;
    const rqe::test::GeneratedScanPlan plan{
        generated_schema(),
        1
    };
    const rqe::Plan& base = plan;
    const auto expected_schema = generated_schema();

    require(base.schema().column_count() == 4, "generated plan lost schema columns");
    for (std::size_t i = 0; i < 4; i++) {
        const auto& actual = base.schema().column(i);
        const auto& expected = expected_schema.column(i);
        require(actual.name == expected.name && actual.type == expected.type &&
                actual.nullable == expected.nullable, "generated plan changed schema metadata");
    }

    const auto rows = execute(base, fixture.context);
    require(rows.size() == 1, "single-row plan emitted an incorrect number of rows");
    base.schema().validate(rows[0]);
    require(fixture.context.stats().rows_scanned == 1, "single row was not counted exactly once");
}

void test_nonnullable_types_and_ranges() {
    Fixture fixture;
    const rqe::test::GeneratedScanPlan plan{
        generated_schema(),
        512
    };
    const auto rows = execute(plan, fixture.context);

    require(rows.size() == 512, "generated scan returned an incorrect row count");
    for (const auto& row : rows) {
        plan.schema().validate(row);
        const auto integer = std::get<std::int64_t>(row.value(0).storage());
        require(integer >= -1000 && integer <= 1000, "generated integer outside configured range");

        const auto real = std::get<double>(row.value(1).storage());
        require(std::isfinite(real) && real >= -1000.0 && real < 1000.0,
                "generated double outside configured range");
        require(std::holds_alternative<bool>(row.value(2).storage()), "incorrect Boolean storage");

        const auto& text = std::get<rqe::ValueString>(row.value(3).storage());
        require(text.size() <= 16, "generated string is too long");
        for (char character : text) {
            require(character >= 'a' && character <= 'z', "generated string is not lowercase ASCII");
        }
    }
    require(fixture.context.stats().rows_scanned == 512, "incorrect generated row statistics");
}

void test_typed_null_generation() {
    Fixture fixture;
    const rqe::test::GeneratedScanPlan plan{
        generated_schema(true),
        512
    };
    const auto rows = execute(plan, fixture.context);
    std::array<bool, 4> saw_null{};
    std::array<bool, 4> saw_value{};
    for (const auto& row : rows) {
        plan.schema().validate(row);
        for (std::size_t i = 0; i < 4; i++) {
            const auto& value = row.value(i);
            if (value.is_null()) {
                require(std::holds_alternative<std::monostate>(value.storage()), "NULL lost its storage tag");
                saw_null[i] = true;
            } else {
                saw_value[i] = true;
            }
        }
    }
    for (std::size_t i = 0; i < 4; i++) {
        require(saw_null[i] && saw_value[i], "sample must exercise NULL and non-NULL for each type");
    }
}

void test_mixed_nullability() {
    Fixture fixture;
    const rqe::test::GeneratedScanPlan plan{
        rqe::Schema{std::vector<rqe::Column>{
            {"id", rqe::DataType::Int64},
            {"score", rqe::DataType::Double, true},
            {"active", rqe::DataType::Boolean},
            {"name", rqe::DataType::String, true},
        }},
        512
    };
    for (const auto& row : execute(plan, fixture.context)) {
        plan.schema().validate(row);
        require(!row.value(0).is_null() && !row.value(2).is_null(),
                "nullable columns caused a non-nullable column to emit NULL");
    }
}

void test_zero_column_rows() {
    Fixture fixture;
    const rqe::test::GeneratedScanPlan plan{
        rqe::Schema{std::vector<rqe::Column>{}},
        3
    };
    const auto rows = execute(plan, fixture.context);
    require(rows.size() == 3, "zero-column rows were mistaken for end-of-stream");
    for (const auto& row : rows) {
        require(row.column_count() == 0, "empty schema produced nonempty rows");
    }
    require(fixture.context.stats().rows_scanned == 3, "zero-column rows were not counted");
}

void test_same_seed_reproduces_rows() {
    Fixture fixture;
    rqe::ExecutionContext other{
        rqe::ExecutionOptions{
            1048576,
            ".",
            42,
            false
        }
    };
    const auto expected = execute(fixture.plan, fixture.context);
    check_rows(execute(fixture.plan, other), expected);
    check_rows(execute(fixture.plan, fixture.context), expected);
    require(fixture.context.stats().rows_scanned == 64 && other.stats().rows_scanned == 32,
            "execution contexts shared or reset statistics");
}

void test_seed_affects_generated_data() {
    Fixture fixture;
    rqe::ExecutionContext other{
        rqe::ExecutionOptions{
            1048576,
            ".",
            99,
            false
        }
    };
    const auto first = execute(fixture.plan, fixture.context);
    const auto second = execute(fixture.plan, other);
    require(first.size() == second.size(), "seed changed requested row count");
    bool differs = false;
    for (std::size_t i = 0; i < first.size(); i++) {
        for (std::size_t j = 0; j < first[i].column_count(); j++) {
            differs = differs || first[i].value(j).storage() != second[i].value(j).storage();
        }
    }
    require(differs, "fixed test seeds produced identical samples; seed may be ignored");
}

void test_next_before_open() {
    Fixture fixture;
    const auto sentinel = fixture.output;
    require_throws<std::logic_error>([&] {
            (void)fixture.iterator->next(fixture.output);
        },
        "next before open must throw"
    );
    check_row(fixture.output, sentinel);
    require(fixture.context.stats().rows_scanned == 0, "invalid next changed counters");
}

void test_next_after_close() {
    Fixture fixture;
    fixture.iterator->open();
    require(fixture.iterator->next(fixture.output), "missing generated row");
    const auto saved = fixture.output;
    fixture.iterator->close();
    require_throws<std::logic_error>([&] {
            (void)fixture.iterator->next(fixture.output);
        },
        "next after close must throw"
    );
    check_row(fixture.output, saved);
    require(fixture.context.stats().rows_scanned == 1, "next after close changed counters");
}

void test_double_open_preserves_generator_state() {
    Fixture fixture;
    const auto expected = execute(fixture.plan, fixture.context);
    fixture.iterator->open();
    require(fixture.iterator->next(fixture.output), "missing first row");
    require_throws<std::logic_error>([&] {
            fixture.iterator->open();
        },
        "double open must throw"
    );
    require(fixture.iterator->next(fixture.output), "missing second row");
    check_row(fixture.output, expected[1]);
    fixture.iterator->close();
    require(fixture.context.stats().rows_scanned == 34, "double open reset statistics");
}

void test_exhaustion_preserves_output() {
    Fixture fixture;
    fixture.iterator->open();
    for (int i = 0; i < 32; i++) {
        require(fixture.iterator->next(fixture.output), "scan ended too early");
    }
    const auto saved = fixture.output;
    for (int i = 0; i < 3; i++) {
        require(!fixture.iterator->next(fixture.output), "scan emitted excess rows");
        check_row(fixture.output, saved);
    }
    require_throws<std::logic_error>([&] {
            fixture.iterator->open();
        },
        "exhaustion must not implicitly close the iterator"
    );
    require(fixture.context.stats().rows_scanned == 32, "exhaustion changed statistics");
    fixture.iterator->close();
}

void test_close_is_idempotent() {
    Fixture fixture;
    fixture.iterator->close();
    fixture.iterator->close();
    fixture.iterator->open();
    fixture.iterator->close();
    fixture.iterator->close();
    require(fixture.context.stats().rows_scanned == 0, "open/close counted unread rows");
    fixture.iterator->open();
    require(fixture.iterator->next(fixture.output), "close before reading prevented reopening");
    fixture.iterator->close();
}

void test_reopen_after_partial_scan() {
    Fixture fixture;
    const auto expected = execute(fixture.plan, fixture.context);
    fixture.iterator->open();
    for (int i = 0; i < 3; i++) {
        require(fixture.iterator->next(fixture.output), "partial scan ended early");
    }
    fixture.iterator->close();
    fixture.iterator->open();
    for (const auto& row : expected) {
        require(fixture.iterator->next(fixture.output), "reopened scan ended early");
        check_row(fixture.output, row);
    }
    require(!fixture.iterator->next(fixture.output), "reopened scan emitted extra rows");
    fixture.iterator->close();
    require(fixture.context.stats().rows_scanned == 67, "partial reopen reset statistics");
}

void test_reopen_after_exhaustion() {
    Fixture fixture;
    std::vector<rqe::Row> expected;
    fixture.iterator->open();
    while (fixture.iterator->next(fixture.output)) {
        expected.push_back(fixture.output);
    }
    require(expected.size() == 32, "first pass had wrong row count");
    fixture.iterator->close();
    fixture.iterator->open();
    for (const auto& row : expected) {
        require(fixture.iterator->next(fixture.output), "repeated scan ended early");
        check_row(fixture.output, row);
    }
    require(!fixture.iterator->next(fixture.output), "repeated scan emitted extra rows");
    fixture.iterator->close();
    require(fixture.context.stats().rows_scanned == 64, "full reopen reset statistics");
}

void test_interleaved_iterators_are_independent() {
    Fixture fixture;
    const auto expected = execute(fixture.plan, fixture.context);
    auto other = fixture.plan.make_iterator(fixture.context);
    fixture.iterator->open();
    other->open();
    require(fixture.iterator->next(fixture.output), "first iterator missing first row");
    require(fixture.iterator->next(fixture.output), "first iterator missing second row");
    require(other->next(fixture.output), "second iterator missing first row");
    check_row(fixture.output, expected[0]);
    fixture.iterator->close();
    require(other->next(fixture.output), "closing first iterator affected second iterator");
    check_row(fixture.output, expected[1]);
    other->close();
    require(fixture.context.stats().rows_scanned == 36, "shared context missed iterator emissions");
}

void test_schema_ownership_and_iterator_lifetime() {
    Fixture fixture;
    const auto expected = execute(fixture.plan, fixture.context);
    auto iterator = [&] {
        auto schema = generated_schema(true);
        const rqe::test::GeneratedScanPlan plan{
            schema,
            32
        };
        schema = rqe::Schema{std::vector<rqe::Column>{}};
        require(plan.schema().column_count() == 4, "source mutation changed plan schema");
        return plan.make_iterator(fixture.context);
    }();
    iterator->open();
    for (const auto& row : expected) {
        require(iterator->next(fixture.output), "destroying plan lost generated rows");
        check_row(fixture.output, row);
    }
    require(!iterator->next(fixture.output), "destroying plan changed row count");
    iterator->close();
    iterator.reset();
    check_row(fixture.output, expected.back());
}

void test_large_requested_count_is_streamed() {
    Fixture fixture;
    const rqe::test::GeneratedScanPlan plan{
        generated_schema(),
        std::numeric_limits<std::size_t>::max()
    };
    auto iterator = plan.make_iterator(fixture.context);
    iterator->open();
    for (int i = 0; i < 3; i++) {
        require(iterator->next(fixture.output), "large scan ended before its requested prefix");
        plan.schema().validate(fixture.output);
    }
    iterator->close();
    require(fixture.context.stats().rows_scanned == 3, "scan counted rows that were never requested");
}

void test_unrelated_statistics_unchanged() {
    Fixture fixture;
    fixture.context.stats() = rqe::ExecutionStats{
        5,
        7,
        11,
        13,
        17,
        {}
    };
    const auto rows = execute(fixture.plan, fixture.context);
    require(rows.size() == 32, "unexpected row count");
    const auto& stats = fixture.context.stats();
    require(stats.rows_scanned == 37, "scan reset existing row count");
    require(stats.row_comparisons == 7 && stats.key_column_comparisons == 11 &&
            stats.bytes_read == 13 && stats.bytes_written == 17,
            "generation changed unrelated statistics");
}

void test_budget_failure_retry_preserves_sequence() {
    const rqe::test::GeneratedScanPlan plan{generated_schema(), 2};
    rqe::ExecutionContext context{rqe::ExecutionOptions{65536, ".", 42, false}};
    rqe::ExecutionContext reference{rqe::ExecutionOptions{65536, ".", 42, false}};
    auto iterator = plan.make_iterator(context);
    auto expected = plan.make_iterator(reference);
    rqe::Row output{{rqe::Value{7}}};
    const rqe::Row sentinel = output;
    rqe::Row expected_row;
    iterator->open();
    expected->open();
    auto blocker = context.memory().reserve(context.memory().remaining_bytes());
    require_throws<std::bad_alloc>([&] { (void)iterator->next(output); },
                                  "generated scan ignored the memory limit");
    check_row(output, sentinel);
    require(context.stats().rows_scanned == 0, "failed generation changed the row count");
    blocker.reset();
    require(context.memory().used_bytes() == 0, "failed generation leaked storage");
    require(iterator->next(output) && expected->next(expected_row), "retry lost the first row");
    check_row(output, expected_row);
    require(context.memory().used_bytes() > 0, "generated row was not charged");
    const auto& text = std::get<rqe::ValueString>(output.value(3).storage());
    require(text.get_allocator() == rqe::BudgetAllocator<char>{context.memory()},
            "generated string uses the wrong allocator");
    require(iterator->next(output) && expected->next(expected_row), "retry lost the second row");
    check_row(output, expected_row);
    iterator->close();
    expected->close();
    require(context.memory().used_bytes() > 0, "closing scan released retained output");
    output = rqe::Row{};
    require(context.memory().used_bytes() == 0, "generated output leaked its charge");
}

}

int main() {
    return rqe::test::run_tests({
        {"zero rows", test_zero_rows},
        {"single row and schema", test_single_row_and_schema},
        {"non-nullable types and ranges", test_nonnullable_types_and_ranges},
        {"typed NULL generation", test_typed_null_generation},
        {"mixed nullability", test_mixed_nullability},
        {"zero-column rows", test_zero_column_rows},
        {"same seed reproduces rows", test_same_seed_reproduces_rows},
        {"seed affects generated data", test_seed_affects_generated_data},
        {"next before open", test_next_before_open},
        {"next after close", test_next_after_close},
        {"double open preserves generator state", test_double_open_preserves_generator_state},
        {"exhaustion preserves output", test_exhaustion_preserves_output},
        {"close is idempotent", test_close_is_idempotent},
        {"reopen after partial scan", test_reopen_after_partial_scan},
        {"reopen after exhaustion", test_reopen_after_exhaustion},
        {"interleaved iterators are independent", test_interleaved_iterators_are_independent},
        {"schema ownership and iterator lifetime", test_schema_ownership_and_iterator_lifetime},
        {"large requested count is streamed", test_large_requested_count_is_streamed},
        {"unrelated statistics unchanged", test_unrelated_statistics_unchanged},
        {"budget failure retry preserves sequence", test_budget_failure_retry_preserves_sequence},
    });
}
