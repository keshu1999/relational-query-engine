#include "rqe/operator/file_scan.hpp"
#include "common/file_helpers.hpp"
#include "common/run_file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace {
using namespace rqe;
using rqe::test::TemporaryDirectory;
using rqe::test::write_run_fixture;
using rqe::test::require;
using rqe::test::require_throws;
using rqe::test::check_row;
namespace fs = std::filesystem;

Schema schema() { return Schema{{{"id", DataType::Int64}}}; }
std::vector<Row> rows() { return {Row{{Value{3}}}, Row{{Value{1}}}, Row{{Value{2}}}}; }

void test_lifecycle_reopen_and_independent_iterators() {
    TemporaryDirectory directory;
    auto input = TempRunFile::create(directory.path());
    write_run_fixture(input, schema(), rows());
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    auto iterator = [&] {
        FileScanPlan plan{schema(), input.path(), 7};
        require(plan.schema().column_count() == 1, "file scan schema changed");
        auto first = plan.make_iterator(context);
        auto second = plan.make_iterator(context);
        first->open();
        second->open();
        Row a, b;
        require(first->next(a) && first->next(a) && second->next(b), "independent scan ended early");
        check_row(a, Row{{Value{1}}});
        check_row(b, Row{{Value{3}}});
        first->close();
        second->close();
        return plan.make_iterator(context);
    }();
    Row output{{Value{99}}};
    require_throws<std::logic_error>([&] { (void)iterator->next(output); }, "next before open succeeded");
    iterator->close();
    for (int pass = 0; pass < 2; pass++) {
        iterator->open();
        require_throws<std::logic_error>([&] { iterator->open(); }, "duplicate open succeeded");
        for (const auto& expected : rows()) {
            require(iterator->next(output), "scan ended early");
            check_row(output, expected);
        }
        require(!iterator->next(output) && !iterator->next(output), "EOF did not remain false");
        check_row(output, Row{{Value{2}}});
        iterator->close();
        iterator->close();
        require_throws<std::logic_error>([&] { (void)iterator->next(output); }, "next after close succeeded");
    }
    output = Row{};
    require(context.memory().used_bytes() == 0, "file scan retained storage");
    require(context.stats().rows_scanned == 9, "scan counters did not accumulate correctly");
}

void test_limits_and_empty_input() {
    TemporaryDirectory directory;
    auto input = TempRunFile::create(directory.path());
    write_run_fixture(input, schema(), rows());
    for (std::uint64_t limit : {0, 1, 3, 4}) {
        ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
        FileScanPlan plan{schema(), input.path(), 1, limit};
        auto iterator = plan.make_iterator(context);
        iterator->open();
        Row output;
        std::uint64_t count = 0;
        while (iterator->next(output)) {
            count++;
        }
        require(count == (limit < 3 ? limit : 3), "incorrect limited row count");
        require(context.stats().rows_scanned == count, "limited scan over-counted rows");
        iterator->close();
        output = Row{};
        require(context.memory().used_bytes() == 0, "limited scan leaked buffers");
    }
    auto empty = TempRunFile::create(directory.path());
    write_run_fixture(empty, schema(), {});
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    FileScanPlan plan{schema(), empty.path(), 7};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row output{{Value{99}}};
    require(!iterator->next(output), "empty scan produced row");
    check_row(output, Row{{Value{99}}});
    require(context.memory().used_bytes() == 0, "empty scan retained read buffer");
}

void test_limited_scan_does_not_verify_tail() {
    TemporaryDirectory directory;
    auto input = TempRunFile::create(directory.path());
    write_run_fixture(input, schema(), rows());
    {
        std::fstream file{input.path(), std::ios::binary | std::ios::in | std::ios::out};
        file.exceptions(std::ios::failbit | std::ios::badbit);
        file.seekp(-1, std::ios::end);
        // Corrupt the footer total, leaving rows intact.
        file.put(1);
        file.close();
    }
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    for (const auto limit : {std::optional<std::uint64_t>{3}, std::optional<std::uint64_t>{}}) {
        FileScanPlan plan{schema(), input.path(), 1, limit};
        auto iterator = plan.make_iterator(context);
        iterator->open();
        Row output;
        for (int i = 0; i < 3; i++) {
            require(iterator->next(output), "valid prefix lost");
        }
        if (limit) {
            require(!iterator->next(output), "limited scan did not stop");
        } else {
            require_throws<std::invalid_argument>([&] { (void)iterator->next(output); }, "bad footer accepted");
            check_row(output, Row{{Value{2}}});
            require_throws<std::logic_error>([&] { (void)iterator->next(output); }, "failed scan continued");
        }
        iterator->close();
    }
    require(context.memory().used_bytes() == 0, "footer failure leaked memory");
}

void test_failed_open_can_retry_and_plan_defers_io() {
    TemporaryDirectory directory;
    const auto path = directory.path() / "later.run";
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    FileScanPlan plan{schema(), path, 7};
    auto iterator = plan.make_iterator(context);
    require_throws<fs::filesystem_error>([&] { iterator->open(); }, "missing input opened");
    iterator->close();
    auto fixture = TempRunFile::create(directory.path());
    write_run_fixture(fixture, schema(), rows());
    fs::copy_file(fixture.path(), path);
    iterator->open();
    Row output;
    require(iterator->next(output), "failed open prevented later retry");
    iterator.reset();
    output = Row{};
    require(context.memory().used_bytes() == 0, "destruction after early read leaked resources");
}

void test_budget_failure_and_recovery() {
    TemporaryDirectory directory;
    auto input = TempRunFile::create(directory.path());
    write_run_fixture(input, schema(), rows());
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    FileScanPlan plan{schema(), input.path(), 7};
    auto iterator = plan.make_iterator(context);
    auto occupied = context.memory().reserve(context.memory().remaining_bytes());
    require_throws<std::bad_alloc>([&] { iterator->open(); }, "open ignored memory budget");
    occupied.reset();
    iterator->open();
    occupied = context.memory().reserve(context.memory().remaining_bytes());
    Row output{{Value{99}}};
    require_throws<std::bad_alloc>([&] { (void)iterator->next(output); }, "next ignored memory budget");
    check_row(output, Row{{Value{99}}});
    require(context.memory().used_bytes() == occupied.bytes(), "failed next retained buffer");
    require_throws<std::logic_error>([&] { (void)iterator->next(output); }, "failed scan continued");
    occupied.reset();
    iterator->close();
    iterator->open();
    require(iterator->next(output), "scan did not recover after close/open");
    check_row(output, Row{{Value{3}}});
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "scan recovery leaked storage");
}

void test_invalid_arguments_and_counter_overflow() {
    TemporaryDirectory directory;
    require_throws<std::invalid_argument>([&] { FileScanPlan plan{schema(), {}, 7}; }, "empty input accepted");
    require_throws<std::invalid_argument>([&] { FileScanPlan plan{schema(), directory.path(), 0}; },
                                          "zero buffer accepted");
    auto native = directory.path().native();
    native.push_back(fs::path::value_type{});
    require_throws<std::invalid_argument>([&] { FileScanPlan plan{schema(), fs::path{native}, 7}; },
                                          "NUL path accepted");
    auto input = TempRunFile::create(directory.path());
    write_run_fixture(input, schema(), rows());
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    FileScanPlan plan{schema(), input.path(), 7};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    context.stats().rows_scanned = std::numeric_limits<std::uint64_t>::max();
    Row output{{Value{99}}};
    require_throws<std::overflow_error>([&] { (void)iterator->next(output); }, "scan count wrapped");
    check_row(output, Row{{Value{99}}});
    require(context.memory().used_bytes() == 0, "overflow leaked memory");
}

}

int main() {
    return rqe::test::run_tests({
        {"lifecycle, plan lifetime and independent scans", test_lifecycle_reopen_and_independent_iterators},
        {"limits and empty input", test_limits_and_empty_input},
        {"limited prefix versus full footer validation", test_limited_scan_does_not_verify_tail},
        {"deferred open and retry", test_failed_open_can_retry_and_plan_defers_io},
        {"budget failure and recovery", test_budget_failure_and_recovery},
        {"argument validation and count overflow", test_invalid_arguments_and_counter_overflow},
    });
}
