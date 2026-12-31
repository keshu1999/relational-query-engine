#include "rqe/sql/csv_schema.hpp"
#include "rqe/execution/interrupt.hpp"
#include "rqe/sql/checked_file.hpp"
#include "rqe/sql/text.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <istream>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace rqe::sql {

namespace fs = std::filesystem;

namespace {

// Reads one RFC 4180 record, returning false at the end of the input, and keeps whether each field was quoted.
// Inference can read millions of records before a column shows its type, so each record checks for an interrupt.
bool read_record(std::istream& in, char delimiter, std::vector<std::string>& fields, std::vector<bool>& quoted) {
    check_interrupt();
    fields.clear();
    quoted.clear();
    int c = in.get();
    if (c == std::char_traits<char>::eof()) {
        return false;
    }
    std::string field;
    bool in_quotes = false;
    bool was_quoted = false;
    while (true) {
        if (c == std::char_traits<char>::eof()) {
            if (in_quotes) {
                throw std::invalid_argument("unterminated quoted field");
            }
            break;
        }
        const char ch = static_cast<char>(c);
        if (in_quotes) {
            if (ch == '"') {
                if (in.peek() == '"') {
                    field.push_back('"');
                    in.get();
                } else {
                    in_quotes = false;
                }
            } else {
                field.push_back(ch);
            }
        } else if (ch == '"' && field.empty()) {
            in_quotes = true;
            was_quoted = true;
        } else if (ch == delimiter) {
            fields.push_back(std::move(field));
            quoted.push_back(was_quoted);
            field.clear();
            was_quoted = false;
        } else if (ch == '\n' || ch == '\r') {
            if (ch == '\r' && in.peek() == '\n') {
                in.get();
            }
            break;
        } else {
            field.push_back(ch);
        }
        c = in.get();
    }
    fields.push_back(std::move(field));
    quoted.push_back(was_quoted);
    return true;
}

DataType value_type(const std::string& text) {
    const std::string folded = lower_case(text);
    if (folded == "true" || folded == "false") {
        return DataType::Boolean;
    }
    const char* begin = text.data();
    const char* end = text.data() + text.size();
    std::int64_t integer = 0;
    const auto whole = std::from_chars(begin, end, integer);
    if (whole.ec == std::errc{} && whole.ptr == end) {
        return DataType::Int64;
    }
    double real = 0;
    const auto number = std::from_chars(begin, end, real);
    const bool has_digit = std::any_of(text.begin(), text.end(), [](char c) {
        return std::isdigit(static_cast<unsigned char>(c));
    });
    if (number.ec == std::errc{} && number.ptr == end && has_digit) {
        return DataType::Double;
    }
    return DataType::String;
}

}

char delimiter_for(const fs::path& file) {
    return lower_case(file.extension().string()) == ".tsv" ? '\t' : ',';
}

Schema infer_schema(const fs::path& file) {
    CheckedFileBuffer buffer{file};
    if (!buffer.is_open()) {
        throw std::invalid_argument("cannot open " + file.string());
    }
    // A failed read throws, rather than looking like the end of the file and inferring from part of it.
    std::istream in{&buffer};
    in.exceptions(std::ios::badbit);
    // A UTF-8 byte-order mark, as spreadsheets often write, is not part of the first column's name.
    std::array<char, 3> mark{};
    in.read(mark.data(), mark.size());
    if (in.gcount() != 3 || mark != std::array<char, 3>{'\xEF', '\xBB', '\xBF'}) {
        in.clear();
        in.seekg(0);
    }
    const char delimiter = delimiter_for(file);
    std::vector<std::string> header;
    std::vector<bool> quoted;
    if (!read_record(in, delimiter, header, quoted) || (header.size() == 1 && header[0].empty())) {
        throw std::invalid_argument(file.string() + " has no header line");
    }
    std::vector<std::optional<DataType>> types(header.size());
    std::size_t typed = 0;
    std::size_t rows = 0;
    std::vector<std::string> fields;
    while (typed < header.size() && read_record(in, delimiter, fields, quoted)) {
        if (fields.size() == 1 && fields[0].empty() && !quoted[0]) {
            continue;
        }
        rows++;
        if (fields.size() != header.size()) {
            throw std::invalid_argument(file.string() + " data row " + std::to_string(rows) + " has " +
                                        std::to_string(fields.size()) + " fields, but the header has " +
                                        std::to_string(header.size()));
        }
        for (std::size_t i = 0; i < fields.size(); i++) {
            if (types[i] || (fields[i].empty() && !quoted[i])) {
                continue;
            }
            types[i] = fields[i].empty() ? DataType::String : value_type(fields[i]);
            typed++;
        }
    }
    if (rows == 0) {
        throw std::invalid_argument(file.string() + " has no data rows, so its column types cannot be inferred");
    }
    std::vector<Column> columns;
    for (std::size_t i = 0; i < header.size(); i++) {
        columns.emplace_back(header[i], types[i].value_or(DataType::String), true);
    }
    return Schema{std::move(columns)};
}

}
