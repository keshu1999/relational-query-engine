#include "rqe/storage/run_file.hpp"
#include "rqe/storage/row_codec.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <span>
#include <stdexcept>
#include <system_error>
#include <utility>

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
constexpr std::uint64_t footer_bytes = 24;
constexpr std::uint64_t checksum_bytes = 8;
constexpr std::uint64_t minimum_row_bytes = 13;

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

// One explicit budgeted buffer, with stdio's own data buffering disabled.
class BufferedFile {
public:
    // The owner's bookkeeping estimate is charged with the buffer and released with it when the file closes.
    BufferedFile(const std::filesystem::path& path, ExecutionContext& context,
                 std::size_t buffer_bytes, bool writing, std::size_t metadata_bytes)
        : path_(path), context_(context), buffer_(BudgetAllocator<std::byte>{context.memory()}),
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
        metadata_ = context.memory().reserve(metadata_bytes);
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

    void read(std::span<std::byte> bytes) {
        if (bytes.size() > remaining()) {
            throw std::invalid_argument("Run file: truncated record");
        }
        while (!bytes.empty()) {
            if (begin_ == end_) {
                fill();
            }
            const auto count = std::min(bytes.size(), end_ - begin_);
            std::memcpy(bytes.data(), buffer_.data() + begin_, count);
            begin_ += count;
            position_ += count;
            bytes = bytes.subspan(count);
        }
    }

    void write_integer(std::uint64_t value) {
        std::array<std::byte, 8> bytes{};
        for (auto& byte : bytes) {
            byte = static_cast<std::byte>(value & 0xff);
            value >>= 8;
        }
        write(bytes);
    }

    std::uint64_t read_integer() {
        std::array<std::byte, 8> bytes{};
        read(bytes);
        std::uint64_t value = 0;
        for (int i = 0; i < 8; i++) {
            value |= std::uint64_t{std::to_integer<std::uint8_t>(bytes[i])} << (8 * i);
        }
        return value;
    }

    std::uint64_t remaining() const noexcept { return size_ - position_; }
    std::uint64_t size() const noexcept { return size_; }
    std::uint64_t transferred() const noexcept { return transferred_; }

    void verify_end() {
        if (remaining() != 0) {
            throw std::invalid_argument("Run file: trailing bytes");
        }
        errno = 0;
        const int extra = std::fgetc(stream_);
        if (extra != EOF) {
            context_.stats().bytes_read = checked_add(context_.stats().bytes_read, 1);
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

    void flush() {
        std::size_t offset = 0;
        while (offset < end_) {
            errno = 0;
            const auto count = std::fwrite(buffer_.data() + offset, 1, end_ - offset, stream_);
            const int error = errno;
            transferred_ = checked_add(transferred_, count);
            context_.stats().bytes_written = checked_add(context_.stats().bytes_written, count);
            if (count == 0 || std::ferror(stream_)) {
                io_error("Cannot write run file", error);
            }
            offset += count;
        }
        end_ = 0;
    }

    void fill() {
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(buffer_.size(), size_ - transferred_));
        errno = 0;
        end_ = std::fread(buffer_.data(), 1, count, stream_);
        const int error = errno;
        begin_ = 0;
        transferred_ = checked_add(transferred_, end_);
        context_.stats().bytes_read = checked_add(context_.stats().bytes_read, end_);
        if (std::ferror(stream_)) {
            io_error("Cannot read run file", error);
        }
        if (end_ == 0) {
            throw std::invalid_argument("Run file: unexpected physical EOF");
        }
    }

    std::filesystem::path path_;
    ExecutionContext& context_;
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

void read_header(BufferedFile& file, const Schema& schema) {
    std::array<std::byte, 4> actual{};
    file.read(actual);
    std::array<std::byte, 1> actual_version{};
    file.read(actual_version);
    if (actual != magic || actual_version[0] != version || file.read_integer() != schema.column_count()) {
        throw std::invalid_argument("Run file: incompatible header/schema");
    }
    if (schema.column_count() > file.remaining() / 2) {
        throw std::invalid_argument("Run file: truncated schema");
    }
    for (std::size_t i = 0; i < schema.column_count(); i++) {
        std::array<std::byte, 2> tags{};
        file.read(tags);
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

struct RunWriter::Impl {
    Impl(const TempRunFile& run, const Schema& supplied_schema, ExecutionContext& ctx, std::size_t size)
        : schema(checked_schema(supplied_schema)), context(ctx),
          file(run.path(), ctx, size, true, RunWriter::metadata_bytes(supplied_schema, run.path().native().size())) {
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
    : impl_(std::make_unique<Impl>(file, schema, context, buffer_bytes)) {}

RunWriter::~RunWriter() = default;

void RunWriter::append(const Row& row) {
    append(row, unknown_offset);
}

void RunWriter::append(const Row& row, std::size_t offset) {
    if (impl_->failed || impl_->finished) {
        throw std::logic_error("RunWriter is no longer writable");
    }
    try {
        auto encoded = RowCodec::encode(row, impl_->schema, impl_->context.memory());
        if (encoded.size() > length_mask) {
            throw std::length_error("Run file: row too large");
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
    Impl(const std::filesystem::path& path, const Schema& supplied_schema, ExecutionContext& ctx, std::size_t size)
        : schema(checked_schema(supplied_schema)), context(ctx),
          file(path, ctx, size, false, RunReader::metadata_bytes(supplied_schema, path.native().size())) {
        read_header(file, schema);
        info.file_bytes = file.size();
    }
    Schema schema;
    ExecutionContext& context;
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
    : impl_(std::make_unique<Impl>(path, schema, context, buffer_bytes)) {}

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
        const auto word = impl_->file.read_integer();
        const auto length = word & length_mask;
        const auto offset_code = word >> offset_shift;
        if (word == 0) {
            const auto rows = impl_->file.read_integer();
            const auto bytes = impl_->file.read_integer();
            if (rows != impl_->info.row_count || bytes != impl_->info.encoded_bytes) {
                throw std::invalid_argument("Run file: footer totals mismatch");
            }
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
        EncodedRow encoded{BudgetAllocator<std::byte>{impl_->context.memory()}};
        encoded.resize(static_cast<std::size_t>(length));
        impl_->file.read(encoded);
        if (impl_->file.read_integer() != record_checksum(encoded, offset_code)) {
            throw std::invalid_argument("Run file: row checksum mismatch");
        }
        auto candidate = RowCodec::decode(encoded, impl_->schema, impl_->context.memory());
        const auto rows = checked_add(impl_->info.row_count, 1);
        const auto bytes = checked_add(impl_->info.encoded_bytes, length);
        output = std::move(candidate);
        offset = offset_code == 0 ? unknown_offset : static_cast<std::size_t>(offset_code - 1);
        impl_->info.row_count = rows;
        impl_->info.encoded_bytes = bytes;
        return true;
    } catch (...) {
        impl_->failed = true;
        impl_->file.abort();
        throw;
    }
}

void RunReader::close() {
    if (!impl_->closed) {
        impl_->closed = true;
        try {
            impl_->file.close();
        } catch (...) {
            impl_->file.abort();
            throw;
        }
    }
}

const RunFileInfo& RunReader::info() const noexcept { return impl_->info; }

}
