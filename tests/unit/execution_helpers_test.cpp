#include "common/execution_helpers.hpp"
#include "common/test_helpers.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/operator/scan.hpp"

#include <memory>
#include <stdexcept>
#include <vector>

namespace {

using rqe::test::check_rows;
using rqe::test::execute;
using rqe::test::require;
using rqe::test::require_throws;

struct OpenError : std::runtime_error {
    OpenError() : std::runtime_error("open failed") {}
};
struct NextError : std::runtime_error {
    NextError() : std::runtime_error("next failed") {}
};
struct CloseError : std::runtime_error {
    CloseError() : std::runtime_error("close failed") {}
};

// Records cleanup even after execute() destroys its iterator.
struct Probe {
    bool fail_open = false;
    bool fail_next = false;
    bool fail_close = false;
    bool null_iterator = false;
    int opens = 0;
    int nexts = 0;
    int closes = 0;
    int destructions = 0;
    rqe::ExecutionContext* received_context = nullptr;
};

class ProbeIterator final : public rqe::Iterator {
public:
    explicit ProbeIterator(Probe& probe) : probe_(probe) {}
    ~ProbeIterator() override { ++probe_.destructions; }

    void open() override {
        ++probe_.opens;
        if (probe_.fail_open) {
            throw OpenError{};
        }
    }

    bool next(rqe::Row& output) override {
        ++probe_.nexts;
        if (probe_.nexts == 1) {
            output = rqe::Row{std::vector<rqe::Value>{
                rqe::Value{7}
            }};
            return true;
        }
        if (probe_.fail_next) {
            throw NextError{};
        }
        return false;
    }

    void close() override {
        ++probe_.closes;
        if (probe_.fail_close) {
            throw CloseError{};
        }
    }

private:
    Probe& probe_;
};

class ProbePlan final : public rqe::Plan {
public:
    explicit ProbePlan(Probe& probe) : probe_(probe) {}
    const rqe::Schema& schema() const noexcept override {
        return schema_;
    }
    std::unique_ptr<rqe::Iterator> make_iterator(rqe::ExecutionContext& context) const override {
        probe_.received_context = &context;
        if (probe_.null_iterator) {
            return nullptr;
        }
        return std::make_unique<ProbeIterator>(probe_);
    }
private:
    Probe& probe_;
    rqe::Schema schema_{std::vector<rqe::Column>{{"id", rqe::DataType::Int64}}};
};

struct Fixture {
    Probe probe;
    ProbePlan plan{probe};
    rqe::ExecutionContext context{rqe::ExecutionOptions{
        1024,
        ".",
        42,
        false
    }};
};

void test_collects_scan_rows_and_reuses_plan() {
    Fixture fixture;
    const std::vector<rqe::Row> expected{
        rqe::Row{std::vector<rqe::Value>{rqe::Value{3}}},
        rqe::Row{std::vector<rqe::Value>{rqe::Value{1}}},
    };
    const rqe::ScanPlan plan{fixture.plan.schema(), expected};
    check_rows(execute(plan, fixture.context), expected);
    check_rows(execute(plan, fixture.context), expected);
    require(fixture.context.stats().rows_scanned == 4, "execute reset accumulated statistics");
}

void test_empty_scan() {
    Fixture fixture;
    const rqe::ScanPlan plan{fixture.plan.schema(), {}};
    require(execute(plan, fixture.context).empty(), "empty scan produced collected rows");
}

void test_successful_cleanup() {
    Fixture fixture;
    const auto rows = execute(fixture.plan, fixture.context);
    check_rows(rows, {rqe::Row{std::vector<rqe::Value>{rqe::Value{7}}}});
    require(fixture.probe.received_context == &fixture.context, "execute passed the wrong context");
    require(fixture.probe.opens == 1 && fixture.probe.nexts == 2 &&
            fixture.probe.closes == 1 && fixture.probe.destructions == 1,
            "successful execute did not complete the iterator lifecycle exactly once");
}

void test_cleanup_after_open_failure() {
    Fixture fixture;
    fixture.probe.fail_open = true;
    require_throws<OpenError>([&] {
            (void)execute(fixture.plan, fixture.context);
        },
        "open failure was not propagated"
    );
    require(fixture.probe.nexts == 0 && fixture.probe.closes == 1 && fixture.probe.destructions == 1,
            "failed open must be cleaned up without calling next");
}

void test_cleanup_after_next_failure() {
    Fixture fixture;
    fixture.probe.fail_next = true;
    require_throws<NextError>([&] {
            (void)execute(fixture.plan, fixture.context);
        },
        "next failure was not propagated"
    );
    require(fixture.probe.nexts == 2 && fixture.probe.closes == 1 && fixture.probe.destructions == 1,
            "failure after partial output did not close and destroy the iterator");
}

void test_cleanup_preserves_original_exception() {
    Fixture fixture;
    fixture.probe.fail_next = true;
    fixture.probe.fail_close = true;
    require_throws<NextError>([&] {
            (void)execute(fixture.plan, fixture.context);
        },
        "cleanup exception replaced the original next exception"
    );
    require(fixture.probe.closes == 1 && fixture.probe.destructions == 1,
            "throwing cleanup did not destroy the iterator");
}

void test_close_failure_propagates_after_success() {
    Fixture fixture;
    fixture.probe.fail_close = true;
    require_throws<CloseError>([&] {
            (void)execute(fixture.plan, fixture.context);
        },
        "close failure after successful collection was swallowed"
    );
    require(fixture.probe.closes == 1 && fixture.probe.destructions == 1,
            "close failure caused a repeated close or lost destruction");
}

void test_null_iterator_rejected() {
    Fixture fixture;
    fixture.probe.null_iterator = true;
    require_throws<std::logic_error>([&] {
            (void)execute(fixture.plan, fixture.context);
        },
        "null iterator must be rejected"
    );
}

}

int main() {
    return rqe::test::run_tests({
        {"collects scan rows and reuses plan", test_collects_scan_rows_and_reuses_plan},
        {"empty scan", test_empty_scan},
        {"successful cleanup", test_successful_cleanup},
        {"cleanup after open failure", test_cleanup_after_open_failure},
        {"cleanup after next failure", test_cleanup_after_next_failure},
        {"cleanup preserves original exception", test_cleanup_preserves_original_exception},
        {"close failure propagates after success", test_close_failure_propagates_after_success},
        {"null iterator rejected", test_null_iterator_rejected},
    });
}
