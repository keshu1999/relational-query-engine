#include "rqe/storage/result_writer.hpp"
#include "rqe/operator/file_scan.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/operator/witness.hpp"
#include "common/file_helpers.hpp"
#include "common/interrupting_plan.hpp"
#include "common/run_file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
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

std::size_t entries(const fs::path& directory) {
    return static_cast<std::size_t>(std::distance(fs::directory_iterator{directory}, fs::directory_iterator{}));
}

void test_witnessed_file_pipeline_and_persistent_result() {
    TemporaryDirectory directory;
    const auto destination = directory.path() / "result.run";
    const Schema columns{{{"id", DataType::Int64}, {"label", DataType::String}}};
    const std::vector<Row> original{Row{{Value{2}, Value{"first"}}}, Row{{Value{1}, Value{"one"}}},
                                     Row{{Value{2}, Value{"second"}}}};
    {
        auto input = TempRunFile::create(directory.path());
        write_run_fixture(input, columns, original);
        ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
        auto state = std::make_shared<WitnessState>();
        const SortKey key{KeyColumn{0}};
        auto scan = std::make_unique<FileScanPlan>(columns, input.path(), 7);
        auto before = std::make_unique<WitnessPlan>(std::move(scan), state, WitnessRole::Input);
        auto sort = std::make_unique<SortPlan>(std::move(before), key);
        WitnessPlan after{std::move(sort), state, WitnessRole::Output, key, true};
        const auto info = write_result(after, destination, context, 7);
        require(info.row_count == 3 && info.file_bytes == fs::file_size(destination), "incorrect result totals");
        require(context.stats().rows_scanned == 3, "file input count incorrect");
        require(context.stats().bytes_read == fs::file_size(input.path()) &&
                context.stats().bytes_written == info.file_bytes, "pipeline I/O counters incorrect");
        require(context.memory().used_bytes() == 0, "completed pipeline retained memory");
        require(entries(directory.path()) == 2, "publication left staging files");
    }
    require(entries(directory.path()) == 1 && fs::exists(destination), "result did not outlive temporary owners");
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    RunReader reader{destination, columns, context, 3};
    Row output;
    for (const auto index : {1, 0, 2}) {
        require(reader.next(output), "persisted result ended early");
        check_row(output, original[index]);
    }
    require(!reader.next(output), "persisted result has extra rows");
}

enum class Failure { None, Open, Next, Close, InvalidRow, NullIterator };

struct Probe {
    Failure failure = Failure::None;
    fs::path destination;
    int closes = 0;
    std::function<void()> at_eof;
};

class ProbeIterator final : public Iterator {
public:
    explicit ProbeIterator(Probe& probe) : probe_(probe) {}
    void open() override {
        require(!fs::exists(probe_.destination), "result visible before child open");
        if (probe_.failure == Failure::Open) {
            throw std::runtime_error("open failed");
        }
    }
    bool next(Row& output) override {
        require(!fs::exists(probe_.destination), "result visible before normal EOF");
        if (!emitted_) {
            output = probe_.failure == Failure::InvalidRow ? Row{{Value{true}}} : Row{{Value{7}}};
            emitted_ = true;
            return true;
        }
        if (probe_.failure == Failure::Next) {
            throw std::runtime_error("next failed");
        }
        if (probe_.at_eof) {
            probe_.at_eof();
        }
        return false;
    }
    void close() override {
        probe_.closes++;
        if (probe_.failure == Failure::Close) {
            throw std::runtime_error("close failed");
        }
    }
private:
    Probe& probe_;
    bool emitted_ = false;
};

class ProbePlan final : public Plan {
public:
    explicit ProbePlan(Probe& probe) : probe_(probe) {}
    const Schema& schema() const noexcept override { return schema_; }
    std::unique_ptr<Iterator> make_iterator(ExecutionContext&) const override {
        if (probe_.failure == Failure::NullIterator) {
            return nullptr;
        }
        return std::make_unique<ProbeIterator>(probe_);
    }
private:
    Probe& probe_;
    Schema schema_{::schema()};
};

void test_publication_after_complete_execution() {
    TemporaryDirectory directory;
    Probe probe{Failure::None, directory.path() / "result.run", 0, {}};
    ProbePlan plan{probe};
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    const auto info = write_result(plan, probe.destination, context, 1);
    require(info.row_count == 1 && probe.closes == 1 && fs::exists(probe.destination), "publication incomplete");
    require(entries(directory.path()) == 1 && context.memory().used_bytes() == 0, "publication leaked resources");
}

void test_child_failures_never_publish_and_cleanup_staging() {
    for (const auto failure : {Failure::Open, Failure::Next, Failure::Close, Failure::InvalidRow,
                               Failure::NullIterator}) {
        TemporaryDirectory directory;
        Probe probe{failure, directory.path() / "result.run", 0, {}};
        ProbePlan plan{probe};
        ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
        require_throws<std::exception>([&] { (void)write_result(plan, probe.destination, context, 1); },
                                       "child failure was lost");
        require(!fs::exists(probe.destination) && fs::is_empty(directory.path()), "failure published or leaked file");
        require(context.memory().used_bytes() == 0, "child failure retained memory");
        if (failure != Failure::NullIterator) {
            require(probe.closes > 0, "failure did not close child");
        }
    }
}

void test_existing_destinations_and_publication_race() {
    TemporaryDirectory directory;
    const auto destination = directory.path() / "result.run";
    ScanPlan plan{schema(), {Row{{Value{1}}}}};
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    {
        std::ofstream file{destination};
        file << "preserve me";
    }
    require_throws<fs::filesystem_error>([&] { (void)write_result(plan, destination, context, 7); },
                                        "existing result was overwritten");
    {
        std::ifstream file{destination};
        std::string text;
        std::getline(file, text);
        require(text == "preserve me", "existing result changed");
    }
    require(context.stats().rows_scanned == 0, "existing destination was rejected too late");
    require_throws<fs::filesystem_error>([&] { (void)write_result(plan, directory.path(), context, 7); },
                                        "existing directory was replaced");
    fs::remove(destination);
    Probe probe{Failure::None, destination, 0, [&] {
        std::ofstream file{destination};
        file << "created during execution";
    }};
    ProbePlan raced{probe};
    require_throws<fs::filesystem_error>([&] { (void)write_result(raced, destination, context, 7); },
                                        "publication replaced a newly created destination");
    std::ifstream file{destination};
    std::string text;
    std::getline(file, text);
    require(text == "created during execution", "publication race destroyed competing output");
    require(entries(directory.path()) == 1 && context.memory().used_bytes() == 0, "publication failure leaked staging");
}

void test_empty_result_and_budget_failure() {
    TemporaryDirectory directory;
    const auto destination = directory.path() / "empty.run";
    ScanPlan empty{schema(), {}};
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    auto occupied = context.memory().reserve(context.memory().remaining_bytes());
    require_throws<std::bad_alloc>([&] { (void)write_result(empty, destination, context, 7); },
                                  "result buffer ignored budget");
    require(fs::is_empty(directory.path()), "allocation failure leaked staging");
    occupied.reset();
    require(write_result(empty, destination, context, 7).row_count == 0, "empty result has rows");
    RunReader reader{destination, schema(), context, 1};
    Row output{{Value{99}}};
    require(!reader.next(output), "empty result emitted row");
    check_row(output, Row{{Value{99}}});
}

void test_witness_failure_is_not_published() {
    TemporaryDirectory directory;
    const auto destination = directory.path() / "bad.run";
    auto child = std::make_unique<ScanPlan>(schema(), std::vector<Row>{Row{{Value{2}}}, Row{{Value{1}}}});
    WitnessPlan plan{std::move(child), std::make_shared<WitnessState>(), WitnessRole::Output, SortKey{KeyColumn{0}}};
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    require_throws<std::runtime_error>([&] { (void)write_result(plan, destination, context, 1); },
                                       "witness failure was ignored");
    require(fs::is_empty(directory.path()) && context.memory().used_bytes() == 0,
            "failed verification published output or leaked storage");
}

void test_invalid_paths() {
    TemporaryDirectory directory;
    ScanPlan plan{schema(), {}};
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    for (const fs::path& path : {fs::path{}, fs::path{"."}, fs::path{".."}}) {
        require_throws<std::invalid_argument>([&] { (void)write_result(plan, path, context, 7); }, "invalid path accepted");
    }
    auto native = directory.path().native();
    native.push_back(fs::path::value_type{});
    require_throws<std::invalid_argument>([&] { (void)write_result(plan, fs::path{native}, context, 7); },
                                          "NUL output path accepted");
    require_throws<fs::filesystem_error>([&] {
        (void)write_result(plan, directory.path() / "missing" / "out.run", context, 7);
    }, "missing result parent accepted");
    require_throws<std::invalid_argument>([&] { (void)write_result(plan, directory.path() / "out.run", context, 0); },
                                          "zero output buffer accepted");
    require(fs::is_empty(directory.path()), "invalid arguments created files");
}

// An interrupt that comes as the rows end stops the result before it is published, with nothing left behind.
void test_interrupt_at_the_end_publishes_nothing() {
    TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    const std::vector<Row> rows{Row{{Value{1}}}, Row{{Value{2}}}};
    const rqe::test::InterruptingPlan plan{std::make_unique<ScanPlan>(schema(), rows), rows.size()};
    require_throws<Interrupted>([&] { (void)write_result(plan, directory.path() / "out.run", context, 7); },
                                "a result was published after an interrupt at its end");
    clear_interrupt();
    require(fs::is_empty(directory.path()) && context.memory().used_bytes() == 0, "an interrupted result left a file or kept memory");
}

#if defined(__unix__) || defined(__APPLE__)
void test_dangling_symlink_is_not_replaced() {
    TemporaryDirectory directory;
    const auto destination = directory.path() / "link.run";
    fs::create_symlink("absent-target", destination);
    ScanPlan plan{schema(), {}};
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    require_throws<fs::filesystem_error>([&] { (void)write_result(plan, destination, context, 7); },
                                        "dangling link was replaced");
    require(fs::is_symlink(destination) && fs::read_symlink(destination) == "absent-target",
            "dangling link changed");
    require(entries(directory.path()) == 1, "failed publication leaked staging");
}
#endif

}

int main() {
    return rqe::test::run_tests({
        {"witnessed file pipeline and persistent output", test_witnessed_file_pipeline_and_persistent_result},
        {"publish only after complete execution", test_publication_after_complete_execution},
        {"child failures clean staging", test_child_failures_never_publish_and_cleanup_staging},
        {"existing destinations and publication race", test_existing_destinations_and_publication_race},
        {"empty result and budget failure", test_empty_result_and_budget_failure},
        {"witness failure is not published", test_witness_failure_is_not_published},
        {"invalid output paths", test_invalid_paths},
        {"interrupt at the end publishes nothing", test_interrupt_at_the_end_publishes_nothing},
#if defined(__unix__) || defined(__APPLE__)
        {"dangling link is not replaced", test_dangling_symlink_is_not_replaced},
#endif
    });
}
