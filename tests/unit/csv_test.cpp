#include "rqe/operator/csv_scan.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/interrupt.hpp"
#include "rqe/operator/scan.hpp"
#include "rqe/storage/csv.hpp"
#include "common/failing_plan.hpp"
#include "common/file_helpers.hpp"
#include "common/interrupting_plan.hpp"
#include "common/test_helpers.hpp"

#include <atomic>
#include <bit>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

// Budgeted memory uses aligned operator new, so counting the plain form measures what the scan allocates outside the budget.
std::atomic<std::size_t> unbudgeted_bytes{0};

void* operator new(std::size_t size) {
    unbudgeted_bytes += size;
    if (void* pointer = std::malloc(size == 0 ? 1 : size)) {
        return pointer;
    }
    throw std::bad_alloc{};
}

// GCC inlines these replacements into new-expressions anywhere in this file and then takes the matching free for a mismatch.
// GCC 11 judges that warning where the inlined code lands, so it stays off for the rest of the file.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wmismatched-new-delete"
#endif
void operator delete(void* pointer) noexcept {
    std::free(pointer);
}

void operator delete(void* pointer, std::size_t) noexcept {
    std::free(pointer);
}

namespace {

using namespace rqe;
using rqe::test::require;
using rqe::test::require_throws;

Schema schema() {
    return Schema{{{"id", DataType::Int64}, {"name", DataType::String, true}, {"score", DataType::Double, true},
                   {"active", DataType::Boolean, true}}};
}

void write_file(const std::filesystem::path& path, const std::string& text) {
    std::ofstream out{path, std::ios::binary};
    out << text;
}

std::string read_file(const std::filesystem::path& path) {
    std::ifstream in{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

std::vector<Row> read_csv(const std::filesystem::path& path, ExecutionContext& context, CsvOptions options = {},
                          std::size_t buffer_bytes = 65536, const Schema& columns = schema()) {
    const CsvScanPlan plan{columns, path, options, buffer_bytes};
    auto iterator = plan.make_iterator(context);
    std::vector<Row> rows;
    iterator->open();
    Row row;
    while (iterator->next(row)) {
        rows.push_back(row.clone(*std::make_unique<MemoryBudget>(1 << 20)));
    }
    iterator->close();
    return rows;
}

// Exact comparison, including NaN payloads and signed zero.
bool same(const Value& left, const Value& right) {
    if (left.type() != right.type() || left.is_null() != right.is_null()) {
        return false;
    }
    if (const auto* real = std::get_if<double>(&left.storage())) {
        return std::bit_cast<std::uint64_t>(*real) == std::bit_cast<std::uint64_t>(std::get<double>(right.storage()));
    }
    return left.storage() == right.storage();
}

std::vector<Row> tricky_rows() {
    return {
        Row{{Value{1}, Value{"plain"}, Value{1.5}, Value{true}}},
        Row{{Value{-2}, Value{""}, Value{-0.0}, Value{false}}},
        Row{{Value{3}, Value::null(DataType::String), Value::null(DataType::Double), Value::null(DataType::Boolean)}},
        Row{{Value{4}, Value{"comma, \"quote\" and\nnewline\r\n"}, Value{std::numeric_limits<double>::quiet_NaN()},
             Value{true}}},
        Row{{Value{std::numeric_limits<std::int64_t>::min()}, Value{" spaces "},
             Value{std::numeric_limits<double>::infinity()}, Value{false}}},
        Row{{Value{std::numeric_limits<std::int64_t>::max()}, Value{"semi;colon"}, Value{1e-300}, Value{true}}},
        Row{{Value{5}, Value{"lone\rreturn"}, Value{0.25}, Value{false}}},
    };
}

void test_round_trip_preserves_every_value() {
    rqe::test::TemporaryDirectory directory;
    const auto path = directory.path() / "out.csv";
    const ScanPlan source{schema(), tricky_rows()};
    ExecutionContext context{ExecutionOptions{1 << 20, directory.path(), 42, false}};
    require(write_csv(source, path, context) == tricky_rows().size(), "write_csv reported the wrong row count");
    const auto text = read_file(path);
    require(text.rfind("id,name,score,active\n1,plain,1.5,true\n-2,\"\",-0,false\n3,,,\n", 0) == 0,
            "the CSV text is not in the expected form");
    for (const std::size_t buffer : {std::size_t{65536}, std::size_t{1}, std::size_t{7}}) {
        const auto rows = read_csv(path, context, {}, buffer);
        const auto expected = tricky_rows();
        require(rows.size() == expected.size(), "the round trip changed the row count");
        for (std::size_t i = 0; i < rows.size(); i++) {
            for (std::size_t j = 0; j < 4; j++) {
                require(same(rows[i].value(j), expected[i].value(j)), "the round trip changed a value");
            }
        }
    }
    require(context.memory().used_bytes() == 0, "CSV reading or writing leaked memory");
    require_throws<std::filesystem::filesystem_error>([&] { (void)write_csv(source, path, context); },
                                                      "write_csv replaced an existing file");
}

void test_line_endings_and_options() {
    rqe::test::TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{1 << 20, directory.path(), 42, false}};
    const auto crlf = directory.path() / "crlf.csv";
    write_file(crlf, "id,name,score,active\r\n1,a,2,TRUE\r\n2,\"b\r\nc\",,0");
    const auto rows = read_csv(crlf, context);
    require(rows.size() == 2 && std::get<bool>(rows[0].value(3).storage()) && rows[1].value(2).is_null(),
            "CRLF records or a missing final line break were misread");
    const auto& quoted = std::get<ValueString>(rows[1].value(1).storage());
    require(std::string{quoted.data(), quoted.size()} == "b\r\nc", "a quoted line break was not kept");
    const auto tabs = directory.path() / "tabs.tsv";
    write_file(tabs, "7\tx\t0.25\tfalse\n");
    CsvOptions tsv;
    tsv.delimiter = '\t';
    tsv.header = false;
    const auto tab_rows = read_csv(tabs, context, tsv);
    require(tab_rows.size() == 1 && std::get<double>(tab_rows[0].value(2).storage()) == 0.25,
            "a headerless tab-separated file was misread");
    const ScanPlan source{schema(), tricky_rows()};
    CsvOptions semicolons;
    semicolons.delimiter = ';';
    const auto out = directory.path() / "semicolons.csv";
    (void)write_csv(source, out, context, semicolons);
    require(read_file(out).find("\"semi;colon\"") != std::string::npos, "a field holding the delimiter was not quoted");
    require(read_csv(out, context, semicolons).size() == tricky_rows().size(), "a semicolon file did not read back");
    // A file holding only its header, with or without a final line break, has no rows.
    for (const char* text : {"id,name,score,active\n", "id,name,score,active", "id,name,score,active\r\n"}) {
        const auto header_only = directory.path() / "header_only.csv";
        write_file(header_only, text);
        require(read_csv(header_only, context).empty(), "a file holding only its header produced rows");
    }
    // A UTF-8 byte-order mark is skipped, with buffers of every size, and leading bytes that are not one are kept.
    const auto marked = directory.path() / "marked.csv";
    write_file(marked, "\xEF\xBB\xBFid,name,score,active\n7,x,1,true\n");
    for (const std::size_t buffer : {std::size_t{65536}, std::size_t{1}, std::size_t{2}}) {
        const auto marked_rows = read_csv(marked, context, {}, buffer);
        require(marked_rows.size() == 1 && std::get<std::int64_t>(marked_rows[0].value(0).storage()) == 7,
                "a file starting with a byte-order mark was misread");
    }
    CsvOptions headerless;
    headerless.header = false;
    write_file(marked, "12,x,1,true\n");
    require(std::get<std::int64_t>(read_csv(marked, context, headerless, 1).at(0).value(0).storage()) == 12,
            "leading bytes that are not a byte-order mark were lost");
    require(context.memory().used_bytes() == 0, "reading CSV options leaked memory");
}

void require_rejected(const std::string& text, const char* reason) {
    rqe::test::TemporaryDirectory directory;
    const auto path = directory.path() / "bad.csv";
    write_file(path, text);
    ExecutionContext context{ExecutionOptions{1 << 20, directory.path(), 42, false}};
    try {
        (void)read_csv(path, context);
    } catch (const std::invalid_argument& error) {
        require(std::string{error.what()}.find(reason) != std::string::npos,
                (std::string{"malformed CSV was rejected for the wrong reason: "} + error.what()).c_str());
        return;
    }
    throw std::runtime_error(std::string{"malformed CSV was accepted: "} + reason);
}

void test_malformed_input_is_rejected() {
    const std::string header = "id,name,score,active\n";
    require_rejected("", "missing header");
    require_rejected("id,name,score\n", "header does not match");
    require_rejected(header + "1,a,2\n", "line 2: expected 4 fields, found 3");
    require_rejected(header + "1,a,2,true\n2,b,3,true,extra\n", "line 3: expected 4 fields, found 5");
    require_rejected(header + ",a,2,true\n", "empty value in non-nullable column id");
    require_rejected(header + "x,a,2,true\n", "invalid value 'x' in column id");
    require_rejected(header + "1,a,2.5.1,true\n", "invalid value '2.5.1' in column score");
    require_rejected(header + "1,a,2,yes\n", "invalid BOOLEAN value 'yes' in column active");
    require_rejected(header + "1,a\"b,2,true\n", "quote inside an unquoted field");
    require_rejected(header + "1,\"ab\"c,2,true\n", "unexpected character after a closing quote");
    require_rejected(header + "1,\"open,2,true\n", "unterminated quoted field");
    require_rejected(header + "\"\",a,2,true\n", "invalid value '' in column id");
}

void test_wide_records_stay_in_budget() {
    // A record of a million empty fields against a one-column schema is counted, not stored, so a 1 KiB budget holds.
    rqe::test::TemporaryDirectory directory;
    const auto path = directory.path() / "wide.csv";
    write_file(path, "x\n" + std::string(1000000, ',') + "\n");
    ExecutionContext context{ExecutionOptions{1024, directory.path(), 42, false}};
    const CsvScanPlan plan{Schema{{{"x", DataType::String, true}}}, path, {}, 64};
    auto iterator = plan.make_iterator(context);
    const std::size_t before = unbudgeted_bytes;
    iterator->open();
    Row row;
    try {
        (void)iterator->next(row);
        throw std::runtime_error("a record wider than the schema was accepted");
    } catch (const std::invalid_argument& error) {
        require(std::string{error.what()}.find("expected 1 fields, found 1000001") != std::string::npos,
                "a wide record was rejected for the wrong reason");
    }
    iterator->close();
    require(unbudgeted_bytes - before < 16384, "a wide record allocated memory outside the budget");
    require(context.memory().peak_bytes() <= 1024 && context.memory().used_bytes() == 0,
            "a wide record exceeded or leaked its budget");
    write_file(path, "x,y\n1,2\n");
    require_throws<std::invalid_argument>([&] { iterator->open(); }, "a header wider than the schema was accepted");
    iterator->close();
}

// A record longer than the writer's buffer goes out in pieces, so the buffer never grows past its size.
void test_writer_buffer_never_grows() {
    const Schema wide{{{"text", DataType::String}}};
    std::vector<Row> rows;
    for (int i = 0; i < 4; i++) {
        rows.push_back(Row{{Value{std::string(900, static_cast<char>('a' + i))}}});
    }
    ExecutionContext context{ExecutionOptions{1 << 20, ".", 42, false}};
    const ScanPlan plan{wide, std::move(rows)};
    std::ostringstream out;
    require(write_csv(plan, out, context, {}, 1000) == 4, "the writer lost rows");
    require(out.str().size() == 5 + 4 * 901, "the writer's chunks did not add up to the whole result");
    // The buffer and the scan's row copies peak at 3,048 bytes, and a buffer that grew to hold a record peaked at 4,080.
    require(context.memory().peak_bytes() < 3500, "the writer's buffer grew past its size");
    require(context.memory().used_bytes() == 0, "the writer leaked memory");
}

// A plan that fails mid-stream still shows every row it produced before the failure.
void test_failure_keeps_earlier_rows() {
    ExecutionContext context{ExecutionOptions{1 << 20, ".", 42, false}};
    const rqe::test::FailingPlan plan{std::make_unique<ScanPlan>(schema(), tricky_rows()), 2};
    std::ostringstream out;
    try {
        (void)write_csv(plan, out, context);
        throw std::logic_error("a failing plan was written as a success");
    } catch (const std::runtime_error& error) {
        require(std::string{error.what()} == "input failed", "the writer replaced the plan's failure");
    }
    std::istringstream lines{out.str()};
    std::string line;
    std::size_t count = 0;
    while (std::getline(lines, line)) {
        count++;
    }
    require(out.str().rfind("id,name,score,active\n1,plain,1.5,true\n-2,\"\",-0,false\n", 0) == 0 && count == 3,
            "the rows before the failure were not written");
    require(context.memory().used_bytes() == 0, "the failed write leaked memory");
}

void test_readers_and_writers_check_options_alike() {
    // A path with an embedded NUL would open only its prefix, and a quote or line break cannot separate fields.
    rqe::test::TemporaryDirectory directory;
    const auto path = directory.path() / "data.csv";
    write_file(path, "id,name,score,active\n1,a,2,true\n");
    std::string with_nul = path.string();
    with_nul.push_back('\0');
    with_nul += "other.csv";
    require_throws<std::invalid_argument>([&] { CsvScanPlan plan{schema(), std::filesystem::path{with_nul}}; },
                                          "a CSV path with an embedded NUL was accepted");
    ExecutionContext context{ExecutionOptions{1 << 20, directory.path(), 42, false}};
    const ScanPlan source{schema(), tricky_rows()};
    for (const char delimiter : {'"', '\n', '\r'}) {
        CsvOptions options;
        options.delimiter = delimiter;
        require_throws<std::invalid_argument>([&] { CsvScanPlan plan{schema(), path, options}; },
                                              "the reader accepted an unusable delimiter");
        std::ostringstream out;
        require_throws<std::invalid_argument>([&] { (void)write_csv(source, out, context, options); },
                                              "the stream writer accepted an unusable delimiter");
        require(out.str().empty(), "the stream writer wrote before rejecting its delimiter");
        require_throws<std::invalid_argument>([&] { (void)write_csv(source, directory.path() / "out.csv", context, options); },
                                              "the file writer accepted an unusable delimiter");
    }
    require(std::distance(std::filesystem::directory_iterator{directory.path()}, std::filesystem::directory_iterator{}) == 1,
            "a rejected writer left files behind");
}

#if !defined(_WIN32)
// Rows from a child plan, where one row first takes write access away from a folder and then fails or ends the input.
class LockingPlan final : public Plan {
public:
    LockingPlan(std::unique_ptr<Plan> child, std::filesystem::path folder, std::size_t lock_at, bool fail)
        : child_(std::move(child)), folder_(std::move(folder)), lock_at_(lock_at), fail_(fail) {}

    const Schema& schema() const noexcept override {
        return child_->schema();
    }

    std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override {
        return std::make_unique<LockingIterator>(child_->make_iterator(context), folder_, lock_at_, fail_);
    }

private:
    class LockingIterator final : public Iterator {
    public:
        LockingIterator(std::unique_ptr<Iterator> child, std::filesystem::path folder, std::size_t lock_at, bool fail)
            : child_(std::move(child)), folder_(std::move(folder)), lock_at_(lock_at), fail_(fail) {}

        void open() override {
            position_ = 0;
            child_->open();
        }

        bool next(Row& output) override {
            if (position_++ == lock_at_) {
                std::filesystem::permissions(folder_, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
                if (fail_) {
                    throw std::runtime_error("input failed");
                }
                return false;
            }
            return child_->next(output);
        }

        void close() override {
            child_->close();
        }

    private:
        std::unique_ptr<Iterator> child_;
        std::filesystem::path folder_;
        std::size_t lock_at_;
        bool fail_;
        std::size_t position_ = 0;
    };

    std::unique_ptr<Plan> child_;
    std::filesystem::path folder_;
    std::size_t lock_at_;
    bool fail_;
};
#endif

// A failed write removes its staging file, and names it when the system refuses, whether the input failed or publishing did.
void test_failed_writes_name_a_staging_file_left_behind() {
    // With the folder writable, a failed write leaves nothing and adds nothing to the input's error.
    {
        rqe::test::TemporaryDirectory directory;
        ExecutionContext context{ExecutionOptions{1 << 20, directory.path(), 42, false}};
        const rqe::test::FailingPlan plan{std::make_unique<ScanPlan>(schema(), tricky_rows()), 2};
        std::string message;
        try {
            (void)write_csv(plan, directory.path() / "result.csv", context);
        } catch (const std::exception& error) {
            message = error.what();
        }
        require(message == "input failed" && std::filesystem::is_empty(directory.path()), "a failed write left or named a staging file");
    }
#if !defined(_WIN32)
    // Only a non-root user can be refused a removal, so the refused cases run for other users alone.
    if (geteuid() == 0) {
        return;
    }
    for (const bool input_fails : {true, false}) {
        rqe::test::TemporaryDirectory directory;
        const auto folder = directory.path() / "out";
        std::filesystem::create_directory(folder);
        ExecutionContext context{ExecutionOptions{1 << 20, directory.path(), 42, false}};
        const std::size_t lock_at = input_fails ? 2 : tricky_rows().size();
        const LockingPlan plan{std::make_unique<ScanPlan>(schema(), tricky_rows()), folder, lock_at, input_fails};
        std::string message;
        try {
            (void)write_csv(plan, folder / "result.csv", context);
        } catch (const std::exception& error) {
            message = error.what();
        }
        std::filesystem::permissions(folder, std::filesystem::perms::owner_all);
        std::vector<std::string> left;
        for (const auto& entry : std::filesystem::directory_iterator(folder)) {
            left.push_back(entry.path().filename().string());
        }
        require(left.size() == 1 && left[0] != "result.csv",
                input_fails ? "a failed input did not leave its staging file" : "a failed publication did not leave its staging file");
        require(message.find(input_fails ? "input failed" : "cannot publish") != std::string::npos, "the original error was lost");
        require(message.find(left[0]) != std::string::npos && message.find("could not be removed") != std::string::npos,
                input_fails ? "a failed input did not name its staging file" : "a failed publication did not name its staging file");
    }
#endif
}

// A pending interrupt stops a CSV scan before its next row, and a write before its next row, with nothing published or left behind.
void test_interrupts_stop_scans_and_writes() {
    rqe::test::TemporaryDirectory directory;
    const auto path = directory.path() / "data.csv";
    write_file(path, "id,name,score,active\n1,a,2,true\n2,b,3,false\n");
    ExecutionContext context{ExecutionOptions{1 << 20, directory.path(), 42, false}};
    const CsvScanPlan scan{schema(), path};
    auto iterator = scan.make_iterator(context);
    iterator->open();
    Row row;
    require(iterator->next(row), "the first record was not read");
    request_interrupt(SIGINT);
    require_throws<Interrupted>([&] { (void)iterator->next(row); }, "a CSV scan ignored a pending interrupt");
    clear_interrupt();
    require_throws<std::logic_error>([&] { (void)iterator->next(row); }, "an interrupted scan kept reading");
    iterator->close();
    row = Row{};
    // These rows are held in memory by a plan that never checks, so only the writer can stop.
    const rqe::test::InterruptingPlan rows{std::make_unique<ScanPlan>(schema(), tricky_rows()), 1};
    const auto out = directory.path() / "result.csv";
    require_throws<Interrupted>([&] { (void)write_csv(rows, out, context); }, "a CSV write ignored a pending interrupt");
    clear_interrupt();
    // An interrupt that comes as the rows end still keeps the file from being published.
    const rqe::test::InterruptingPlan ending{std::make_unique<ScanPlan>(schema(), tricky_rows()), tricky_rows().size()};
    require_throws<Interrupted>([&] { (void)write_csv(ending, out, context); }, "a CSV write published its file after an interrupt at its end");
    clear_interrupt();
    const auto files = std::distance(std::filesystem::directory_iterator{directory.path()}, std::filesystem::directory_iterator{});
    require(!std::filesystem::exists(out) && files == 1, "an interrupted write published its file or left its staging file");
    require(context.memory().used_bytes() == 0, "an interrupted scan or write leaked memory");
}

void test_lifecycle_and_failed_writes() {
    rqe::test::TemporaryDirectory directory;
    const auto path = directory.path() / "data.csv";
    write_file(path, "id,name,score,active\n1,a,2,true\nbad,b,3,true\n");
    ExecutionContext context{ExecutionOptions{1 << 20, directory.path(), 42, false}};
    const CsvScanPlan plan{schema(), path};
    auto iterator = plan.make_iterator(context);
    Row row;
    require_throws<std::logic_error>([&] { (void)iterator->next(row); }, "next before open succeeded");
    iterator->open();
    require(iterator->next(row), "the first record was not read");
    require_throws<std::invalid_argument>([&] { (void)iterator->next(row); }, "a bad record was accepted");
    require_throws<std::logic_error>([&] { (void)iterator->next(row); }, "a failed scan kept reading");
    iterator->close();
    iterator->open();
    require(iterator->next(row) && std::get<std::int64_t>(row.value(0).storage()) == 1, "reopening did not restart");
    iterator->close();
    row = Row{};
    // A plan that fails partway must not publish its output.
    const auto out = directory.path() / "partial.csv";
    require_throws<std::invalid_argument>([&] { (void)write_csv(plan, out, context); }, "a failing plan was written");
    require(!std::filesystem::exists(out), "a failed write published its file");
    require(context.memory().used_bytes() == 0, "a failed scan or write leaked memory");
    require_throws<std::invalid_argument>([] { CsvScanPlan bad{schema(), "x.csv", CsvOptions{'"', true}}; },
                                          "a quote delimiter was accepted");
}

}

int main() {
    return rqe::test::run_tests({
        {"round trip preserves every value", test_round_trip_preserves_every_value},
        {"line endings and options", test_line_endings_and_options},
        {"malformed input is rejected", test_malformed_input_is_rejected},
        {"wide records stay in budget", test_wide_records_stay_in_budget},
        {"writer buffer never grows", test_writer_buffer_never_grows},
        {"failure keeps earlier rows", test_failure_keeps_earlier_rows},
        {"readers and writers check options alike", test_readers_and_writers_check_options_alike},
        {"lifecycle and failed writes", test_lifecycle_and_failed_writes},
        {"interrupts stop scans and writes", test_interrupts_stop_scans_and_writes},
        {"failed writes name a staging file left behind", test_failed_writes_name_a_staging_file_left_behind},
    });
}
