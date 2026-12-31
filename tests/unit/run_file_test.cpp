#include "rqe/storage/run_file.hpp"
#include "rqe/execution/interrupt.hpp"
#include "rqe/storage/row_codec.hpp"
#include "rqe/grouping/group_reducer.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <limits>
#include <utility>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <cerrno>
#include <csignal>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
using namespace rqe;
using rqe::test::TemporaryDirectory;
using rqe::test::check_row;
using rqe::test::require;
using rqe::test::require_throws;
namespace fs = std::filesystem;

void write_bytes(const fs::path& path, std::span<const char> bytes) {
    std::ofstream file;
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file.open(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    file.close();
}

std::vector<char> read_bytes(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    require(file.is_open(), "fixture file missing");
    return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
}

Schema integer_schema() { return Schema{{{"i", DataType::Int64}}}; }

std::vector<char> integer_fixture() {
    TemporaryDirectory directory;
    auto run = TempRunFile::create(directory.path());
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    RunWriter writer{run, integer_schema(), context, 7};
    writer.append(Row{{Value{42}}});
    require(writer.finish().file_bytes == 78, "integer run framing size changed");
    const auto actual = read_bytes(run.path());
    // Independent fixed wire fixture, including the FNV-1a checksum of the row bytes followed by the zero byte of an unknown offset.
    std::vector<char> expected(78, 0);
    expected[0] = 'R';
    expected[1] = 'Q';
    expected[2] = 'E';
    expected[3] = 'F';
    expected[4] = 2;
    expected[5] = 1;
    expected[13] = 1;
    expected[15] = 23;
    expected[23] = 'R';
    expected[24] = 'Q';
    expected[25] = 'E';
    expected[26] = 'R';
    expected[27] = 1;
    expected[28] = 1;
    expected[36] = 1;
    expected[37] = 1;
    expected[38] = 42;
    const std::array<unsigned char, 8> digest{0xc1, 0x25, 0xab, 0x54, 0x75, 0xe6, 0x93, 0x84};
    for (std::size_t i = 0; i < digest.size(); i++) {
        expected[46 + i] = static_cast<char>(digest[i]);
    }
    expected[62] = 1;
    expected[70] = 23;
    require(actual == expected, "integer run differs from independent wire fixture");
    return actual;
}

// A row stored with key offset 2 keeps offset + 1 in its length word's top byte, and the checksum covers that byte.
void test_key_offset_wire_format() {
    TemporaryDirectory directory;
    auto run = TempRunFile::create(directory.path());
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    RunWriter writer{run, integer_schema(), context, 7};
    writer.append(Row{{Value{42}}}, 2);
    (void)writer.finish();
    const auto bytes = read_bytes(run.path());
    require(bytes.size() == 78 && static_cast<unsigned char>(bytes[22]) == 3 && bytes[15] == 23,
            "the key offset is not in the length word's top byte");
    const std::array<unsigned char, 8> digest{0xa8, 0x20, 0xab, 0x54, 0x75, 0xe3, 0x93, 0x84};
    for (std::size_t i = 0; i < digest.size(); i++) {
        require(static_cast<unsigned char>(bytes[46 + i]) == digest[i], "the checksum does not cover the key offset");
    }
}

// Offsets read back as written, while those of 255 or more, and rows appended without one, read back as unknown.
void test_key_offsets_round_trip() {
    TemporaryDirectory directory;
    auto run = TempRunFile::create(directory.path());
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    const std::size_t unknown = static_cast<std::size_t>(-1);
    const std::vector<std::size_t> written{0, 3, 254, 255, unknown, 1};
    {
        RunWriter writer{run, integer_schema(), context, 64};
        for (std::size_t i = 0; i < written.size(); i++) {
            writer.append(Row{{Value{static_cast<std::int64_t>(i)}}}, written[i]);
        }
        writer.append(Row{{Value{99}}});
        (void)writer.finish();
    }
    const std::vector<std::size_t> expected{0, 3, 254, unknown, unknown, 1, unknown};
    RunReader reader{run.path(), integer_schema(), context, 64};
    Row row;
    std::size_t offset = 0;
    for (const auto value : expected) {
        require(reader.next(row, offset) && offset == value, "a key offset did not read back as written");
    }
    require(!reader.next(row, offset), "the offset run has extra rows");
}

void expect_invalid(std::span<const char> bytes, const Schema& schema) {
    TemporaryDirectory directory;
    auto run = TempRunFile::create(directory.path());
    write_bytes(run.path(), bytes);
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    require_throws<std::invalid_argument>([&] {
        RunReader reader{run.path(), schema, context, 7};
        Row row;
        while (reader.next(row)) {}
    }, "invalid run accepted");
    require(context.memory().used_bytes() == 0, "invalid run leaked buffers/rows");
}

void test_empty_wire_fixture() {
    TemporaryDirectory directory;
    auto run = TempRunFile::create(directory.path());
    const Schema schema{std::vector<Column>{}};
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    RunFileInfo info;
    {
        RunWriter writer{run, schema, context, 1};
        info = writer.finish();
        require(writer.finish().file_bytes == info.file_bytes, "finish was not idempotent");
        require_throws<std::logic_error>([&] { writer.append(Row{}); }, "append after finish succeeded");
    }
    std::vector<char> expected(37, 0);
    expected[0] = 'R';
    expected[1] = 'Q';
    expected[2] = 'E';
    expected[3] = 'F';
    expected[4] = 2;
    require(read_bytes(run.path()) == expected, "empty run differs from independent wire fixture");
    require(info.row_count == 0 && info.encoded_bytes == 0 && info.file_bytes == 37, "empty run totals wrong");
    require(RunFileSize{schema}.bytes() == fs::file_size(run.path()), "empty envelope size differs from disk");
    require(context.stats().bytes_written == 37, "writer did not count physical bytes");
    RunReader reader{run.path(), schema, context, 3};
    Row output{{Value{99}}};
    require(!reader.next(output) && !reader.next(output), "empty run emitted a row");
    check_row(output, Row{{Value{99}}});
    require(context.stats().bytes_read == 37 && context.memory().used_bytes() == 0,
            "EOF did not release reader buffer or count reads");
    reader.close();
    reader.close();
    require_throws<std::logic_error>([&] { (void)reader.next(output); }, "next after close succeeded");
}

void test_round_trip_across_buffers_and_metrics() {
    TemporaryDirectory directory;
    const Schema schema{{{"i", DataType::Int64, true}, {"s", DataType::String, true},
                         {"b", DataType::Boolean}, {"d", DataType::Double}}};
    const std::vector<Row> rows{
        Row{{Value{3}, Value{std::string{"a\0b", 3}}, Value{true}, Value{1.5}}},
        Row{{Value::null(DataType::Int64), Value::null(DataType::String), Value{false}, Value{-0.0}}},
        Row{{Value{-7}, Value{std::string(4096, 'x')}, Value{true}, Value{2.0}}},
    };
    std::uint64_t encoded_bytes = 0;
    RunFileSize prediction{schema};
    for (const auto& row : rows) {
        const auto size = RowCodec::encoded_size(row, schema);
        encoded_bytes += size;
        prediction.add_record(size);
    }
    for (std::size_t buffer : {1, 7, 64, 1024}) {
        auto run = TempRunFile::create(directory.path());
        ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
        RunWriter writer{run, schema, context, buffer};
        for (const auto& row : rows) {
            writer.append(row);
        }
        const auto info = writer.finish();
        require(prediction.bytes() == fs::file_size(run.path()), "predicted run size differs from disk");
        require(info.row_count == rows.size() && info.encoded_bytes == encoded_bytes, "writer totals wrong");
        require(info.file_bytes == fs::file_size(run.path()) && context.stats().bytes_written == info.file_bytes,
                "physical file/byte counts differ");
        require(context.memory().used_bytes() == 0, "finished writer retained buffers");
        RunReader reader{run.path(), schema, context, buffer};
        Row output;
        for (const auto& expected : rows) {
            require(reader.next(output), "run ended early");
            check_row(output, expected);
            require(std::bit_cast<std::uint64_t>(std::get<double>(output.value(3).storage())) ==
                    std::bit_cast<std::uint64_t>(std::get<double>(expected.value(3).storage())),
                    "double representation changed");
        }
        require(!reader.next(output), "run emitted extra rows");
        require(reader.info().row_count == rows.size() && reader.info().encoded_bytes == encoded_bytes,
                "reader totals wrong");
        require(context.stats().bytes_read == info.file_bytes, "physical read bytes wrong");
        output = Row{};
        require(context.memory().used_bytes() == 0, "completed read leaked memory");
    }
}

void test_sizing_limits() {
    RunFileSize size{integer_schema()};
    const std::uint64_t max_length = (std::uint64_t{1} << 56) - 1;
    require_throws<std::length_error>([&] { size.add_record(max_length + 1); }, "record length overlapped the offset byte");
    require_throws<std::length_error>([&] { size.add_record(0); }, "sized a footer marker as a row");
    require_throws<std::invalid_argument>([&] { size.add_run(RunFileInfo{}); }, "missing envelope underflowed");
    size.add_record(max_length);
    require(size.bytes() == 39 + max_length + 16, "largest representable record size was miscounted");
    RunFileSize full{integer_schema()};
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    full.add_run(RunFileInfo{256, maximum - 39 - 256 * 16, maximum});
    require_throws<std::overflow_error>([&] { full.add_record(23); }, "record sum overflowed");
    require_throws<std::overflow_error>([&] { full.add_run(RunFileInfo{1, 23, 78}); }, "merge sum overflowed");
    require(full.bytes() == std::numeric_limits<std::uint64_t>::max(), "failed prediction changed byte count");
}

void test_intermediate_file_size_bounds() {
    TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    const Schema schema{{{"k", DataType::Int64}, {"n", DataType::Int64, true},
                         {"lo", DataType::String, true}, {"hi", DataType::String, true}}};
    const Row left{{Value{1}, Value::null(DataType::Int64), Value{std::string(1024, 'a')}, Value::null(DataType::String)}};
    const Row right{{Value{1}, Value{9}, Value::null(DataType::String), Value{std::string(1024, 'z')}}};
    for (const auto& grouping : {Grouping::aggregate({Aggregate::count_rows("rows"), Aggregate::count(1, "count"),
                                                      Aggregate::sum(1, "sum"), Aggregate::average(1, "avg"),
                                                      Aggregate::min(2, "min"), Aggregate::max(3, "max")}),
                                 Grouping::distinct(), Grouping::distinct("multiplicity")}) {
        GroupReducer reducer{schema, SortKey{KeyColumn{0}}, grouping};
        const auto& partial_schema = reducer.intermediate_schema();
        const auto write = [&](const Row& a, const Row* b = nullptr) {
            auto run = TempRunFile::create(directory.path());
            RunWriter writer{run, partial_schema, context, 64};
            writer.append(a, 0);
            if (b) {
                writer.append(*b, 1);
            }
            const auto info = writer.finish();
            require(info.file_bytes == fs::file_size(run.path()), "finished partial size differs from disk");
            return info;
        };
        auto a = reducer.initialize(left, context.memory());
        auto b = reducer.initialize(right, context.memory());
        const auto input_a = write(a);
        const auto input_b = write(b);
        RunFileSize bound{partial_schema};
        bound.add_run(input_a);
        bound.add_run(input_b);
        require(bound.bytes() == write(a, &b).file_bytes, "plain merge did not replace two envelopes with one");
        reducer.combine(a, std::move(b));
        const auto combined = write(a);
        require(combined.file_bytes <= bound.bytes(), "combined partial exceeded reserved input-record bound");
        if (grouping.mode == Grouping::Mode::Aggregate) {
            require(combined.encoded_bytes > std::max(input_a.encoded_bytes, input_b.encoded_bytes),
                    "extrema fixture did not grow beyond the largest input partial");
        }
    }
}

void test_zero_column_row_is_not_footer() {
    TemporaryDirectory directory;
    auto run = TempRunFile::create(directory.path());
    const Schema schema{std::vector<Column>{}};
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    RunWriter writer{run, schema, context, 8};
    writer.append(Row{});
    require(writer.finish().row_count == 1, "zero-column row not counted");
    RunReader reader{run.path(), schema, context, 8};
    Row output{{Value{9}}};
    require(reader.next(output) && output.column_count() == 0, "zero-column row mistaken for EOF");
    require(!reader.next(output), "zero-column row run did not finish");
}

void test_truncation_at_every_byte_and_trailing_data() {
    auto fixture = integer_fixture();
    for (std::size_t size = 0; size < fixture.size(); size++) {
        expect_invalid(std::span<const char>{fixture}.first(size), integer_schema());
    }
    fixture.push_back(0);
    expect_invalid(fixture, integer_schema());
}

void test_header_schema_lengths_checksum_and_footer_corruption() {
    const auto original = integer_fixture();
    // Corrupt header, record and footer fields independently.
    for (std::size_t offset : {0, 4, 5, 13, 14, 15, 22, 45, 46, 62, 70}) {
        auto changed = original;
        changed[offset] ^= 0x40;
        expect_invalid(changed, integer_schema());
    }
    auto huge_length = original;
    std::fill(huge_length.begin() + 15, huge_length.begin() + 23, static_cast<char>(0xff));
    expect_invalid(huge_length, integer_schema());
    expect_invalid(original, Schema{{{"wrong", DataType::Double}}});
    expect_invalid(original, Schema{{{"nullable", DataType::Int64, true}}});
    expect_invalid(original, Schema{std::vector<Column>{}});
    // A valid checksum must not bypass RowCodec validation.
    auto bad_row = original;
    bad_row[23] = 'X';
    const std::array<unsigned char, 8> digest{0xff, 0x53, 0x53, 0x4b, 0x02, 0xd1, 0xf4, 0xc9};
    for (std::size_t i = 0; i < digest.size(); i++) {
        bad_row[46 + i] = static_cast<char>(digest[i]);
    }
    expect_invalid(bad_row, integer_schema());
}

void test_failure_preserves_output_and_is_terminal() {
    TemporaryDirectory directory;
    auto run = TempRunFile::create(directory.path());
    auto fixture = integer_fixture();
    fixture[45] ^= 1;
    write_bytes(run.path(), fixture);
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    RunReader reader{run.path(), integer_schema(), context, 16};
    Row output{{Value{99}}};
    require_throws<std::invalid_argument>([&] { (void)reader.next(output); }, "checksum corruption accepted");
    check_row(output, Row{{Value{99}}});
    require(context.memory().used_bytes() == 0, "failed read retained memory");
    require_throws<std::logic_error>([&] { (void)reader.next(output); }, "failed reader continued");
    reader.close();
}

void test_unfinished_writer_and_early_reader_close() {
    TemporaryDirectory directory;
    auto run = TempRunFile::create(directory.path());
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    {
        RunWriter writer{run, integer_schema(), context, 1};
        writer.append(Row{{Value{42}}});
    }
    require(context.memory().used_bytes() == 0, "unfinished writer retained memory");
    expect_invalid(read_bytes(run.path()), integer_schema());
    write_bytes(run.path(), integer_fixture());
    {
        RunReader reader{run.path(), integer_schema(), context, 32};
        reader.close();
        Row output;
        require_throws<std::logic_error>([&] { (void)reader.next(output); }, "closed reader continued");
    }
    require(context.memory().used_bytes() == 0, "early close leaked buffer");
    {
        RunReader reader{run.path(), integer_schema(), context, 32};
    }
    require(context.memory().used_bytes() == 0, "reader destruction leaked buffer");
    const auto path = run.path();
    run.remove();
    require(!fs::exists(path), "reader/writer left a handle preventing cleanup");
}

void test_invalid_options_and_nonempty_output_are_nondestructive() {
    TemporaryDirectory directory;
    auto run = TempRunFile::create(directory.path());
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    require_throws<std::invalid_argument>([&] { RunWriter writer{run, integer_schema(), context, 0}; },
                                          "zero writer buffer accepted");
    require_throws<std::invalid_argument>([&] {
        RunWriter writer{run, Schema{{{"bad", static_cast<DataType>(99)}}}, context, 16};
    }, "invalid writer schema accepted");
    require(fs::file_size(run.path()) == 0, "constructor failure modified file");
    const auto fixture = integer_fixture();
    write_bytes(run.path(), fixture);
    require_throws<std::invalid_argument>([&] { RunWriter writer{run, integer_schema(), context, 16}; },
                                          "nonempty run was overwritten");
    require(read_bytes(run.path()) == fixture, "existing run changed");
    require_throws<std::invalid_argument>([&] { RunReader reader{run.path(), integer_schema(), context, 0}; },
                                          "zero reader buffer accepted");
    require_throws<fs::filesystem_error>([&] { RunReader reader{directory.path(), integer_schema(), context, 16}; },
                                        "directory accepted as run file");
    require_throws<fs::filesystem_error>([&] {
        RunReader reader{directory.path() / "missing", integer_schema(), context, 16};
    }, "missing run accepted");
    require(context.memory().used_bytes() == 0, "constructor failures leaked buffers");
}

void test_writer_budget_failure_cleanup() {
    TemporaryDirectory directory;
    auto run = TempRunFile::create(directory.path());
    ExecutionContext tiny{ExecutionOptions{1, directory.path(), 42, false}};
    require_throws<std::bad_alloc>([&] { RunWriter writer{run, integer_schema(), tiny, 64}; },
                                  "writer buffer ignored budget");
    require(fs::file_size(run.path()) == 0 && tiny.memory().used_bytes() == 0,
            "failed constructor modified file or leaked budget");
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    RunWriter writer{run, integer_schema(), context, 64};
    auto occupied = context.memory().reserve(context.memory().remaining_bytes());
    require_throws<std::bad_alloc>([&] { writer.append(Row{{Value{1}}}); }, "encoded row ignored budget");
    require(context.memory().used_bytes() == occupied.bytes(), "failed append retained writer buffer");
    require_throws<std::logic_error>([&] { (void)writer.finish(); }, "failed writer was finalized");
    occupied.reset();
    require(context.memory().used_bytes() == 0, "failed append leaked allocations");
}

// A pending interrupt stops a writer or reader at its next block, failing it for good and freeing its buffers.
void test_interrupts_stop_run_files_at_a_block() {
    TemporaryDirectory directory;
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    for (const bool finishing : {false, true}) {
        auto run = TempRunFile::create(directory.path());
        RunWriter writer{run, integer_schema(), context, 64};
        writer.append(Row{{Value{1}}});
        request_interrupt(SIGINT);
        // Appending fills the 64-byte buffer within a few rows, and finishing writes out what it holds.
        require_throws<Interrupted>([&] {
            if (finishing) {
                (void)writer.finish();
                return;
            }
            for (int i = 0; i < 64; i++) {
                writer.append(Row{{Value{i}}});
            }
        }, "a run file write ignored a pending interrupt");
        clear_interrupt();
        require(context.memory().used_bytes() == 0, "an interrupted writer kept its buffers");
        require_throws<std::logic_error>([&] { (void)writer.finish(); }, "an interrupted writer went on");
    }
    auto run = TempRunFile::create(directory.path());
    {
        RunWriter writer{run, integer_schema(), context, 64};
        for (int i = 0; i < 64; i++) {
            writer.append(Row{{Value{i}}});
        }
        (void)writer.finish();
    }
    RunReader reader{run.path(), integer_schema(), context, 32};
    request_interrupt(SIGINT);
    Row output;
    require_throws<Interrupted>([&] {
        while (reader.next(output)) {
        }
    }, "a run file read ignored a pending interrupt");
    clear_interrupt();
    output = Row{};
    require(context.memory().used_bytes() == 0, "an interrupted reader kept its buffers");
    require_throws<std::logic_error>([&] { (void)reader.next(output); }, "an interrupted reader went on");
    reader.close();
}

void test_bookkeeping_is_charged_while_open() {
    TemporaryDirectory directory;
    auto run = TempRunFile::create(directory.path());
    const auto path_length = run.path().native().size();
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    require(RunWriter::metadata_bytes(integer_schema(), path_length) > 0 &&
            RunReader::metadata_bytes(integer_schema(), path_length) > 0, "bookkeeping estimates must be positive");
    {
        RunWriter writer{run, integer_schema(), context, 64};
        require(context.memory().used_bytes() >= 64 + RunWriter::metadata_bytes(integer_schema(), path_length),
                "open writer did not charge its bookkeeping");
        writer.append(Row{{Value{1}}});
        (void)writer.finish();
        require(context.memory().used_bytes() == 0, "finished writer kept its bookkeeping charge");
    }
    RunReader reader{run.path(), integer_schema(), context, 64};
    require(context.memory().used_bytes() >= 64 + RunReader::metadata_bytes(integer_schema(), path_length),
            "open reader did not charge its bookkeeping");
    reader.close();
    require(context.memory().used_bytes() == 0, "closed reader kept its bookkeeping charge");
}

void test_reader_exact_budget_boundaries() {
    TemporaryDirectory directory;
    auto run = TempRunFile::create(directory.path());
    const Schema schema{{{"text", DataType::String}}};
    const Row expected{{Value{std::string(4096, 'x')}}};
    std::size_t peak = 0;
    {
        ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
        RunWriter writer{run, schema, context, 17};
        writer.append(expected);
        (void)writer.finish();
    }
    {
        ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
        RunReader reader{run.path(), schema, context, 17};
        Row output;
        require(reader.next(output), "calibration row missing");
        peak = context.memory().peak_bytes();
    }
    for (auto limit : {peak - 1, peak, peak + 1}) {
        ExecutionContext context{ExecutionOptions{limit, directory.path(), 42, false}};
        RunReader reader{run.path(), schema, context, 17};
        Row output{{Value{"sentinel"}}};
        if (limit < peak) {
            require_throws<std::bad_alloc>([&] { (void)reader.next(output); }, "reader exceeded exact fit budget");
            check_row(output, Row{{Value{"sentinel"}}});
            require(context.memory().used_bytes() == 0, "partial read/decode leaked memory");
        } else {
            require(reader.next(output), "exact-fit read failed");
            check_row(output, expected);
            require(!reader.next(output), "exact-fit run did not finish");
            output = Row{};
            require(context.memory().used_bytes() == 0, "successful read leaked memory");
        }
        require(context.memory().peak_bytes() <= limit, "reader exceeded budget");
    }
}

void test_physical_truncation_after_open() {
    TemporaryDirectory directory;
    auto run = TempRunFile::create(directory.path());
    write_bytes(run.path(), integer_fixture());
    ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
    RunReader reader{run.path(), integer_schema(), context, 1};
    // External mutation violates the normal contract, but this still exercises a short physical read.
    fs::resize_file(run.path(), 15);
    Row output{{Value{99}}};
    require_throws<std::invalid_argument>([&] { (void)reader.next(output); }, "short physical read accepted");
    check_row(output, Row{{Value{99}}});
    require(context.memory().used_bytes() == 0, "short physical read leaked memory");
}

#if defined(__unix__) || defined(__APPLE__)
void test_physical_write_and_finish_failure() {
    for (bool fail_on_finish : {false, true}) {
        const auto child = fork();
        require(child >= 0, "cannot fork isolated I/O failure test");
        if (child == 0) {
            int result = 0;
            try {
                TemporaryDirectory directory;
                auto run = TempRunFile::create(directory.path());
                ExecutionContext context{ExecutionOptions{65536, directory.path(), 42, false}};
                const Schema schema{{{"s", DataType::String}}};
                RunWriter writer{run, schema, context, 4096};
                if (fail_on_finish) {
                    writer.append(Row{{Value{"small"}}});
                }
                struct rlimit limit{};
                require(getrlimit(RLIMIT_FSIZE, &limit) == 0, "cannot read file size limit");
                limit.rlim_cur = fail_on_finish ? 0 : 5;
                require(std::signal(SIGXFSZ, SIG_IGN) != SIG_ERR, "cannot ignore file size signal");
                require(setrlimit(RLIMIT_FSIZE, &limit) == 0, "cannot set child file size limit");
                require_throws<fs::filesystem_error>([&] {
                    if (fail_on_finish) {
                        (void)writer.finish();
                    } else {
                        writer.append(Row{{Value{std::string(8192, 'x')}}});
                    }
                }, "physical write failure not reported");
                require(context.memory().used_bytes() == 0, "write failure leaked buffers");
                require(context.stats().bytes_written == (fail_on_finish ? 0u : 5u),
                        "partial physical write bytes were not counted");
                require_throws<std::logic_error>([&] { (void)writer.finish(); }, "failed writer resumed");
            } catch (...) {
                result = 1;
            }
            _exit(result);
        }
        int status = 0;
        pid_t waited;
        do {
            waited = waitpid(child, &status, 0);
        } while (waited < 0 && errno == EINTR);
        require(waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
                "isolated physical write failure test failed");
    }
}
#endif

}

int main() {
    return rqe::test::run_tests({
        {"empty wire fixture and lifecycle", test_empty_wire_fixture},
        {"round trip across buffers and metrics", test_round_trip_across_buffers_and_metrics},
        {"checked v2 size limits", test_sizing_limits},
        {"intermediate file size bounds", test_intermediate_file_size_bounds},
        {"zero-column row is not footer", test_zero_column_row_is_not_footer},
        {"key offset wire format", test_key_offset_wire_format},
        {"key offsets round trip", test_key_offsets_round_trip},
        {"truncation at every byte and trailing data", test_truncation_at_every_byte_and_trailing_data},
        {"header/schema/length/checksum/footer corruption", test_header_schema_lengths_checksum_and_footer_corruption},
        {"failed read preserves output", test_failure_preserves_output_and_is_terminal},
        {"unfinished write and early read close", test_unfinished_writer_and_early_reader_close},
        {"invalid options preserve files", test_invalid_options_and_nonempty_output_are_nondestructive},
        {"writer budget failure cleanup", test_writer_budget_failure_cleanup},
        {"interrupts stop run files at a block", test_interrupts_stop_run_files_at_a_block},
        {"bookkeeping is charged while open", test_bookkeeping_is_charged_while_open},
        {"reader exact budget boundaries", test_reader_exact_budget_boundaries},
        {"short physical read", test_physical_truncation_after_open},
#if defined(__unix__) || defined(__APPLE__)
        {"physical write/finish failures", test_physical_write_and_finish_failure},
#endif
    });
}
