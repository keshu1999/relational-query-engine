#include "rqe/storage/run_file.hpp"
#include "rqe/execution/interrupt.hpp"
#include "rqe/storage/modeled_device.hpp"
#include "rqe/storage/row_codec.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <span>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace rqe {

namespace {

constexpr std::array magic{
    std::byte{0x52},
    std::byte{0x51},
    std::byte{0x45},
    std::byte{0x46}
};
constexpr std::byte version{2};
// A record's length word keeps its row's key offset plus one in the top byte, or zero when the offset is unknown.
constexpr int offset_shift = 56;
constexpr std::uint64_t length_mask = (std::uint64_t{1} << offset_shift) - 1;
constexpr std::size_t unknown_offset = static_cast<std::size_t>(-1);
constexpr std::size_t word_bytes = 8;
constexpr std::uint64_t footer_bytes = 3 * word_bytes;
constexpr std::uint64_t checksum_bytes = word_bytes;
constexpr std::uint64_t minimum_row_bytes = 13;
// Covers the budget's header on each allocation, with margin.
constexpr std::size_t allocation_header_bound = 64;

std::uint8_t type_tag(DataType type) {
    switch (type) {
        case DataType::Int64: return 1;
        case DataType::Double: return 2;
        case DataType::Boolean: return 3;
        case DataType::String: return 4;
    }
    throw std::invalid_argument("Run file: unsupported schema type");
}

const Schema& checked_schema(const Schema& schema) {
    for (std::size_t i = 0; i < schema.column_count(); i++) {
        (void)type_tag(schema.column(i).type);
    }
    return schema;
}

std::uint64_t checked_add(std::uint64_t value, std::uint64_t amount) {
    if (amount > std::numeric_limits<std::uint64_t>::max() - value) {
        throw std::overflow_error("Run file: counter overflow");
    }
    return value + amount;
}

void check_record_length(std::uint64_t length) {
    if (length > length_mask) {
        throw std::length_error("Run file: row too large");
    }
    if (length < minimum_row_bytes) {
        throw std::length_error("Run file: row too short");
    }
}

std::uint64_t checksum(std::span<const std::byte> bytes) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (auto byte : bytes) {
        hash = (hash ^ std::to_integer<std::uint8_t>(byte)) * 1099511628211ULL;
    }
    return hash;
}

// FNV-1a over a record's encoded row followed by its offset byte, so a damaged offset fails the check like a damaged row.
std::uint64_t record_checksum(std::span<const std::byte> encoded, std::uint64_t offset_code) {
    return (checksum(encoded) ^ offset_code) * 1099511628211ULL;
}

class BufferedFile;
struct ReadAheadState;

// One block the background thread reads, which it writes only while the block is queued and its reader reads back once it is finished.
struct Prefetch {
    std::FILE* stream = nullptr;
    std::byte* data = nullptr;
    std::size_t count = 0;
    std::size_t result = 0;
    int error = 0;
    bool failed = false;
    bool finished = false;
};

// What read-ahead keeps for one open reader of its merge.
struct ReadAheadInput {
    ReadAheadState* owner = nullptr;
    // The reader's file, or nullptr while the slot is free.
    BufferedFile* file = nullptr;
    // The merge input the reader serves, which settles forecasts that tie as the merge settles tied keys.
    std::size_t index = 0;
    // Whether a spare buffer is receiving the file's next block, and which spare.
    bool pending = false;
    std::size_t spare = 0;
    Prefetch request;
    // Whether a block arrived after the forecast was taken.
    bool refilled = true;
    // The encoded row of the last record whole in the buffer, or empty when the next record already runs past it.
    std::span<const std::byte> forecast;
};

// One explicit budgeted buffer, with stdio's own data buffering disabled.
class BufferedFile {
public:
    // The owner's bookkeeping estimate is charged with the buffer and released with it when the file closes.
    BufferedFile(const std::filesystem::path& path, const RunIO& io,
                 std::size_t buffer_bytes, bool writing, std::size_t metadata_bytes)
        : path_(path), io_(io), buffer_(BudgetAllocator<std::byte>{io.context.memory()}),
          writing_(writing) {
        if (buffer_bytes == 0 || path.empty() ||
            path.native().find(std::filesystem::path::value_type{}) != std::filesystem::path::string_type::npos) {
            throw std::invalid_argument("Run file: invalid path or zero buffer size");
        }
        if (!std::filesystem::is_regular_file(path)) {
            throw std::filesystem::filesystem_error("Run file must be a regular file", path,
                                                    std::make_error_code(std::errc::invalid_argument));
        }
        const auto size = std::filesystem::file_size(path);
        if (size > std::numeric_limits<std::uint64_t>::max()) {
            throw std::length_error("Run file is too large");
        }
        size_ = static_cast<std::uint64_t>(size);
        if (writing && size_ != 0) {
            throw std::invalid_argument("RunWriter requires an empty temporary file");
        }
        // Reserve memory before opening the file.
        metadata_ = io.context.memory().reserve(metadata_bytes);
        buffer_.resize(buffer_bytes);
        errno = 0;
#ifdef _WIN32
        stream_ = ::_wfopen(path.c_str(), writing ? L"r+b" : L"rb");
#else
        stream_ = std::fopen(path.c_str(), writing ? "r+b" : "rb");
#endif
        if (!stream_) {
            io_error("Cannot open run file", errno);
        }
        if (std::setvbuf(stream_, nullptr, _IONBF, 0) != 0) {
            const int error = errno;
            abort();
            io_error("Cannot disable implicit run buffering", error);
        }
    }

    ~BufferedFile() { abort(); }
    BufferedFile(const BufferedFile&) = delete;
    BufferedFile& operator=(const BufferedFile&) = delete;

    void write(std::span<const std::byte> bytes) {
        while (!bytes.empty()) {
            const auto count = std::min(bytes.size(), buffer_.size() - end_);
            std::memcpy(buffer_.data() + end_, bytes.data(), count);
            end_ += count;
            bytes = bytes.subspan(count);
            if (end_ == buffer_.size()) {
                flush();
            }
        }
    }

    // A reader that reads ahead passes its input, so a block already read ahead replaces the empty buffer.
    void read(std::span<std::byte> bytes, ReadAheadInput* input = nullptr) {
        if (bytes.size() > remaining()) {
            throw std::invalid_argument("Run file: truncated record");
        }
        while (!bytes.empty()) {
            if (begin_ == end_) {
                fill(input);
            }
            const auto count = std::min(bytes.size(), end_ - begin_);
            std::memcpy(bytes.data(), buffer_.data() + begin_, count);
            begin_ += count;
            position_ += count;
            bytes = bytes.subspan(count);
        }
    }

    void write_integer(std::uint64_t value) {
        std::array<std::byte, word_bytes> bytes{};
        for (auto& byte : bytes) {
            byte = static_cast<std::byte>(value & 0xff);
            value >>= 8;
        }
        write(bytes);
    }

    std::uint64_t read_integer(ReadAheadInput* input = nullptr) {
        std::array<std::byte, word_bytes> bytes{};
        read(bytes, input);
        std::uint64_t value = 0;
        for (int i = 0; i < 8; i++) {
            value |= std::uint64_t{std::to_integer<std::uint8_t>(bytes[i])} << (8 * i);
        }
        return value;
    }

    std::uint64_t remaining() const noexcept { return size_ - position_; }
    std::uint64_t size() const noexcept { return size_; }
    std::uint64_t transferred() const noexcept { return transferred_; }
    ExecutionContext& context() const noexcept { return io_.context; }
    // The buffered bytes not yet read, which begin at a record boundary between a reader's records.
    std::span<const std::byte> buffered() const noexcept { return {buffer_.data() + begin_, end_ - begin_}; }
    bool more_to_transfer() const noexcept { return transferred_ < size_; }

    // Queues the next block for the background thread to read into a spare buffer the size of this one.
    void prefetch(ReadAheadInput& input, std::size_t spare, EncodedRow& buffer) noexcept {
        input.request = Prefetch{stream_, buffer.data(),
                                 static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), size_ - transferred_))};
        input.spare = spare;
        input.pending = true;
    }

    void verify_end() {
        if (remaining() != 0) {
            throw std::invalid_argument("Run file: trailing bytes");
        }
        auto* tier_device = io_.transfers ? io_.device : nullptr;
        const auto start = tier_device ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        errno = 0;
        const int extra = std::fgetc(stream_);
        if (extra != EOF) {
            record_read(1);
            if (tier_device) {
                tier_device->finish(start, 1);
            }
            throw std::invalid_argument("Run file changed while reading");
        }
        if (std::ferror(stream_)) {
            io_error("Cannot read run footer", errno);
        }
    }

    void close() {
        if (!stream_) {
            return;
        }
        if (writing_) {
            flush();
            errno = 0;
            if (std::fflush(stream_) != 0) {
                io_error("Cannot flush run file", errno);
            }
        }
        auto* stream = std::exchange(stream_, nullptr);
        release_buffer();
        errno = 0;
        if (std::fclose(stream) != 0) {
            io_error("Cannot close run file", errno);
        }
    }

    void abort() noexcept {
        if (stream_) {
            std::fclose(std::exchange(stream_, nullptr));
        }
        release_buffer();
    }

private:
    [[noreturn]] void io_error(const char* message, int error) const {
        throw std::filesystem::filesystem_error(message, path_,
            error ? std::error_code{error, std::generic_category()} : std::make_error_code(std::errc::io_error));
    }

    void release_buffer() noexcept {
        EncodedRow empty{buffer_.get_allocator()};
        buffer_.swap(empty);
        begin_ = end_ = 0;
        metadata_.reset();
    }

    void record_read(std::size_t count) {
        context().stats().bytes_read = checked_add(context().stats().bytes_read, count);
        if (io_.transfers && count > 0) {
            io_.transfers->bytes_read = checked_add(io_.transfers->bytes_read, count);
            ++io_.transfers->read_blocks;
        }
    }

    // Each block written checks for a pending interrupt, so work that spills stops soon after Ctrl-C and its files are removed.
    void flush() {
        check_interrupt();
        std::size_t offset = 0;
        const auto start = std::chrono::steady_clock::now();
        while (offset < end_) {
            errno = 0;
            const auto count = std::fwrite(buffer_.data() + offset, 1, end_ - offset, stream_);
            const int error = errno;
            transferred_ = checked_add(transferred_, count);
            context().stats().bytes_written = checked_add(context().stats().bytes_written, count);
            if (io_.transfers && count > 0) {
                io_.transfers->bytes_written = checked_add(io_.transfers->bytes_written, count);
                if (offset == 0) {
                    ++io_.transfers->written_blocks;
                }
            }
            if (count == 0 || std::ferror(stream_)) {
                if (io_.transfers && io_.device && offset + count > 0) {
                    io_.device->finish(start, offset + count);
                }
                io_error("Cannot write run file", error);
            }
            offset += count;
        }
        if (io_.device && (end_ || !io_.transfers)) {
            io_.device->finish(start, end_);
        }
        end_ = 0;
    }

    // Each block read checks as well, so a merge of runs stops soon after Ctrl-C.
    void fill(ReadAheadInput* input) {
        check_interrupt();
        if (input && input->pending) {
            take_prefetched(*input);
            return;
        }
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(buffer_.size(), size_ - transferred_));
        const auto start = std::chrono::steady_clock::now();
        errno = 0;
        end_ = std::fread(buffer_.data(), 1, count, stream_);
        const int error = errno;
        begin_ = 0;
        transferred_ = checked_add(transferred_, end_);
        record_read(end_);
        if (io_.device && (end_ || !io_.transfers)) {
            io_.device->finish(start, end_);
        }
        if (std::ferror(stream_)) {
            io_error("Cannot read run file", error);
        }
        if (end_ == 0) {
            throw std::invalid_argument("Run file: unexpected physical EOF");
        }
        if (input) {
            note_demand(*input);
        }
    }

    // Swaps in the block read ahead into a spare buffer, waiting for it if it is still being read.
    void take_prefetched(ReadAheadInput& input);
    void note_demand(ReadAheadInput& input) noexcept;

    std::filesystem::path path_;
    const RunIO& io_;
    MemoryReservation metadata_;
    EncodedRow buffer_;
    std::FILE* stream_ = nullptr;
    std::size_t begin_ = 0;
    std::size_t end_ = 0;
    std::uint64_t size_ = 0;
    std::uint64_t position_ = 0;
    std::uint64_t transferred_ = 0;
    bool writing_;
};

// The encoded row of the last record lying whole in bytes, which begin at a record boundary, or an empty span when none does.
std::span<const std::byte> last_whole_record(std::span<const std::byte> bytes) noexcept {
    std::span<const std::byte> last;
    while (bytes.size() >= word_bytes + checksum_bytes) {
        std::uint64_t word = 0;
        for (std::size_t i = 0; i < word_bytes; i++) {
            word |= std::uint64_t{std::to_integer<std::uint8_t>(bytes[i])} << (8 * i);
        }
        const std::uint64_t length = word & length_mask;
        if (word == 0 || length > bytes.size() - word_bytes - checksum_bytes) {
            break;
        }
        last = bytes.subspan(word_bytes, static_cast<std::size_t>(length));
        bytes = bytes.subspan(word_bytes + static_cast<std::size_t>(length) + checksum_bytes);
    }
    return last;
}

// The spare buffers, reader slots and background thread of one merge's read-ahead.
// Every member except the queue belongs to the merge's thread, and the queue and each queued block are shared under the mutex.
struct ReadAheadState {
    ReadAheadState(const Schema& sort_schema, const SortKey& sort_key, ExecutionContext& execution,
                   std::size_t inputs, std::size_t planned, std::size_t spare_buffers)
        : schema(sort_schema), key(sort_key), context(execution),
          planned_buffer_bytes(planned),
          buffer_bytes(ReadAhead::split_buffer_bytes(inputs, planned, spare_buffers)),
          inputs_left(inputs), active_spares(spare_buffers), queue(spare_buffers, nullptr) {
        if (buffer_bytes == 0) {
            throw std::invalid_argument("Read-ahead needs at least one input and a plan that leaves each buffer room");
        }
        bookkeeping = execution.memory().reserve(ReadAhead::bookkeeping_bytes(inputs, spare_buffers));
        const std::size_t buffer = buffer_bytes;
        spares.reserve(spare_buffers);
        free_spares.reserve(spare_buffers);
        for (std::size_t i = 0; i < spare_buffers; i++) {
            spares.emplace_back(BudgetAllocator<std::byte>{execution.memory()});
            spares.back().resize(buffer);
            free_spares.push_back(i);
        }
        slots.resize(inputs);
        for (auto& slot : slots) {
            slot.owner = this;
        }
    }

    // Lets the background thread finish the blocks already queued, then stops it.
    ~ReadAheadState() {
        {
            const std::lock_guard lock(mutex);
            stopping = true;
        }
        queued.notify_all();
        if (worker.joinable()) {
            worker.join();
        }
    }

    ReadAheadState(const ReadAheadState&) = delete;
    ReadAheadState& operator=(const ReadAheadState&) = delete;

    // A free slot for a reader's file, or nullptr when every slot is taken, in which case the reader reads on demand.
    ReadAheadInput* attach(BufferedFile& file, std::size_t index) noexcept {
        for (auto& slot : slots) {
            if (!slot.file) {
                slot.file = &file;
                slot.index = index;
                slot.pending = false;
                slot.refilled = true;
                slot.forecast = {};
                return &slot;
            }
        }
        return nullptr;
    }

    // Waits for a block still being read for the input, which counts as read although nothing uses it, and frees the slot.
    void detach(ReadAheadInput& input) noexcept {
        if (input.pending) {
            (void)wait(input.request);
            input.pending = false;
            auto& bytes_read = context.stats().bytes_read;
            bytes_read += std::min<std::uint64_t>(input.request.result, std::numeric_limits<std::uint64_t>::max() - bytes_read);
            free_spares.push_back(input.spare);
            trim();
        }
        input.file = nullptr;
        input.forecast = {};
    }

    // Takes the input's forecast at a record boundary after a new block arrived, then hands out the free spares.
    void refresh(ReadAheadInput& input) noexcept {
        input.forecast = last_whole_record(input.file->buffered());
        input.refilled = false;
        schedule();
    }

    void start() noexcept {
        started = true;
        schedule();
    }

    void finish_input() noexcept {
        inputs_left -= inputs_left > 0 ? 1 : 0;
        trim();
    }

    // Frees idle spares until the merge holds no more than reading each block on demand would for the inputs left.
    // Reading on demand would hold the planned buffer for each of them, and a spare still being read is freed once its input takes it.
    void trim() noexcept {
        while (active_spares > 0 && !free_spares.empty() &&
               active_spares * (buffer_bytes + allocation_header_bound) + bookkeeping.bytes() >
                   inputs_left * (planned_buffer_bytes - buffer_bytes)) {
            EncodedRow released{spares[free_spares.back()].get_allocator()};
            spares[free_spares.back()].swap(released);
            free_spares.pop_back();
            active_spares--;
        }
    }

    // Gives each free spare to the input that will empty its buffer first among those not already waiting for a block.
    void schedule() noexcept {
        if (!started || stopped) {
            return;
        }
        while (!free_spares.empty()) {
            ReadAheadInput* best = nullptr;
            for (auto& slot : slots) {
                if (slot.file && !slot.pending && !slot.refilled && slot.file->more_to_transfer() &&
                    (!best || earlier(slot, *best))) {
                    best = &slot;
                }
            }
            if (!best) {
                return;
            }
            const std::size_t spare = free_spares.back();
            free_spares.pop_back();
            best->file->prefetch(*best, spare, spares[spare]);
            if (!submit(best->request)) {
                best->pending = false;
                free_spares.push_back(spare);
                stopped = true;
                return;
            }
        }
    }

    // An input whose next record already runs past its buffer empties first, and otherwise the smaller last key does.
    bool earlier(const ReadAheadInput& left, const ReadAheadInput& right) noexcept {
        if (left.forecast.empty() || right.forecast.empty()) {
            return left.forecast.empty() != right.forecast.empty() ? left.forecast.empty() : left.index < right.index;
        }
        metrics.forecast_comparisons++;
        const auto order = RowCodec::compare_keys(left.forecast, right.forecast, schema, key);
        return order && *order != 0 ? *order < 0 : left.index < right.index;
    }

    // Starts the background thread on first use, and returns false when it cannot start.
    bool submit(Prefetch& request) noexcept {
        try {
            if (!worker.joinable()) {
                worker = std::thread([this] { run(); });
            }
        } catch (...) {
            return false;
        }
        {
            const std::lock_guard lock(mutex);
            queue[(head + queued_count) % queue.size()] = &request;
            queued_count++;
        }
        queued.notify_one();
        return true;
    }

    // Returns whether the block was still being read.
    bool wait(Prefetch& request) noexcept {
        std::unique_lock lock(mutex);
        if (request.finished) {
            return false;
        }
        finished.wait(lock, [&] { return request.finished; });
        return true;
    }

    // The background thread reads queued blocks in order until it is stopped with none left.
    void run() noexcept {
        std::unique_lock lock(mutex);
        while (true) {
            queued.wait(lock, [this] { return stopping || queued_count > 0; });
            if (queued_count == 0) {
                return;
            }
            Prefetch& request = *queue[head];
            head = (head + 1) % queue.size();
            queued_count--;
            lock.unlock();
            const auto start = std::chrono::steady_clock::now();
            errno = 0;
            const std::size_t result = std::fread(request.data, 1, request.count, request.stream);
            const int error = errno;
            const bool failed = std::ferror(request.stream) != 0;
            if (auto* device = context.device()) {
                try {
                    device->finish(start, result);
                } catch (...) {
                }
            }
            lock.lock();
            request.result = result;
            request.error = error;
            request.failed = failed;
            request.finished = true;
            finished.notify_all();
        }
    }

    const Schema& schema;
    const SortKey& key;
    ExecutionContext& context;
    std::size_t planned_buffer_bytes;
    std::size_t buffer_bytes;
    std::size_t inputs_left;
    // Spares not yet freed, whether idle or receiving a block.
    std::size_t active_spares;
    MemoryReservation bookkeeping;
    std::vector<EncodedRow> spares;
    std::vector<std::size_t> free_spares;
    std::vector<ReadAheadInput> slots;
    ReadAheadMetrics metrics;
    bool started = false;
    // The background thread could not start, so every later block is read on demand.
    bool stopped = false;
    std::mutex mutex;
    std::condition_variable queued;
    std::condition_variable finished;
    std::vector<Prefetch*> queue;
    std::size_t head = 0;
    std::size_t queued_count = 0;
    bool stopping = false;
    std::thread worker;
};

void BufferedFile::take_prefetched(ReadAheadInput& input) {
    auto& owner = *input.owner;
    const auto start = std::chrono::steady_clock::now();
    if (owner.wait(input.request)) {
        owner.metrics.prefetch_waits++;
        owner.metrics.prefetch_wait_seconds +=
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    }
    input.pending = false;
    input.refilled = true;
    buffer_.swap(owner.spares[input.spare]);
    owner.free_spares.push_back(input.spare);
    owner.trim();
    const Prefetch& request = input.request;
    end_ = request.result;
    begin_ = 0;
    transferred_ = checked_add(transferred_, end_);
    record_read(end_);
    if (request.failed) {
        io_error("Cannot read run file", request.error);
    }
    if (end_ == 0) {
        throw std::invalid_argument("Run file: unexpected physical EOF");
    }
    owner.metrics.prefetched_blocks++;
}

void BufferedFile::note_demand(ReadAheadInput& input) noexcept {
    input.owner->metrics.demand_blocks++;
    input.refilled = true;
}

// An estimate of what a reader or writer owns outside its data buffer while its file is open, each heap allocation padded for its header.
std::size_t bookkeeping_bytes(std::size_t state_bytes, const Schema& schema, std::size_t path_length) noexcept {
    constexpr std::size_t allocation_slack = 32;
    constexpr std::size_t stdio_stream_bytes = 256;
    std::size_t bytes = state_bytes + path_length + 1 + stdio_stream_bytes + 4 * allocation_slack +
                        schema.column_count() * sizeof(Column);
    for (std::size_t i = 0; i < schema.column_count(); i++) {
        bytes += schema.column(i).name.size() + 1;
    }
    return bytes;
}

void write_header(BufferedFile& file, const Schema& schema) {
    file.write(magic);
    file.write(std::span{&version, 1});
    file.write_integer(schema.column_count());
    for (std::size_t i = 0; i < schema.column_count(); i++) {
        const auto& column = schema.column(i);
        const std::array tags{static_cast<std::byte>(type_tag(column.type)),
                              column.nullable ? std::byte{1} : std::byte{0}};
        file.write(tags);
    }
}

void read_header(BufferedFile& file, const Schema& schema, ReadAheadInput* input) {
    std::array<std::byte, 4> actual{};
    file.read(actual, input);
    std::array<std::byte, 1> actual_version{};
    file.read(actual_version, input);
    if (actual != magic || actual_version[0] != version || file.read_integer(input) != schema.column_count()) {
        throw std::invalid_argument("Run file: incompatible header/schema");
    }
    if (schema.column_count() > file.remaining() / 2) {
        throw std::invalid_argument("Run file: truncated schema");
    }
    for (std::size_t i = 0; i < schema.column_count(); i++) {
        std::array<std::byte, 2> tags{};
        file.read(tags, input);
        const auto& column = schema.column(i);
        if (tags[0] != static_cast<std::byte>(type_tag(column.type)) ||
            tags[1] != (column.nullable ? std::byte{1} : std::byte{0})) {
            throw std::invalid_argument("Run file: schema layout mismatch");
        }
    }
    if (file.remaining() < footer_bytes) {
        throw std::invalid_argument("Run file: missing footer");
    }
}

}

RunFileSize::RunFileSize(const Schema& schema)
    : envelope_(checked_add(magic.size() + sizeof(version) + word_bytes + footer_bytes,
                            checked_add(schema.column_count(), schema.column_count()))),
      bytes_(envelope_) {}

void RunFileSize::add_record(std::uint64_t encoded_bytes) {
    check_record_length(encoded_bytes);
    bytes_ = checked_add(bytes_, word_bytes + encoded_bytes + checksum_bytes);
}

std::uint64_t RunFileSize::for_rows(const Schema& schema, std::span<const Row> rows) {
    RunFileSize result{schema};
    for (const auto& row : rows) {
        result.add_record(RowCodec::encoded_size(row, schema));
    }
    return result.bytes();
}

void RunFileSize::add_run(const RunFileInfo& finished) {
    validate_totals(finished);
    bytes_ = checked_add(bytes_, finished.file_bytes - envelope_);
}

void RunFileSize::validate_totals(const RunFileInfo& finished) const {
    const auto rows = finished.row_count;
    const auto payload = finished.encoded_bytes;
    constexpr auto framing = word_bytes + checksum_bytes;
    if (rows > std::numeric_limits<std::uint64_t>::max() / framing) {
        throw std::overflow_error("Run file: record framing overflow");
    }
    const auto region = checked_add(rows * framing, payload);
    if (finished.file_bytes != checked_add(envelope_, region) || (!rows && payload) ||
        (rows && (payload / rows < envelope_ - footer_bytes || (payload - 1) / rows >= length_mask))) {
        throw std::invalid_argument("Run file: inconsistent finished record totals");
    }
}

struct ReadAhead::Impl : ReadAheadState {
    using ReadAheadState::ReadAheadState;
};

struct RunWriter::Impl {
    Impl(const TempRunFile& run, const Schema& supplied_schema, const RunIO& io, std::size_t size)
        : schema(checked_schema(supplied_schema)), context(io.context),
          file(run.path(), io, size, true, RunWriter::metadata_bytes(supplied_schema, run.path().native().size())) {
        write_header(file, schema);
    }
    Schema schema;
    ExecutionContext& context;
    BufferedFile file;
    RunFileInfo info;
    bool finished = false;
    bool failed = false;
};

std::size_t RunWriter::metadata_bytes(const Schema& schema, std::size_t path_length) noexcept {
    return bookkeeping_bytes(sizeof(Impl), schema, path_length);
}

RunWriter::RunWriter(const TempRunFile& file, const Schema& schema,
                     ExecutionContext& context, std::size_t buffer_bytes)
    : RunWriter(file, schema, context.run_io(), buffer_bytes) {}

RunWriter::RunWriter(const TempRunFile& file, const Schema& schema, const RunIO& io, std::size_t buffer_bytes)
    : impl_(std::make_unique<Impl>(file, schema, io, buffer_bytes)) {}

RunWriter::~RunWriter() = default;

void RunWriter::append(const Row& row) {
    append(row, unknown_offset);
}

void RunWriter::append(const Row& row, std::size_t offset) {
    append_checked(row, offset, nullptr, 0);
}

void RunWriter::append_checked(const Row& row, std::size_t offset, RunFileSize* size, std::uint64_t ceiling) {
    if (impl_->failed || impl_->finished) {
        throw std::logic_error("RunWriter is no longer writable");
    }
    try {
        auto encoded = RowCodec::encode(row, impl_->schema, impl_->context.memory());
        if (size) {
            size->add_record(encoded.size());
            if (size->bytes() > ceiling) {
                throw std::length_error("Record and footer exceed disk reservation");
            }
        } else {
            check_record_length(encoded.size());
        }
        const std::uint64_t offset_code = offset < 255 ? offset + 1 : 0;
        const auto rows = checked_add(impl_->info.row_count, 1);
        const auto bytes = checked_add(impl_->info.encoded_bytes, encoded.size());
        impl_->file.write_integer(encoded.size() | (offset_code << offset_shift));
        impl_->file.write(encoded);
        impl_->file.write_integer(record_checksum(encoded, offset_code));
        impl_->info.row_count = rows;
        impl_->info.encoded_bytes = bytes;
    } catch (...) {
        impl_->failed = true;
        impl_->file.abort();
        throw;
    }
}

RunFileInfo RunWriter::finish() {
    if (impl_->failed) {
        throw std::logic_error("Cannot finish a failed RunWriter");
    }
    if (!impl_->finished) {
        try {
            impl_->file.write_integer(0);
            impl_->file.write_integer(impl_->info.row_count);
            impl_->file.write_integer(impl_->info.encoded_bytes);
            impl_->file.close();
            impl_->info.file_bytes = impl_->file.transferred();
            impl_->finished = true;
        } catch (...) {
            impl_->failed = true;
            impl_->file.abort();
            throw;
        }
    }
    return impl_->info;
}

struct RunReader::Impl {
    Impl(const std::filesystem::path& path, const Schema& supplied_schema, const RunIO& io, std::size_t size,
         ReadAheadState* read_ahead = nullptr, std::size_t index = 0)
        : schema(checked_schema(supplied_schema)),
          file(path, io, size, false, RunReader::metadata_bytes(supplied_schema, path.native().size())) {
        if (read_ahead) {
            input = read_ahead->attach(file, index);
        }
        try {
            read_header(file, schema, input);
        } catch (...) {
            detach();
            throw;
        }
        info.file_bytes = file.size();
        refresh();
    }
    ~Impl() { detach(); }
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    // Shows read-ahead the buffer once the record that brought in a new block is whole.
    void refresh() noexcept {
        if (input && input->refilled) {
            input->owner->refresh(*input);
        }
    }

    void detach() noexcept {
        if (input) {
            input->owner->detach(*input);
            input = nullptr;
        }
    }

    Schema schema;
    // Read-ahead's slot for this reader, or nullptr.
    // The context comes from the file, so the reader stays the size that merge planning charges for it.
    ReadAheadInput* input = nullptr;
    BufferedFile file;
    RunFileInfo info;
    bool ended = false;
    bool closed = false;
    bool failed = false;
};

std::size_t RunReader::metadata_bytes(const Schema& schema, std::size_t path_length) noexcept {
    return bookkeeping_bytes(sizeof(Impl), schema, path_length);
}

RunReader::RunReader(const std::filesystem::path& path, const Schema& schema,
                     ExecutionContext& context, std::size_t buffer_bytes)
    : RunReader(path, schema, context.run_io(), buffer_bytes) {}

RunReader::RunReader(const std::filesystem::path& path, const Schema& schema, const RunIO& io, std::size_t buffer_bytes)
    : impl_(std::make_unique<Impl>(path, schema, io, buffer_bytes)) {}

RunReader::RunReader(const std::filesystem::path& path, const Schema& schema,
                     ExecutionContext& context, ReadAhead& read_ahead, std::size_t index)
    : impl_(std::make_unique<Impl>(path, schema, context.run_io(), read_ahead.impl_->buffer_bytes,
                                   read_ahead.impl_.get(), index)) {}

RunReader::~RunReader() = default;

bool RunReader::next(Row& output) {
    std::size_t offset = 0;
    return next(output, offset);
}

bool RunReader::next(Row& output, std::size_t& offset) {
    if (impl_->closed || impl_->failed) {
        throw std::logic_error("RunReader is closed or failed");
    }
    if (impl_->ended) {
        return false;
    }
    try {
        const auto word = impl_->file.read_integer(impl_->input);
        const auto length = word & length_mask;
        const auto offset_code = word >> offset_shift;
        if (word == 0) {
            const auto rows = impl_->file.read_integer(impl_->input);
            const auto bytes = impl_->file.read_integer(impl_->input);
            if (rows != impl_->info.row_count || bytes != impl_->info.encoded_bytes) {
                throw std::invalid_argument("Run file: footer totals mismatch");
            }
            impl_->detach();
            impl_->file.verify_end();
            impl_->file.close();
            impl_->ended = true;
            return false;
        }
        const auto remaining = impl_->file.remaining();
        if (length < minimum_row_bytes || remaining < checksum_bytes + footer_bytes ||
            length > remaining - checksum_bytes - footer_bytes ||
            length > std::numeric_limits<std::size_t>::max()) {
            throw std::invalid_argument("Run file: invalid record length");
        }
        EncodedRow encoded{BudgetAllocator<std::byte>{impl_->file.context().memory()}};
        encoded.resize(static_cast<std::size_t>(length));
        impl_->file.read(encoded, impl_->input);
        if (impl_->file.read_integer(impl_->input) != record_checksum(encoded, offset_code)) {
            throw std::invalid_argument("Run file: row checksum mismatch");
        }
        auto candidate = RowCodec::decode(encoded, impl_->schema, impl_->file.context().memory());
        const auto rows = checked_add(impl_->info.row_count, 1);
        const auto bytes = checked_add(impl_->info.encoded_bytes, length);
        output = std::move(candidate);
        offset = offset_code == 0 ? unknown_offset : static_cast<std::size_t>(offset_code - 1);
        impl_->info.row_count = rows;
        impl_->info.encoded_bytes = bytes;
        impl_->refresh();
        return true;
    } catch (...) {
        impl_->failed = true;
        impl_->detach();
        impl_->file.abort();
        throw;
    }
}

void RunReader::close() {
    if (!impl_->closed) {
        impl_->closed = true;
        impl_->detach();
        try {
            impl_->file.close();
        } catch (...) {
            impl_->file.abort();
            throw;
        }
    }
}

const RunFileInfo& RunReader::info() const noexcept { return impl_->info; }

ReadAhead::ReadAhead(const Schema& schema, const SortKey& key, ExecutionContext& context,
                     std::size_t inputs, std::size_t planned_buffer_bytes, std::size_t spare_buffers)
    : impl_(std::make_unique<Impl>(schema, key, context, inputs, planned_buffer_bytes, spare_buffers)) {}

ReadAhead::~ReadAhead() = default;

std::size_t ReadAhead::bookkeeping_bytes(std::size_t inputs, std::size_t spare_buffers) noexcept {
    // This object, its state, the state's four arrays and the thread's start record, each heap allocation padded for its header.
    constexpr std::size_t allocation_slack = 32;
    constexpr std::size_t thread_start_bytes = 64;
    return sizeof(ReadAhead) + sizeof(Impl) + inputs * sizeof(ReadAheadInput) +
           spare_buffers * (sizeof(EncodedRow) + sizeof(std::size_t) + sizeof(Prefetch*)) +
           thread_start_bytes + 7 * allocation_slack;
}

// Reading on demand charges inputs buffers and their headers, and the split charges inputs plus spares smaller buffers, their headers and the bookkeeping.
// Taking the spares' headers and the bookkeeping out first keeps the split within the plan.
std::size_t ReadAhead::split_buffer_bytes(std::size_t inputs, std::size_t planned_buffer_bytes,
                                          std::size_t spare_buffers) noexcept {
    if (inputs == 0 || planned_buffer_bytes > std::numeric_limits<std::size_t>::max() / inputs) {
        return 0;
    }
    const std::size_t planned = inputs * planned_buffer_bytes;
    const std::size_t overhead = bookkeeping_bytes(inputs, spare_buffers) + spare_buffers * allocation_header_bound;
    return planned > overhead ? (planned - overhead) / (inputs + spare_buffers) : 0;
}

void ReadAhead::start() { impl_->start(); }

void ReadAhead::finish_input() noexcept { impl_->finish_input(); }

std::size_t ReadAhead::buffer_bytes() const noexcept { return impl_->buffer_bytes; }

std::size_t ReadAhead::spare_buffers() const noexcept { return impl_->spares.size(); }

const ReadAheadMetrics& ReadAhead::metrics() const noexcept { return impl_->metrics; }

}
