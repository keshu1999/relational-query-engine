#include "rqe/operator/csv_scan.hpp"
#include "rqe/data/row.hpp"
#include "rqe/execution/budget_allocator.hpp"
#include "rqe/execution/execution_context.hpp"

#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace rqe {

namespace {

using Buffer = std::vector<char, BudgetAllocator<char>>;

struct Field {
    ValueString text;
    bool quoted = false;
};

class CsvScanIterator final : public Iterator {
public:
    CsvScanIterator(Schema schema, std::filesystem::path input, CsvOptions options, std::size_t buffer_bytes,
                    ExecutionContext& context)
        : schema_(std::move(schema)), input_(std::move(input)), options_(options),
          delimiter_(static_cast<unsigned char>(options.delimiter)), buffer_bytes_(buffer_bytes), context_(context),
          buffer_(BudgetAllocator<char>{context.memory()}) {}

    ~CsvScanIterator() override {
        close_file();
    }

    void open() override {
        if (is_open_) {
            throw std::logic_error("CSV scan iterator is already open");
        }
        try {
            buffer_.resize(buffer_bytes_);
            errno = 0;
#ifdef _WIN32
            file_ = ::_wfopen(input_.c_str(), L"rb");
#else
            file_ = std::fopen(input_.c_str(), "rb");
#endif
            if (!file_) {
                throw std::filesystem::filesystem_error("Cannot open CSV input", input_,
                                                        std::error_code{errno, std::generic_category()});
            }
            begin_ = end_ = used_fields_ = 0;
            line_ = 1;
            is_open_ = true;
            failed_ = false;
            if (options_.header) {
                check_header();
            }
        } catch (...) {
            close();
            throw;
        }
    }

    bool next(Row& output) override {
        if (!is_open_ || failed_) {
            throw std::logic_error("CSV scan iterator is closed or failed");
        }
        try {
            if (!read_record()) {
                return false;
            }
            output = to_row();
            context_.stats().rows_scanned++;
            return true;
        } catch (...) {
            failed_ = true;
            throw;
        }
    }

    void close() override {
        close_file();
        Buffer empty{buffer_.get_allocator()};
        buffer_.swap(empty);
        fields_.clear();
        is_open_ = false;
        failed_ = false;
    }

private:
    void close_file() noexcept {
        if (file_) {
            std::fclose(file_);
            file_ = nullptr;
        }
    }

    [[noreturn]] void fail(const std::string& reason) const {
        throw std::invalid_argument("CSV " + input_.string() + " line " + std::to_string(record_line_) + ": " + reason);
    }

    // The next byte of the file, or EOF, refilling the buffer as needed.
    int get() {
        if (begin_ == end_ && !refill()) {
            return EOF;
        }
        return static_cast<unsigned char>(buffer_[begin_++]);
    }

    int peek() {
        if (begin_ == end_ && !refill()) {
            return EOF;
        }
        return static_cast<unsigned char>(buffer_[begin_]);
    }

    bool refill() {
        errno = 0;
        end_ = std::fread(buffer_.data(), 1, buffer_.size(), file_);
        begin_ = 0;
        context_.stats().bytes_read += end_;
        if (std::ferror(file_)) {
            throw std::filesystem::filesystem_error("Cannot read CSV input", input_,
                                                    std::error_code{errno, std::generic_category()});
        }
        return end_ > 0;
    }

    Field& start_field() {
        if (used_fields_ == fields_.size()) {
            fields_.push_back(Field{ValueString{BudgetAllocator<char>{context_.memory()}}, false});
        }
        Field& field = fields_[used_fields_++];
        field.text.clear();
        field.quoted = false;
        return field;
    }

    // Reads one record into the fields, returning false at the end of the file.
    bool read_record() {
        int c = get();
        if (c == EOF) {
            return false;
        }
        record_line_ = line_;
        used_fields_ = 0;
        while (true) {
            Field& field = start_field();
            if (c == '"') {
                field.quoted = true;
                while (true) {
                    c = get();
                    if (c == EOF) {
                        fail("unterminated quoted field");
                    }
                    if (c == '"') {
                        if (peek() != '"') {
                            break;
                        }
                        c = get();
                    } else if (c == '\n') {
                        line_++;
                    }
                    field.text.push_back(static_cast<char>(c));
                }
                c = get();
                if (c != delimiter_ && c != '\n' && c != '\r' && c != EOF) {
                    fail("unexpected character after a closing quote");
                }
            } else {
                while (c != delimiter_ && c != '\n' && c != '\r' && c != EOF) {
                    if (c == '"') {
                        fail("quote inside an unquoted field");
                    }
                    field.text.push_back(static_cast<char>(c));
                    c = get();
                }
            }
            if (c == delimiter_) {
                c = get();
                continue;
            }
            if (c == '\r' && peek() == '\n') {
                (void)get();
            }
            line_++;
            return true;
        }
    }

    void check_header() {
        record_line_ = line_;
        if (!read_record()) {
            fail("missing header");
        }
        bool matches = used_fields_ == schema_.column_count();
        std::string expected;
        for (std::size_t i = 0; i < schema_.column_count(); i++) {
            expected += (i == 0 ? "" : ",") + schema_.column(i).name;
            matches = matches && std::string_view{fields_[i].text.data(), fields_[i].text.size()} ==
                                     schema_.column(i).name;
        }
        if (!matches) {
            fail("header does not match the schema columns " + expected);
        }
    }

    template <typename T>
    T parse_number(std::string_view text, const Column& column) const {
        T value{};
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (error != std::errc{} || end != text.data() + text.size()) {
            fail("invalid value '" + std::string{text} + "' in column " + column.name);
        }
        return value;
    }

    bool parse_boolean(std::string_view text, const Column& column) const {
        std::string lower;
        for (const char c : text) {
            lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (lower == "true" || lower == "1") {
            return true;
        }
        if (lower == "false" || lower == "0") {
            return false;
        }
        fail("invalid BOOLEAN value '" + std::string{text} + "' in column " + column.name);
    }

    Row to_row() const {
        if (used_fields_ != schema_.column_count()) {
            fail("expected " + std::to_string(schema_.column_count()) + " fields, found " +
                 std::to_string(used_fields_));
        }
        auto& memory = context_.memory();
        RowStorage values{BudgetAllocator<Value>{memory}};
        values.reserve(schema_.column_count());
        for (std::size_t i = 0; i < schema_.column_count(); i++) {
            const Column& column = schema_.column(i);
            const Field& field = fields_[i];
            const std::string_view text{field.text.data(), field.text.size()};
            if (!field.quoted && text.empty()) {
                if (!column.nullable) {
                    fail("empty value in non-nullable column " + column.name);
                }
                values.push_back(Value::null(column.type));
                continue;
            }
            switch (column.type) {
                case DataType::Int64:
                    values.emplace_back(parse_number<std::int64_t>(text, column));
                    break;
                case DataType::Double:
                    values.emplace_back(parse_number<double>(text, column));
                    break;
                case DataType::Boolean:
                    values.emplace_back(parse_boolean(text, column));
                    break;
                case DataType::String:
                    values.emplace_back(text, memory);
                    break;
            }
        }
        return Row::from_storage(std::move(values));
    }

    Schema schema_;
    std::filesystem::path input_;
    CsvOptions options_;
    // The delimiter as get() returns bytes, so a non-ASCII delimiter still compares equal.
    int delimiter_;
    std::size_t buffer_bytes_;
    ExecutionContext& context_;
    Buffer buffer_;
    std::FILE* file_ = nullptr;
    std::size_t begin_ = 0;
    std::size_t end_ = 0;
    // Fields keep their charged capacity across records, and only the first used_fields_ belong to the current one.
    std::vector<Field> fields_;
    std::size_t used_fields_ = 0;
    std::uint64_t line_ = 1;
    std::uint64_t record_line_ = 1;
    bool is_open_ = false;
    bool failed_ = false;
};

}

CsvScanPlan::CsvScanPlan(Schema schema, std::filesystem::path input, CsvOptions options, std::size_t buffer_bytes)
    : schema_(std::move(schema)), options_(options), buffer_bytes_(buffer_bytes) {
    if (input.empty() || buffer_bytes == 0) {
        throw std::invalid_argument("CsvScan requires a nonempty path and a positive buffer size");
    }
    if (options.delimiter == '"' || options.delimiter == '\n' || options.delimiter == '\r') {
        throw std::invalid_argument("CSV delimiter cannot be a quote or a line break");
    }
    input_ = std::filesystem::absolute(input);
}

const Schema& CsvScanPlan::schema() const noexcept {
    return schema_;
}

std::unique_ptr<Iterator> CsvScanPlan::make_iterator(ExecutionContext& context) const {
    return std::make_unique<CsvScanIterator>(schema_, input_, options_, buffer_bytes_, context);
}

}
