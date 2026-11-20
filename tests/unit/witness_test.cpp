#include "rqe/operator/witness.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_context.hpp"
#include "common/test_helpers.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace rqe;
using rqe::test::require;
using rqe::test::require_throws;
using rqe::test::require_throws_with;
using rqe::test::check_row;

std::unique_ptr<Plan> make_scan() {
    return std::make_unique<ScanPlan>(Schema{{{"id", DataType::Int64}}},
                                      std::vector<Row>{Row{{Value{2}}}, Row{{Value{1}}}});
}

void test_pipeline_and_reopen() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    auto state = std::make_shared<WitnessState>();
    auto input = std::make_unique<WitnessPlan>(make_scan(), state, WitnessRole::Input);
    auto sort = std::make_unique<SortPlan>(std::move(input), SortKey{KeyColumn{0}});
    WitnessPlan output{std::move(sort), state, WitnessRole::Output, SortKey{KeyColumn{0}}, true};
    auto iterator = output.make_iterator(context);
    Row row{{Value{9}}};
    require_throws<std::logic_error>([&] { (void)iterator->next(row); }, "next before open succeeded");
    for (int pass = 0; pass < 2; pass++) {
        iterator->open();
        require_throws<std::logic_error>([&] { iterator->open(); }, "double open succeeded");
        for (int value : {1, 2}) {
            require(iterator->next(row), "pipeline ended early");
            require(std::get<std::int64_t>(row.value(0).storage()) == value, "pipeline changed rows");
        }
        const auto saved = row;
        require(!iterator->next(row) && !iterator->next(row), "pipeline emitted extra rows");
        check_row(row, saved);
        iterator->close();
        iterator->close();
    }
    row = Row{};
    require(context.memory().used_bytes() == 0, "witness pipeline leaked row storage");
    require(context.stats().rows_scanned == 4, "reopen reset or duplicated scan statistics");
    require(context.stats().row_comparisons == 2, "witness comparisons changed sort statistics");
}

void test_order_violation_preserves_output_and_requires_close() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    WitnessPlan plan{make_scan(), std::make_shared<WitnessState>(), WitnessRole::Output,
                     SortKey{KeyColumn{0}}};
    auto iterator = plan.make_iterator(context);
    Row row{{Value{9}}};
    iterator->open();
    require(iterator->next(row), "first row missing");
    const Row expected{{Value{2}}};
    require_throws_with<std::runtime_error>([&] { (void)iterator->next(row); }, "out-of-order", "out-of-order row accepted");
    check_row(row, expected);
    require_throws<std::logic_error>([&] { (void)iterator->next(row); }, "failed witness continued");
    iterator->close();
    row = Row{};
    require(context.memory().used_bytes() == 0, "failed order check leaked memory");
    iterator->open();
    require(iterator->next(row), "witness could not reopen after failure");
    iterator->close();
}

void test_compound_descending_and_null_order() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    const Schema schema{{{"a", DataType::Int64, true}, {"b", DataType::Int64}}};
    const std::vector<Row> rows{Row{{Value::null(DataType::Int64), Value{3}}},
                                Row{{Value{2}, Value{3}}}, Row{{Value{2}, Value{1}}},
                                Row{{Value{1}, Value{9}}}};
    auto child = std::make_unique<ScanPlan>(schema, rows);
    WitnessPlan plan{std::move(child), std::make_shared<WitnessState>(), WitnessRole::Output,
        SortKey{KeyColumn{0, SortDirection::Descending, NullOrder::First},
                KeyColumn{1, SortDirection::Descending}}};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row output;
    for (const auto& expected : rows) {
        require(iterator->next(output), "ordered compound input ended early");
        check_row(output, expected);
    }
    require(!iterator->next(output), "ordered compound input emitted extra rows");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "ordered witness retained memory after close");
    require(context.stats().row_comparisons == 0 && context.stats().key_column_comparisons == 0,
            "witness comparisons polluted execution statistics");
}

void test_retained_copy_failure_preserves_output() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    auto child = std::make_unique<ScanPlan>(Schema{{{"id", DataType::Int64}}},
                                           std::vector<Row>{Row{{Value{1}}}, Row{{Value{2}}}});
    WitnessPlan plan{std::move(child), std::make_shared<WitnessState>(), WitnessRole::Output,
                     SortKey{KeyColumn{0}}};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    std::size_t row_charge = 0;
    {
        const auto calibration = Row{{Value{1}}}.clone(context.memory());
        row_charge = context.memory().used_bytes();
    }
    Row output{{Value{9}}};
    // The child row fits, but the first retained copy does not.
    auto occupied = context.memory().reserve(context.memory().remaining_bytes() - row_charge);
    require_throws<std::bad_alloc>([&] { (void)iterator->next(output); }, "retained copy ignored budget");
    check_row(output, Row{{Value{9}}});
    require_throws<std::logic_error>([&] { (void)iterator->next(output); }, "failed witness continued");
    occupied.reset();
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "failed retained copy leaked memory");
}

std::size_t measured_row_charge(const Row& row) {
    MemoryBudget budget{65536};
    const auto copy = row.clone(budget);
    return budget.used_bytes();
}

void test_order_witness_memory_boundaries() {
    const Row expected{{Value{std::string(4096, 'x')}}};
    const auto row_charge = measured_row_charge(expected);
    // The previous row, the caller's output and the next child row coexist.
    // After comparison, the previous row must be freed before the new one is retained.
    const auto exact_fit = 3 * row_charge;
    for (const auto limit : {exact_fit - 1, exact_fit, exact_fit + 1}) {
        ExecutionContext context{ExecutionOptions{limit, ".", 42, false}};
        auto scan = std::make_unique<ScanPlan>(Schema{{{"text", DataType::String}}},
                                             std::vector<Row>{expected, expected});
        auto state = std::make_shared<WitnessState>();
        auto input = std::make_unique<WitnessPlan>(std::move(scan), state, WitnessRole::Input);
        WitnessPlan plan{std::move(input), state, WitnessRole::Output, SortKey{KeyColumn{0}}, true};
        auto iterator = plan.make_iterator(context);
        iterator->open();
        Row output;
        require(iterator->next(output), "first boundary row missing");
        if (limit < exact_fit) {
            require_throws<std::bad_alloc>([&] { (void)iterator->next(output); },
                                          "below-fit execution exceeded its budget");
            check_row(output, expected);
            require_throws<std::logic_error>([&] { (void)iterator->next(output); },
                                             "failed boundary execution continued");
        } else {
            require(iterator->next(output), "exact/above-fit execution rejected a row");
            check_row(output, expected);
            require(!iterator->next(output), "boundary execution did not finish verification");
            require(context.memory().peak_bytes() == exact_fit, "unexpected witness peak memory");
        }
        require(context.memory().peak_bytes() <= limit, "witness exceeded memory limit");
        require(context.memory().used_bytes() == row_charge, "witness retained a row after EOF/failure");
        iterator->close();
        output = Row{};
        require(context.memory().used_bytes() == 0, "boundary execution leaked row storage");
    }
}

void test_long_string_clone_failure_and_destructor_cleanup() {
    const Row expected{{Value{std::string(4096, 'x')}}};
    const auto row_charge = measured_row_charge(expected);
    const auto array_charge = measured_row_charge(Row{{Value{""}}});
    require(row_charge > array_charge, "long string must allocate outside its value array");
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    auto state = std::make_shared<WitnessState>();
    auto scan = std::make_unique<ScanPlan>(Schema{{{"text", DataType::String}}},
                                         std::vector<Row>{expected});
    auto input = std::make_unique<WitnessPlan>(std::move(scan), state, WitnessRole::Input);
    WitnessPlan plan{std::move(input), state, WitnessRole::Output, SortKey{KeyColumn{0}}, true};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    // The child row and retained Value array fit, but the retained string buffer does not.
    auto occupied = context.memory().reserve(
        context.memory().remaining_bytes() - row_charge - array_charge);
    Row output{{Value{"sentinel"}}};
    require_throws<std::bad_alloc>([&] { (void)iterator->next(output); },
                                  "retained long string ignored budget");
    check_row(output, Row{{Value{"sentinel"}}});
    require(context.memory().used_bytes() == occupied.bytes(), "partial clone leaked storage");
    require_throws<std::logic_error>([&] { (void)iterator->next(output); },
                                     "failed string clone allowed execution to continue");
    iterator.reset();
    occupied.reset();
    require(context.memory().used_bytes() == 0, "destruction after failure leaked storage");

    // Reuse the same plan/state after destruction, then destroy an open iterator.
    iterator = plan.make_iterator(context);
    iterator->open();
    require(iterator->next(output), "state was not released after failed iterator destruction");
    check_row(output, expected);
    iterator.reset();
    require(context.memory().used_bytes() == row_charge, "early destruction retained witness row");
    output = Row{};
    require(context.memory().used_bytes() == 0, "caller row release leaked storage");

    iterator = plan.make_iterator(context);
    iterator->open();
    require(iterator->next(output), "reused witness lost singleton row");
    require(!iterator->next(output), "reused witness did not complete verification");
    require(context.memory().used_bytes() == row_charge, "EOF retained witness row");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "completed string witness leaked storage");
}

void test_role_exclusion_and_independent_states() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    auto state = std::make_shared<WitnessState>();
    WitnessPlan first{make_scan(), state, WitnessRole::Input};
    WitnessPlan other_role{make_scan(), state, WitnessRole::Output};
    WitnessPlan independent{make_scan(), std::make_shared<WitnessState>(), WitnessRole::Input};
    auto a = first.make_iterator(context);
    auto b = first.make_iterator(context);
    auto c = other_role.make_iterator(context);
    auto d = independent.make_iterator(context);
    a->open();
    require_throws<std::logic_error>([&] { b->open(); }, "duplicate role was allowed");
    require_throws<std::logic_error>([&] { c->open(); }, "output paired with an already-open input");
    d->open();
    a.reset();
    c->open();
    require_throws<std::logic_error>([&] { b->open(); }, "unrelated input joined an active output session");
    c->close();
    b->open();
    b->close();
    d->close();
}

void test_validation_and_plan_lifetime() {
    auto state = std::make_shared<WitnessState>();
    require_throws<std::invalid_argument>([&] { WitnessPlan plan{nullptr, state, WitnessRole::Input}; },
                                          "null child accepted");
    require_throws<std::invalid_argument>([] { WitnessPlan plan{make_scan(), nullptr, WitnessRole::Input}; },
                                          "null state accepted");
    require_throws<std::invalid_argument>([&] { WitnessPlan plan{make_scan(), state, static_cast<WitnessRole>(9)}; },
                                          "invalid role accepted");
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    auto iterator = [&] {
        WitnessPlan plan{make_scan(), state, WitnessRole::Input};
        require(plan.schema().column_count() == 1, "witness changed schema");
        return plan.make_iterator(context);
    }();
    state.reset();
    iterator->open();
    Row row;
    require(iterator->next(row), "iterator did not retain its state and child");
    require(std::get<std::int64_t>(row.value(0).storage()) == 2, "pass-through changed row");
    iterator->close();
}

struct Probe {
    bool fail_open = false;
    bool fail_next = false;
    bool fail_close = false;
    int closes = 0;
};

class ProbeIterator final : public Iterator {
public:
    explicit ProbeIterator(Probe& probe) : probe_(probe) {}
    void open() override {
        if (probe_.fail_open) {
            throw std::runtime_error("open failed");
        }
    }
    bool next(Row&) override {
        if (probe_.fail_next) {
            throw std::runtime_error("next failed");
        }
        return false;
    }
    void close() override {
        probe_.closes++;
        if (probe_.fail_close) {
            throw std::runtime_error("close failed");
        }
    }
private:
    Probe& probe_;
};

class ProbePlan final : public Plan {
public:
    explicit ProbePlan(Probe& probe) : probe_(probe) {}
    const Schema& schema() const noexcept override { return schema_; }
    std::unique_ptr<Iterator> make_iterator(ExecutionContext&) const override {
        return std::make_unique<ProbeIterator>(probe_);
    }
private:
    Probe& probe_;
    Schema schema_{std::vector<Column>{}};
};

void test_child_failures_release_role() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    auto state = std::make_shared<WitnessState>();
    Probe probe;
    WitnessPlan plan{std::make_unique<ProbePlan>(probe), state, WitnessRole::Input};
    auto first = plan.make_iterator(context);
    auto second = plan.make_iterator(context);
    probe.fail_open = true;
    probe.fail_close = true;
    try {
        first->open();
        throw std::logic_error("open should fail");
    } catch (const std::runtime_error& error) {
        require(std::string{error.what()} == "open failed", "cleanup replaced open failure");
    }
    require(probe.closes == 1, "failed open did not close child");
    probe.fail_open = false;
    second->open();
    probe.fail_next = true;
    Row row;
    require_throws<std::runtime_error>([&] { (void)second->next(row); }, "child next failure lost");
    require_throws<std::runtime_error>([&] { second->close(); }, "child close failure lost");
    probe.fail_next = false;
    probe.fail_close = false;
    first->open();
    first->close();
}

void test_failed_input_open_releases_session_claim() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    auto state = std::make_shared<WitnessState>();
    Probe probe;
    probe.fail_open = true;
    auto input = std::make_unique<WitnessPlan>(std::make_unique<ProbePlan>(probe), state, WitnessRole::Input);
    WitnessPlan output{std::move(input), state, WitnessRole::Output};
    auto outer = output.make_iterator(context);
    require_throws<std::runtime_error>([&] { outer->open(); }, "child open failure lost");
    probe.fail_open = false;
    outer->open();
    outer->close();
    outer->open();
    outer->close();
}

enum class Corruption { Drop, Duplicate, ReplaceWithExisting, Alter, Reorder, Partial, AlterZero, AlterNaN };

class CorruptIterator final : public Iterator {
public:
    CorruptIterator(std::unique_ptr<Iterator> child, Corruption corruption)
        : child_(std::move(child)), corruption_(corruption) {}
    void open() override {
        rows_.clear();
        position_ = 0;
        child_->open();
        Row row;
        if (corruption_ == Corruption::Partial) {
            if (child_->next(row)) {
                rows_.push_back(std::move(row));
            }
        } else {
            while (child_->next(row)) {
                rows_.push_back(std::move(row));
            }
        }
        child_->close();
        if (corruption_ == Corruption::Drop) {
            rows_.pop_back();
        }
        if (corruption_ == Corruption::Duplicate) {
            rows_.push_back(rows_.front());
        }
        if (corruption_ == Corruption::Alter) {
            rows_.front() = Row{{Value{99}}};
        }
        if (corruption_ == Corruption::AlterZero) {
            rows_.front() = Row{{Value{0.0}}};
        }
        if (corruption_ == Corruption::ReplaceWithExisting) {
            rows_.back() = rows_.front();
        }
        if (corruption_ == Corruption::AlterNaN) {
            rows_.front() = Row{{Value{std::bit_cast<double>(std::uint64_t{0x7ff8000000000002ULL})}}};
        }
        if (corruption_ == Corruption::Reorder) {
            std::swap(rows_[0], rows_[1]);
        }
    }
    bool next(Row& output) override {
        if (position_ == rows_.size()) {
            return false;
        }
        output = std::move(rows_[position_]);
        position_++;
        return true;
    }
    void close() override {
        child_->close();
        rows_.clear();
    }
private:
    std::unique_ptr<Iterator> child_;
    Corruption corruption_;
    std::vector<Row> rows_;
    std::size_t position_ = 0;
};

class CorruptPlan final : public Plan {
public:
    CorruptPlan(std::unique_ptr<Plan> child, Corruption corruption)
        : child_(std::move(child)), corruption_(corruption) {}
    const Schema& schema() const noexcept override { return child_->schema(); }
    std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override {
        return std::make_unique<CorruptIterator>(child_->make_iterator(context), corruption_);
    }
private:
    std::unique_ptr<Plan> child_;
    Corruption corruption_;
};

void test_multiset_corruption_and_reorder() {
    for (auto corruption : {Corruption::Drop, Corruption::Duplicate, Corruption::Alter,
                            Corruption::Reorder, Corruption::Partial}) {
        ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
        auto state = std::make_shared<WitnessState>();
        auto input = std::make_unique<WitnessPlan>(make_scan(), state, WitnessRole::Input);
        auto corrupt = std::make_unique<CorruptPlan>(std::move(input), corruption);
        WitnessPlan output{std::move(corrupt), state, WitnessRole::Output, std::nullopt, true};
        auto iterator = output.make_iterator(context);
        for (int pass = 0; pass < 2; pass++) {
            iterator->open();
            Row row;
            if (corruption == Corruption::Reorder) {
                require(iterator->next(row) && std::get<std::int64_t>(row.value(0).storage()) == 1,
                        "reordered first row missing");
                require(iterator->next(row) && std::get<std::int64_t>(row.value(0).storage()) == 2,
                        "reordered second row missing");
                require(!iterator->next(row), "reordered multiset did not complete");
            } else {
                const char* reason = corruption == Corruption::Partial ? "normal EOF" : "multiset verification";
                require_throws_with<std::runtime_error>([&] { while (iterator->next(row)) {} }, reason,
                                                        "corrupt or incomplete input passed verification");
                require_throws<std::logic_error>([&] { (void)iterator->next(row); },
                                                 "failed verification continued");
            }
            iterator->close();
        }
        require(context.memory().used_bytes() == 0, "verification leaked budgeted rows");
    }
}

void test_multiset_detects_count_preserving_replacement() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    auto state = std::make_shared<WitnessState>();
    auto input = std::make_unique<WitnessPlan>(make_scan(), state, WitnessRole::Input);
    auto corrupt = std::make_unique<CorruptPlan>(std::move(input), Corruption::ReplaceWithExisting);
    WitnessPlan plan{std::move(corrupt), state, WitnessRole::Output, SortKey{KeyColumn{0}}, true};
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row output;
    // Input [2, 1] becomes [2, 2]: ordered, same count, every value is from input.
    for (int i = 0; i < 2; i++) {
        require(iterator->next(output), "replacement changed output count");
        check_row(output, Row{{Value{2}}});
    }
    require_throws_with<std::runtime_error>([&] { (void)iterator->next(output); }, "multiset verification",
                                           "count-preserving replacement escaped multiset verification");
    require_throws<std::logic_error>([&] { (void)iterator->next(output); },
                                     "failed replacement verification continued");
    iterator->close();
    output = Row{};
    require(context.memory().used_bytes() == 0, "replacement verification leaked rows");
}

void test_multiset_requires_completed_input() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    auto state = std::make_shared<WitnessState>();
    WitnessPlan output{make_scan(), state, WitnessRole::Output, std::nullopt, true};
    auto iterator = output.make_iterator(context);
    iterator->open();
    Row row;
    require_throws_with<std::runtime_error>([&] { while (iterator->next(row)) {} }, "normal EOF",
                                           "missing input witness passed verification");
    iterator->close();
}

void test_multiset_empty_and_binary_values() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    for (bool empty : {false, true}) {
        auto state = std::make_shared<WitnessState>();
        std::vector<Row> rows;
        if (!empty) {
            rows.push_back(Row{{Value{std::string{"a\0b", 3}}, Value::null(DataType::Double)}});
            rows.push_back(Row{{Value{std::string{"a\0b", 3}}, Value::null(DataType::Double)}});
            rows.push_back(Row{{Value{""}, Value{-0.0}}});
        }
        const Schema schema{{{"text", DataType::String}, {"number", DataType::Double, true}}};
        auto scan = std::make_unique<ScanPlan>(schema, rows);
        auto input = std::make_unique<WitnessPlan>(std::move(scan), state, WitnessRole::Input);
        WitnessPlan output{std::move(input), state, WitnessRole::Output, std::nullopt, true};
        auto iterator = output.make_iterator(context);
        iterator->open();
        Row row;
        for (const auto& expected : rows) {
            require(iterator->next(row), "valid multiset ended early");
            check_row(row, expected);
        }
        require(!iterator->next(row) && !iterator->next(row), "valid multiset did not complete");
        iterator->close();
    }
    require(context.memory().used_bytes() == 0, "binary value verification leaked storage");
}

void test_multiset_early_close_reopen() {
    ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
    auto state = std::make_shared<WitnessState>();
    auto input = std::make_unique<WitnessPlan>(make_scan(), state, WitnessRole::Input);
    auto sort = std::make_unique<SortPlan>(std::move(input), SortKey{KeyColumn{0}});
    WitnessPlan output{std::move(sort), state, WitnessRole::Output, SortKey{KeyColumn{0}}, true};
    auto iterator = output.make_iterator(context);
    Row row;
    iterator->open();
    require(iterator->next(row), "first execution ended early");
    iterator->close();
    row = Row{};
    require(context.memory().used_bytes() == 0, "early close retained verification or sort storage");
    iterator->open();
    require(iterator->next(row) && std::get<std::int64_t>(row.value(0).storage()) == 1,
            "reopened execution lost first row");
    require(iterator->next(row) && std::get<std::int64_t>(row.value(0).storage()) == 2,
            "reopened execution lost second row");
    require(!iterator->next(row), "reopened execution failed verification");
    iterator->close();
    row = Row{};
    require(context.memory().used_bytes() == 0, "reopened execution leaked storage");
}

void test_multiset_detects_floating_bit_changes() {
    for (auto corruption : {Corruption::AlterZero, Corruption::AlterNaN}) {
        ExecutionContext context{ExecutionOptions{65536, ".", 42, false}};
        auto state = std::make_shared<WitnessState>();
        const double value = corruption == Corruption::AlterZero
            ? -0.0 : std::bit_cast<double>(std::uint64_t{0x7ff8000000000001ULL});
        auto scan = std::make_unique<ScanPlan>(Schema{{{"value", DataType::Double}}},
                                                std::vector<Row>{Row{{Value{value}}}});
        auto input = std::make_unique<WitnessPlan>(std::move(scan), state, WitnessRole::Input);
        auto changed = std::make_unique<CorruptPlan>(std::move(input), corruption);
        WitnessPlan output{std::move(changed), state, WitnessRole::Output, std::nullopt, true};
        auto iterator = output.make_iterator(context);
        iterator->open();
        Row row;
        require(iterator->next(row), "modified floating row missing");
        require_throws_with<std::runtime_error>([&] { (void)iterator->next(row); }, "multiset verification",
                                               "floating representation change went undetected");
        iterator->close();
    }
}
}

int main() {
    return rqe::test::run_tests({
        {"pipeline and reopen", test_pipeline_and_reopen},
        {"order violation and failure state", test_order_violation_preserves_output_and_requires_close},
        {"compound descending and NULL order", test_compound_descending_and_null_order},
        {"retained copy failure", test_retained_copy_failure_preserves_output},
        {"order witness memory boundaries", test_order_witness_memory_boundaries},
        {"long string clone failure and destructor cleanup", test_long_string_clone_failure_and_destructor_cleanup},
        {"role exclusion and independent states", test_role_exclusion_and_independent_states},
        {"validation and plan lifetime", test_validation_and_plan_lifetime},
        {"child failures release role", test_child_failures_release_role},
        {"failed input open releases session claim", test_failed_input_open_releases_session_claim},
        {"multiset corruption and reorder", test_multiset_corruption_and_reorder},
        {"multiset count-preserving replacement", test_multiset_detects_count_preserving_replacement},
        {"multiset requires completed input", test_multiset_requires_completed_input},
        {"multiset empty and binary values", test_multiset_empty_and_binary_values},
        {"multiset early close and reopen", test_multiset_early_close_reopen},
        {"multiset detects floating bit changes", test_multiset_detects_floating_bit_changes},
    });
}
