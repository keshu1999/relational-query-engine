#include "rqe/sql/catalog.hpp"
#include "rqe/sql/text.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <fstream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <system_error>

namespace rqe::sql {

namespace fs = std::filesystem;

namespace {

std::string checked_name(const std::string& name, const char* what) {
    const bool valid = !name.empty() && (std::isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_') &&
                       std::all_of(name.begin(), name.end(), [](char c) {
                           return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
                       });
    if (!valid) {
        throw std::invalid_argument(std::string{what} + " name '" + name +
                                    "' must be letters, digits and underscores, starting with a letter or underscore");
    }
    return lower_case(name);
}

const char* type_token(DataType type) {
    switch (type) {
        case DataType::Int64:
            return "int64";
        case DataType::Double:
            return "double";
        case DataType::Boolean:
            return "boolean";
        case DataType::String:
            return "string";
    }
    return "string";
}

DataType parse_type(const std::string& token, const fs::path& file) {
    if (token == "int64") {
        return DataType::Int64;
    }
    if (token == "double") {
        return DataType::Double;
    }
    if (token == "boolean") {
        return DataType::Boolean;
    }
    if (token == "string") {
        return DataType::String;
    }
    throw std::invalid_argument("schema file " + file.string() + " names an unknown type '" + token + "'");
}

std::string csv_field(const std::string& text, char delimiter) {
    if (text.find_first_of(std::string{delimiter} + "\"\r\n") == std::string::npos) {
        return text;
    }
    std::string quoted = "\"";
    for (char c : text) {
        quoted += c == '"' ? std::string{"\"\""} : std::string(1, c);
    }
    return quoted + "\"";
}

// Reads one RFC 4180 record, returning false at the end of the input, and keeps whether each field was quoted.
bool read_record(std::istream& in, char delimiter, std::vector<std::string>& fields, std::vector<bool>& quoted) {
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

Catalog::Catalog(fs::path root) : root_(std::move(root)) {
    fs::create_directories(root_);
}

const fs::path& Catalog::root() const noexcept {
    return root_;
}

fs::path Catalog::folder(const std::string& database) const {
    return root_ / checked_name(database, "Database");
}

void Catalog::create_database(const std::string& name, bool if_not_exists) {
    const fs::path path = folder(name);
    if (fs::exists(path)) {
        if (if_not_exists) {
            return;
        }
        throw std::invalid_argument("database '" + name + "' already exists");
    }
    fs::create_directory(path);
}

void Catalog::drop_database(const std::string& name, bool if_exists) {
    const fs::path path = folder(name);
    if (!fs::is_directory(path)) {
        if (if_exists) {
            return;
        }
        throw std::invalid_argument("unknown database '" + name + "'");
    }
    fs::remove_all(path);
}

bool Catalog::has_database(const std::string& name) const {
    return fs::is_directory(folder(name));
}

std::vector<std::string> Catalog::databases() const {
    std::vector<std::string> names;
    for (const auto& entry : fs::directory_iterator(root_)) {
        if (entry.is_directory()) {
            names.push_back(entry.path().filename().string());
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

std::vector<std::string> Catalog::tables(const std::string& database) const {
    if (!has_database(database)) {
        throw std::invalid_argument("unknown database '" + database + "'");
    }
    std::vector<std::string> names;
    for (const auto& entry : fs::directory_iterator(folder(database))) {
        if (entry.path().extension() == ".schema") {
            names.push_back(entry.path().stem().string());
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

bool Catalog::has_table(const std::string& database, const std::string& table) const {
    return fs::exists(folder(database) / (checked_name(table, "Table") + ".schema"));
}

TableInfo Catalog::table(const std::string& database, const std::string& table) const {
    if (!has_database(database)) {
        throw std::invalid_argument("unknown database '" + database + "'");
    }
    const std::string name = checked_name(table, "Table");
    const fs::path schema_file = folder(database) / (name + ".schema");
    std::ifstream in{schema_file};
    if (!in) {
        throw std::invalid_argument("unknown table '" + table + "' in database '" + database + "'");
    }
    std::vector<Column> columns;
    std::vector<bool> unique;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) {
            continue;
        }
        std::vector<std::string> parts;
        std::stringstream fields{line};
        for (std::string part; std::getline(fields, part, '\t');) {
            parts.push_back(part);
        }
        if (parts.size() != 4) {
            throw std::invalid_argument("schema file " + schema_file.string() + " has a malformed line '" + line + "'");
        }
        columns.emplace_back(parts[0], parse_type(parts[1], schema_file), parts[2] == "nullable");
        unique.push_back(parts[3] == "unique");
    }
    return TableInfo{name, Schema{std::move(columns)}, std::move(unique), folder(database) / (name + ".csv")};
}

TableInfo Catalog::create_table(const std::string& database, const std::string& table, const Schema& schema,
                                const std::vector<bool>& unique) {
    if (!has_database(database)) {
        throw std::invalid_argument("unknown database '" + database + "'");
    }
    const std::string name = checked_name(table, "Table");
    if (has_table(database, name)) {
        throw std::invalid_argument("table '" + table + "' already exists");
    }
    if (schema.column_count() == 0) {
        throw std::invalid_argument("a table needs at least one column");
    }
    for (std::size_t i = 0; i < schema.column_count(); i++) {
        const auto& column = schema.column(i);
        if (column.name.empty() || column.name.find_first_of("\t\r\n") != std::string::npos) {
            throw std::invalid_argument("column names must be non-empty and hold no tab or line break");
        }
        for (std::size_t j = 0; j < i; j++) {
            if (lower_case(schema.column(j).name) == lower_case(column.name)) {
                throw std::invalid_argument("column '" + column.name + "' appears twice");
            }
        }
    }
    const fs::path data = folder(database) / (name + ".csv");
    {
        std::ofstream out{data, std::ios::binary | std::ios::trunc};
        for (std::size_t i = 0; i < schema.column_count(); i++) {
            out << (i == 0 ? "" : ",") << csv_field(schema.column(i).name, ',');
        }
        out << '\n';
        if (!out) {
            throw std::runtime_error("cannot write " + data.string());
        }
    }
    // The schema file is written last, so a table exists only once its data file does.
    const fs::path schema_file = folder(database) / (name + ".schema");
    std::ofstream out{schema_file, std::ios::trunc};
    for (std::size_t i = 0; i < schema.column_count(); i++) {
        const auto& column = schema.column(i);
        out << column.name << '\t' << type_token(column.type) << '\t' << (column.nullable ? "nullable" : "not null")
            << '\t' << (i < unique.size() && unique[i] ? "unique" : "-") << '\n';
    }
    if (!out) {
        throw std::runtime_error("cannot write " + schema_file.string());
    }
    out.close();
    return this->table(database, name);
}

void Catalog::drop_table(const std::string& database, const std::string& table, bool if_exists) {
    if (!has_table(database, table)) {
        if (if_exists) {
            return;
        }
        throw std::invalid_argument("unknown table '" + table + "'");
    }
    const std::string name = checked_name(table, "Table");
    fs::remove(folder(database) / (name + ".schema"));
    fs::remove(folder(database) / (name + ".csv"));
}

fs::path Catalog::scratch_path(const std::string& database, const std::string& table) const {
    static std::mt19937_64 random{std::random_device{}()};
    return folder(database) / ("." + checked_name(table, "Table") + "-" + std::to_string(random()) + ".tmp");
}

char delimiter_for(const fs::path& file) {
    return lower_case(file.extension().string()) == ".tsv" ? '\t' : ',';
}

Schema infer_schema(const fs::path& file) {
    std::ifstream in{file, std::ios::binary};
    if (!in) {
        throw std::invalid_argument("cannot open " + file.string());
    }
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
