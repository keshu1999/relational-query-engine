#include "rqe/execution/execution_context.hpp"
#include "rqe/sort/loser_tree.hpp"
#include "rqe/sort/row_comparator.hpp"
#include "rqe/storage/modeled_device.hpp"
#include "rqe/storage/row_codec.hpp"
#include "rqe/storage/run_file.hpp"
#include "common/file_helpers.hpp"
#include "common/test_helpers.hpp"

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace {
using namespace rqe;
using rqe::test::TemporaryDirectory;
using rqe::test::require;
using rqe::test::require_throws;
namespace fs = std::filesystem;

Schema mixed_schema() {
    return Schema{{{"i", DataType::Int64, true}, {"d", DataType::Double, true},
                   {"b", DataType::Boolean, true}, {"s", DataType::String, true}}};
}

// Values chosen to meet every ordering rule: NULLs, signed zeros, infinities, NaN, and extreme integers.
// Strings differ only in high bytes, length or an embedded NUL.
Row mixed_row(std::mt19937_64& random) {
    const std::int64_t integers[] = {std::numeric_limits<std::int64_t>::min(), -1, 0, 1, 7,
                                     std::numeric_limits<std::int64_t>::max()};
    const double reals[] = {-std::numeric_limits<double>::infinity(), -1.5, -0.0, 0.0, 2.25,
                            std::numeric_limits<double>::infinity(), std::nan("")};
    const std::string texts[] = {"", "a", "ab", std::string{"a\0b", 3}, "\x7f", "\x80", "\xff", "\xff\xff", "b"};
    const auto pick = [&](std::size_t count) { return static_cast<std::size_t>(random() % count); };
    const auto maybe_null = [&](Value value, DataType type) { return pick(6) == 0 ? Value::null(type) : value; };
    return Row{{maybe_null(Value{integers[pick(std::size(integers))]}, DataType::Int64),
                maybe_null(Value{reals[pick(std::size(reals))]}, DataType::Double),
                maybe_null(Value{pick(2) == 0}, DataType::Boolean),
                maybe_null(Value{texts[pick(std::size(texts))]}, DataType::String)}};
}

// The in-place comparison must order every pair of encoded rows exactly as the comparator orders the rows.
void test_encoded_keys_order_as_the_comparator() {
    const Schema schema = mixed_schema();
    const std::vector<SortKey> keys{
        {KeyColumn{0}},
        {KeyColumn{1}},
        {KeyColumn{3, SortDirection::Descending, NullOrder::First}},
        {KeyColumn{2, SortDirection::Descending}, KeyColumn{1, SortDirection::Ascending, NullOrder::First}},
        {KeyColumn{3}, KeyColumn{0, SortDirection::Descending}, KeyColumn{1}, KeyColumn{2}},
    };
    std::mt19937_64 random{764};
    ExecutionContext context{ExecutionOptions{1 << 20, fs::temp_directory_path(), 42, false}};
    std::vector<Row> rows;
    std::vector<EncodedRow> encoded;
    for (int i = 0; i < 300; i++) {
        rows.push_back(mixed_row(random));
        encoded.push_back(RowCodec::encode(rows.back(), schema, context.memory()));
    }
    for (const auto& key : keys) {
        ExecutionStats stats;
        const RowComparator comparator{schema, key, stats};
        for (std::size_t a = 0; a < rows.size(); a++) {
            for (std::size_t b = 0; b < rows.size(); b += 7) {
                const auto order = RowCodec::compare_keys(encoded[a], encoded[b], schema, key);
                require(order && *order == comparator.compare(rows[a], rows[b]),
                        "encoded keys ordered differently from the comparator");
            }
        }
    }
    require(context.stats().row_comparisons == 0, "the in-place comparison counted comparisons");
    const std::vector<std::byte> truncated(encoded[0].begin(), encoded[0].begin() + 5);
    require(!RowCodec::compare_keys(truncated, encoded[1], schema, keys[0]) &&
            !RowCodec::compare_keys(encoded[1], truncated, schema, keys[0]), "a malformed record was ordered");
    require(!RowCodec::compare_keys(encoded[0], encoded[1], schema, SortKey{KeyColumn{9}}),
            "a key beyond the schema was ordered");
}

Schema run_schema() {
    return Schema{{{"key", DataType::Int64}, {"input", DataType::Int64}, {"pad", DataType::String}}};
}

// Writes runs whose keys rise with gaps and ties, of lengths that end their blocks at different keys, and returns them in merge order.
// With a shared end, every run ends with the largest key, so no run ends before the merge's last rows.
std::vector<TempRunFile> write_runs(const fs::path& directory, ExecutionContext& context, std::size_t runs,
                                    std::size_t rows_per_run, bool shared_end = false) {
    std::vector<TempRunFile> files;
    std::mt19937_64 random{runs * 1000 + rows_per_run};
    for (std::size_t run = 0; run < runs; run++) {
        files.push_back(TempRunFile::create(directory));
        RunWriter writer{files.back(), run_schema(), context, 4096};
        std::int64_t key = static_cast<std::int64_t>(random() % 50);
        const std::size_t length = rows_per_run / 2 + static_cast<std::size_t>(random() % rows_per_run);
        for (std::size_t row = 0; row < length; row++) {
            key += static_cast<std::int64_t>(random() % (3 + run % 4));
            writer.append(Row{{Value{key}, Value{static_cast<std::int64_t>(run)},
                               Value{std::string(20 + random() % 60, 'p')}}});
        }
        if (shared_end) {
            writer.append(Row{{Value{std::numeric_limits<std::int64_t>::max()}, Value{static_cast<std::int64_t>(run)},
                               Value{std::string{"end"}}}});
        }
        (void)writer.finish();
    }
    return files;
}

// Reads one run, telling its read-ahead when the run ends, as Sort's merge inputs do, and counting the runs that ended.
class ReaderSource final : public MergeSource {
public:
    ReaderSource(const fs::path& path, ExecutionContext& context, std::size_t buffer, ReadAhead* read_ahead,
                 std::size_t index, std::size_t* ended = nullptr)
        : read_ahead_(read_ahead), ended_(ended) {
        if (read_ahead) {
            reader_.emplace(path, run_schema(), context, *read_ahead, index);
        } else {
            reader_.emplace(path, run_schema(), context, buffer);
        }
    }
    bool next(Row& output) override {
        const bool more = reader_->next(output);
        if (!more && !done_) {
            done_ = true;
            if (read_ahead_) {
                read_ahead_->finish_input();
            }
            if (ended_) {
                (*ended_)++;
            }
        }
        return more;
    }

private:
    ReadAhead* read_ahead_;
    std::size_t* ended_;
    bool done_ = false;
    std::optional<RunReader> reader_;
};

// A merged row as text, which holds no budgeted memory.
std::string row_text(const Row& row) {
    return std::to_string(std::get<std::int64_t>(row.value(0).storage())) + '|' +
           std::to_string(std::get<std::int64_t>(row.value(1).storage())) + '|' +
           std::to_string(std::get<ValueString>(row.value(2).storage()).size());
}

struct Merged {
    std::vector<std::string> rows;
    std::uint64_t bytes_read = 0;
    std::uint64_t row_comparisons = 0;
    ReadAheadMetrics metrics;
};

// Merges the runs with plain readers of buffer bytes, or with readers that share a read-ahead of that plan and spares buffers.
// It checks that the memory comes back.
Merged merge_runs(const std::vector<TempRunFile>& files, const fs::path& directory, std::size_t buffer,
                  std::size_t spares) {
    ExecutionContext context{ExecutionOptions{64 << 20, directory, 42, false}};
    const Schema schema = run_schema();
    const SortKey key{KeyColumn{0}};
    const RowComparator comparator{schema, key, context.stats()};
    Merged merged;
    {
        std::optional<ReadAhead> read_ahead;
        if (spares > 0) {
            read_ahead.emplace(schema, key, context, files.size(), buffer, spares);
        }
        std::vector<std::unique_ptr<MergeSource>> sources;
        for (std::size_t i = 0; i < files.size(); i++) {
            sources.push_back(std::make_unique<ReaderSource>(files[i].path(), context, buffer,
                                                             read_ahead ? &*read_ahead : nullptr, i));
        }
        LoserTree tree{std::move(sources), comparator, context.memory(), false};
        if (read_ahead) {
            read_ahead->start();
        }
        Row row;
        while (tree.next(row)) {
            merged.rows.push_back(row_text(row));
        }
        if (read_ahead) {
            merged.metrics = read_ahead->metrics();
        }
    }
    merged.bytes_read = context.stats().bytes_read;
    merged.row_comparisons = context.stats().row_comparisons;
    require(context.memory().used_bytes() == 0, "a merge kept memory after its readers and read-ahead closed");
    return merged;
}

// Reading ahead must not change what a merge returns or how much it reads and compares.
// Forecasts are exact, so while no run has ended every block after a run's first is read ahead before the run needs it.
// The runs share their last key, so only a footer that a run's last record leaves to the next block can come after a run ended.
void test_read_ahead_merges_exactly_like_plain_readers() {
    const TemporaryDirectory directory;
    ExecutionContext setup{ExecutionOptions{64 << 20, directory.path(), 42, false}};
    for (const std::size_t runs : {1, 2, 5, 17}) {
        const auto files = write_runs(directory.path(), setup, runs, 900, true);
        for (const std::size_t buffer : {4096, 6000, 32768}) {
            const auto plain = merge_runs(files, directory.path(), buffer, 0);
            for (const std::size_t spares : {1, 2, 4}) {
                const auto ahead = merge_runs(files, directory.path(), buffer, spares);
                require(ahead.rows == plain.rows, "read-ahead changed the merged rows");
                require(ahead.bytes_read == plain.bytes_read && ahead.row_comparisons == plain.row_comparisons,
                        "read-ahead changed the bytes read or the merge's comparisons");
                require(ahead.metrics.demand_blocks >= runs && ahead.metrics.demand_blocks <= 2 * runs - 1,
                        "a block after a run's first was read on demand before any run ended");
                require(ahead.metrics.prefetched_blocks > 0, "nothing was read ahead");
            }
        }
    }
}

// Closing a merge early waits for blocks still being read, counts them as read, and gives back every buffer.
// Closed right after it starts, a merge has read each input's first block and has a block in flight for each spare.
void test_early_close_with_blocks_in_flight() {
    const TemporaryDirectory directory;
    ExecutionContext setup{ExecutionOptions{64 << 20, directory.path(), 42, false}};
    const auto files = write_runs(directory.path(), setup, 6, 2000);
    ExecutionOptions options{64 << 20, directory.path(), 42, false};
    // A slow modeled device keeps the background reads in flight when the merge stops.
    options.device_latency_seconds = 0.002;
    options.device_bandwidth_bytes_per_second = 50e6;
    const Schema schema = run_schema();
    const SortKey key{KeyColumn{0}};
    constexpr std::size_t spares = 3;
    for (const int stop_after : {0, 1, 500}) {
        ExecutionContext context{options};
        const RowComparator comparator{schema, key, context.stats()};
        std::size_t buffer = 0;
        {
            ReadAhead read_ahead{schema, key, context, files.size(), 4096, spares};
            buffer = read_ahead.buffer_bytes();
            std::vector<std::unique_ptr<MergeSource>> sources;
            for (std::size_t i = 0; i < files.size(); i++) {
                sources.push_back(std::make_unique<ReaderSource>(files[i].path(), context, 4096, &read_ahead, i));
            }
            LoserTree tree{std::move(sources), comparator, context.memory(), false};
            read_ahead.start();
            Row row;
            for (int i = 0; i < stop_after; i++) {
                require(tree.next(row), "merge ended early");
            }
        }
        require(context.memory().used_bytes() == 0, "an early close kept buffers");
        require(stop_after != 0 || context.stats().bytes_read == (files.size() + spares) * buffer,
                "an early close did not count the blocks in flight as read");
    }
}

// A block read ahead from a file that shrank under its reader fails when the reader takes it, not on the background thread.
void test_failed_block_fails_its_reader() {
    const TemporaryDirectory directory;
    ExecutionContext setup{ExecutionOptions{64 << 20, directory.path(), 42, false}};
    const auto files = write_runs(directory.path(), setup, 1, 3000);
    ExecutionContext context{ExecutionOptions{64 << 20, directory.path(), 42, false}};
    const Schema schema = run_schema();
    const SortKey key{KeyColumn{0}};
    {
        ReadAhead read_ahead{schema, key, context, 1, 8192, 1};
        RunReader reader{files[0].path(), schema, context, read_ahead, 0};
        fs::resize_file(files[0].path(), read_ahead.buffer_bytes());
        read_ahead.start();
        Row row;
        require_throws<std::invalid_argument>([&] {
            while (reader.next(row)) {
            }
        }, "a short background read was accepted");
    }
    require(context.memory().used_bytes() == 0, "a failed read-ahead kept buffers");
}

// Readers beyond the inputs a read-ahead was made for read on demand, and a plan that leaves no buffer is rejected.
void test_extra_readers_and_invalid_plans() {
    const TemporaryDirectory directory;
    ExecutionContext setup{ExecutionOptions{64 << 20, directory.path(), 42, false}};
    const auto files = write_runs(directory.path(), setup, 3, 1500);
    const auto plain = merge_runs(files, directory.path(), 4096, 0);
    ExecutionContext context{ExecutionOptions{64 << 20, directory.path(), 42, false}};
    const Schema schema = run_schema();
    const SortKey key{KeyColumn{0}};
    const RowComparator comparator{schema, key, context.stats()};
    {
        ReadAhead read_ahead{schema, key, context, 1, 4096, 2};
        std::vector<std::unique_ptr<MergeSource>> sources;
        for (std::size_t i = 0; i < files.size(); i++) {
            sources.push_back(std::make_unique<ReaderSource>(files[i].path(), context, 4096, &read_ahead, i));
        }
        LoserTree tree{std::move(sources), comparator, context.memory(), false};
        read_ahead.start();
        std::size_t count = 0;
        Row row;
        while (tree.next(row)) {
            require(count < plain.rows.size() && row_text(row) == plain.rows[count++], "an extra reader changed the merge");
        }
        require(count == plain.rows.size() && read_ahead.metrics().demand_blocks == 1,
                "readers beyond the slots changed the merge or were counted");
    }
    require_throws<std::invalid_argument>([&] { ReadAhead invalid{schema, key, context, 0, 4096, 1}; },
                                          "a read-ahead without inputs was accepted");
    require(ReadAhead::split_buffer_bytes(1, 64, 1) == 0, "a plan too small for the bookkeeping left a buffer");
    require_throws<std::invalid_argument>([&] { ReadAhead invalid{schema, key, context, 1, 64, 1}; },
                                          "a read-ahead whose plan leaves no buffer was accepted");
    require(context.memory().used_bytes() == 0, "read-ahead kept memory");
}

// Spares come out of the planned buffers, so read-ahead starts below reading on demand and never raises the peak.
// When a run ends, the spares its planned buffer paid for are freed once idle, and each block an input takes frees one.
// So within as many blocks as there are spares the excess is gone.
// From then on read-ahead holds no more than reading on demand, and once every run has ended only its bookkeeping remains.
void test_memory_never_exceeds_reading_on_demand() {
    const TemporaryDirectory directory;
    ExecutionContext setup{ExecutionOptions{64 << 20, directory.path(), 42, false}};
    const auto files = write_runs(directory.path(), setup, 7, 3000);
    const Schema schema = run_schema();
    const SortKey key{KeyColumn{0}};
    for (const std::size_t planned : {8192, 32768}) {
        ExecutionContext plain_context{ExecutionOptions{64 << 20, directory.path(), 42, false}};
        ExecutionContext ahead_context{ExecutionOptions{64 << 20, directory.path(), 42, false}};
        const RowComparator plain_comparator{schema, key, plain_context.stats()};
        const RowComparator ahead_comparator{schema, key, ahead_context.stats()};
        constexpr std::size_t spares = 4;
        ReadAhead read_ahead{schema, key, ahead_context, files.size(), planned, spares};
        std::size_t ended = 0;
        std::vector<std::unique_ptr<MergeSource>> plain_sources;
        std::vector<std::unique_ptr<MergeSource>> ahead_sources;
        for (std::size_t i = 0; i < files.size(); i++) {
            plain_sources.push_back(std::make_unique<ReaderSource>(files[i].path(), plain_context, planned, nullptr, i));
            ahead_sources.push_back(std::make_unique<ReaderSource>(files[i].path(), ahead_context, planned, &read_ahead, i,
                                                                   &ended));
        }
        LoserTree plain{std::move(plain_sources), plain_comparator, plain_context.memory(), false};
        LoserTree ahead{std::move(ahead_sources), ahead_comparator, ahead_context.memory(), false};
        read_ahead.start();
        Row plain_row;
        Row ahead_row;
        bool more = true;
        std::size_t seen_ended = 0;
        std::uint64_t taken_at_end = 0;
        while (more) {
            more = plain.next(plain_row);
            require(ahead.next(ahead_row) == more && (!more || row_text(ahead_row) == row_text(plain_row)),
                    "the merges diverged");
            if (ended != seen_ended) {
                seen_ended = ended;
                taken_at_end = read_ahead.metrics().prefetched_blocks;
            }
            const bool settled = seen_ended == 0 || read_ahead.metrics().prefetched_blocks >= taken_at_end + spares;
            const std::size_t allowance = seen_ended == files.size() ? ReadAhead::bookkeeping_bytes(files.size(), spares) : 0;
            require(!settled || ahead_context.memory().used_bytes() <= plain_context.memory().used_bytes() + allowance,
                    "read-ahead held more memory than reading on demand once its spares were idle");
            require(ahead_context.memory().used_bytes() <= plain_context.memory().peak_bytes(),
                    "read-ahead rose above the peak of reading on demand");
        }
        require(ahead_context.memory().peak_bytes() <= plain_context.memory().peak_bytes(),
                "read-ahead raised peak memory");
    }
}

// Each modeled transfer lasts at least its latency plus its size over the bandwidth, and transfers wait for the ones before them.
void test_modeled_device_serves_one_transfer_at_a_time() {
    ModeledDevice device{0.003, 1e6};
    const auto start = std::chrono::steady_clock::now();
    device.finish(start, 2000);
    const auto first = std::chrono::steady_clock::now() - start;
    device.finish(start, 2000);
    const auto second = std::chrono::steady_clock::now() - start;
    require(first >= std::chrono::milliseconds{5} && second >= std::chrono::milliseconds{10},
            "a modeled transfer finished early");
    struct Parameters { double latency; double bandwidth; };
    const Parameters invalid[] = {{-1.0, 1.0}, {0.0, 0.0}, {std::nan(""), 1.0}, {3601.0, 1e6}, {0.0, 0.5},
                                  {0.0, std::numeric_limits<double>::infinity()}};
    for (const auto& parameters : invalid) {
        require_throws<std::invalid_argument>([&] { ModeledDevice rejected{parameters.latency, parameters.bandwidth}; },
                                              "an invalid modeled device was accepted");
    }
    ExecutionOptions options;
    require(!ExecutionContext{options}.device(), "a context without a device model has a device");
    options.device_bandwidth_bytes_per_second = 2e8;
    require(ExecutionContext{options}.device() != nullptr, "a context with a device model has no device");
    options.device_latency_seconds = -1;
    require_throws<std::invalid_argument>([&] { ExecutionContext invalid{options}; },
                                          "a negative device latency was accepted");
}

}

int main() {
    return rqe::test::run_tests({
        {"encoded keys order as the comparator", test_encoded_keys_order_as_the_comparator},
        {"read-ahead merges exactly like plain readers", test_read_ahead_merges_exactly_like_plain_readers},
        {"early close with blocks in flight", test_early_close_with_blocks_in_flight},
        {"failed block fails its reader", test_failed_block_fails_its_reader},
        {"extra readers and invalid plans", test_extra_readers_and_invalid_plans},
        {"memory never exceeds reading on demand", test_memory_never_exceeds_reading_on_demand},
        {"modeled device serves one transfer at a time", test_modeled_device_serves_one_transfer_at_a_time},
    });
}
