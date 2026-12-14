#include "rqe/sql/catalog.hpp"
#include "rqe/execution/memory_budget.hpp"
#include "rqe/sql/checked_file.hpp"
#include "rqe/storage/failure.hpp"
#include "rqe/storage/publish_file.hpp"
#include "rqe/sql/text.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <vector>

#if !defined(_WIN32)
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <string_view>
#include <unistd.h>
#endif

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

// The names in a folder, read with POSIX calls where they exist.
// std::filesystem's directory iteration in GCC's library ends the program when memory runs out, while these report it.
std::vector<std::string> names_in(const fs::path& folder) {
    std::vector<std::string> names;
#if defined(_WIN32)
    for (const auto& entry : fs::directory_iterator(folder)) {
        names.push_back(entry.path().filename().string());
    }
#else
    const std::unique_ptr<DIR, int (*)(DIR*)> directory{::opendir(folder.c_str()), ::closedir};
    if (!directory) {
        throw fs::filesystem_error("cannot open directory", folder, std::error_code{errno, std::generic_category()});
    }
    while (true) {
        // A successful call between two reads may still set errno, so it is cleared right before each one.
        errno = 0;
        const dirent* entry = ::readdir(directory.get());
        if (!entry) {
            if (errno != 0) {
                throw fs::filesystem_error("cannot read directory", folder, std::error_code{errno, std::generic_category()});
            }
            break;
        }
        const std::string_view name{entry->d_name};
        if (name != "." && name != "..") {
            names.emplace_back(name);
        }
    }
#endif
    return names;
}

#if !defined(_WIN32)
// Removes every entry of an open folder, emptying subfolders first, and closes the descriptor it takes.
// An entry the system refuses to remove is left exactly as it is, since another name may share its contents.
// Nothing here allocates through operator new, so running out of memory cannot stop a dropped database's files from going.
// Each pass rereads the folder, since removing entries while listing it may skip some, and the passes stop once one removes nothing.
void remove_entries(int folder) noexcept {
    DIR* listing = ::fdopendir(folder);
    if (!listing) {
        ::close(folder);
        return;
    }
    for (bool removed = true; removed;) {
        removed = false;
        ::rewinddir(listing);
        while (const dirent* entry = ::readdir(listing)) {
            const char* name = entry->d_name;
            if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0) {
                continue;
            }
            if (::unlinkat(::dirfd(listing), name, 0) == 0) {
                removed = true;
                continue;
            }
            const int child = ::openat(::dirfd(listing), name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (child >= 0) {
                remove_entries(child);
                removed = ::unlinkat(::dirfd(listing), name, AT_REMOVEDIR) == 0 || removed;
            }
        }
    }
    ::closedir(listing);
}
#endif

// Removes a folder and everything in it as far as it can, leaving what it cannot remove for a later cleanup.
void remove_folder(const fs::path& path) noexcept {
#if defined(_WIN32)
    try {
        fs::remove_all(path);
    } catch (...) {
    }
#else
    const int folder = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (folder >= 0) {
        remove_entries(folder);
        ::rmdir(path.c_str());
    }
#endif
}


// Names a file a failed statement created and could not remove, or nothing when it was removed.
std::string leftover(const fs::path& path, const std::error_code& error) {
    return error ? ", and " + path.string() + " could not be removed: " + error.message() : std::string{};
}

// Writes a whole file and checks it after closing, since a full disk may fail only when the last bytes are flushed.
// It sets created to whether the file may exist, so a failed write still tells its caller whether there is a file to remove.
// An open that throws counts as created, since libstdc++ creates the file before allocating the stream's buffer.
template <class Write>
void write_file(const fs::path& path, std::ios::openmode mode, bool& created, Write write) {
    created = true;
    std::ofstream out{path, mode | std::ios::trunc};
    created = out.is_open();
    write(out);
    out.close();
    if (!out) {
        throw std::runtime_error("cannot write " + path.string());
    }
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

fs::path Catalog::drop_database(const std::string& name, bool if_exists) {
    const fs::path path = folder(name);
    if (!fs::is_directory(path)) {
        if (if_exists) {
            return {};
        }
        throw std::invalid_argument("unknown database '" + name + "'");
    }
    // Renaming onto an existing empty folder would replace it, so the hidden name is one that nothing holds yet.
    static std::mt19937_64 random{std::random_device{}()};
    fs::path parked;
    do {
        parked = root_ / (".rqe-dropped-" + std::to_string(random()));
    } while (fs::exists(fs::symlink_status(parked)));
    // Moving the folder aside is the one step that drops the database, so it is either whole or gone.
    fs::rename(path, parked);
    // Only this folder is ever removed, and anything the system refuses to delete stays in it for the user to remove.
    remove_folder(parked);
    std::error_code ignored;
    if (fs::exists(fs::symlink_status(parked, ignored))) {
        return parked;
    }
    return {};
}

bool Catalog::has_database(const std::string& name) const {
    return fs::is_directory(folder(name));
}

std::vector<std::string> Catalog::databases() const {
    std::vector<std::string> names;
    for (auto& name : names_in(root_)) {
        // A hidden folder is a dropped database still being removed, never one a name can reach.
        if (!name.starts_with(".") && fs::is_directory(root_ / name)) {
            names.push_back(std::move(name));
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
    const fs::path database_folder = folder(database);
    for (const auto& name : names_in(database_folder)) {
        const fs::path file = database_folder / name;
        if (file.extension() == ".schema" && fs::is_regular_file(file)) {
            names.push_back(file.stem().string());
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

bool Catalog::has_table(const std::string& database, const std::string& table) const {
    // Only a schema file makes a table, so a directory that happens to share the name is not one.
    return fs::is_regular_file(folder(database) / (checked_name(table, "Table") + ".schema"));
}

TableInfo Catalog::table(const std::string& database, const std::string& table) const {
    if (!has_database(database)) {
        throw std::invalid_argument("unknown database '" + database + "'");
    }
    const std::string name = checked_name(table, "Table");
    const fs::path schema_file = folder(database) / (name + ".schema");
    // Only a schema file names a table, so a directory that shares the name is reported as unknown.
    CheckedFileBuffer buffer{schema_file};
    if (!buffer.is_open() || !fs::is_regular_file(schema_file)) {
        throw std::invalid_argument("unknown table '" + table + "' in database '" + database + "'");
    }
    // A failed read throws, whether a disk error from the buffer or a lack of memory in the stream, instead of cutting the schema short.
    std::istream in{&buffer};
    in.exceptions(std::ios::badbit);
    std::vector<Column> columns;
    std::vector<bool> unique;
    std::string line;
    while (std::getline(in, line)) {
        // A schema saved with CRLF line ends reads as one saved with LF.
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        std::vector<std::string> parts;
        std::stringstream fields{line};
        fields.exceptions(std::ios::badbit);
        for (std::string part; std::getline(fields, part, '\t');) {
            parts.push_back(part);
        }
        // A line holds exactly four fields, with the flags the catalog writes, so a damaged file is reported instead of changing constraints.
        if (parts.size() != 4 || line.back() == '\t' || (parts[2] != "nullable" && parts[2] != "not null") ||
            (parts[3] != "unique" && parts[3] != "-")) {
            throw std::invalid_argument("schema file " + schema_file.string() + " has a malformed line '" + line + "'");
        }
        columns.emplace_back(parts[0], parse_type(parts[1], schema_file), parts[2] == "nullable");
        unique.push_back(parts[3] == "unique");
    }
    if (columns.empty()) {
        throw std::invalid_argument("schema file " + schema_file.string() + " lists no columns");
    }
    return TableInfo{name, Schema{std::move(columns)}, std::move(unique), folder(database) / (name + ".csv")};
}

void Catalog::check_new_table(const std::string& database, const std::string& table, const Schema& schema) const {
    if (!has_database(database)) {
        throw std::invalid_argument("unknown database '" + database + "'");
    }
    const std::string name = checked_name(table, "Table");
    if (has_table(database, name)) {
        throw std::invalid_argument("table '" + table + "' already exists");
    }
    // A data file without a schema is not a table, but it may be a file someone placed there, so it is never replaced.
    // Anything else at the schema's name, such as a link, is kept the same way, and a directory fails publication on its own.
    const auto existing = fs::symlink_status(folder(database) / (name + ".csv"));
    if (fs::exists(existing) && !fs::is_directory(existing)) {
        throw std::invalid_argument("database '" + database + "' already holds a file " + name + ".csv, which CREATE TABLE will not replace");
    }
    const auto schema_entry = fs::symlink_status(folder(database) / (name + ".schema"));
    if (fs::exists(schema_entry) && !fs::is_directory(schema_entry)) {
        throw std::invalid_argument("database '" + database + "' already holds an entry " + name + ".schema, which CREATE TABLE will not replace");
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
}

TableInfo Catalog::create_table(const std::string& database, const std::string& table, const Schema& schema,
                                const std::vector<bool>& unique, const fs::path& rows, const std::function<void()>& rows_taken) {
    check_new_table(database, table, schema);
    const std::string name = checked_name(table, "Table");
    const fs::path data = folder(database) / (name + ".csv");
    const fs::path schema_file = folder(database) / (name + ".schema");
    // Both files are written under scratch names, or the data is the caller's staged rows, and renamed into place.
    // The schema goes last, since it is what makes the table exist, so a failed CREATE leaves no table.
    const fs::path data_scratch = rows.empty() ? scratch_path(database, name) : rows;
    const fs::path schema_scratch = scratch_path(database, name);
    bool data_created = false;
    bool schema_created = false;
    bool data_published = false;
    bool schema_published = false;
    try {
        if (rows.empty()) {
            write_file(data_scratch, std::ios::binary, data_created, [&](std::ostream& out) {
                for (std::size_t i = 0; i < schema.column_count(); i++) {
                    out << (i == 0 ? "" : ",") << csv_field(schema.column(i).name, ',');
                }
                out << '\n';
            });
        }
        write_file(schema_scratch, std::ios::out, schema_created, [&](std::ostream& out) {
            for (std::size_t i = 0; i < schema.column_count(); i++) {
                const auto& column = schema.column(i);
                out << column.name << '\t' << type_token(column.type) << '\t' << (column.nullable ? "nullable" : "not null")
                    << '\t' << (i < unique.size() && unique[i] ? "unique" : "-") << '\n';
            }
        });
        publish_new_file(data_scratch, data);
        data_published = true;
        if (!rows.empty() && rows_taken) {
            rows_taken();
        }
        publish_new_file(schema_scratch, schema_file);
        schema_published = true;
        // Reading the table back is the last step that can fail, so it still rolls the files back.
        return this->table(database, name);
    } catch (...) {
        // Only a scratch file this call created and did not rename into place is removed, and every file left behind is named.
        const std::error_code data_scratch_left = data_created && !data_published ? discard_file(data_scratch) : std::error_code{};
        const std::error_code schema_scratch_left = schema_created && !schema_published ? discard_file(schema_scratch) : std::error_code{};
        const std::error_code schema_left = schema_published ? discard_file(schema_file) : std::error_code{};
        const std::error_code data_left = data_published ? discard_file(data) : std::error_code{};
        if (schema_left || data_left || schema_scratch_left || data_scratch_left) {
            rethrow_adding(leftover(schema_file, schema_left) + leftover(data, data_left) + leftover(schema_scratch, schema_scratch_left) +
                           leftover(data_scratch, data_scratch_left));
        }
        throw;
    }
}

fs::path Catalog::drop_table(const std::string& database, const std::string& table, bool if_exists) {
    if (!has_table(database, table)) {
        if (if_exists) {
            return {};
        }
        throw std::invalid_argument("unknown table '" + table + "'");
    }
    const std::string name = checked_name(table, "Table");
    const fs::path schema_file = folder(database) / (name + ".schema");
    const fs::path data = folder(database) / (name + ".csv");
    // Not const, so returning it moves rather than copies, and nothing allocates once the table is gone.
    fs::path parked = scratch_path(database, name);
    // The data file moves aside first and the schema goes last, so the table is either still whole or gone.
    const bool has_data = fs::exists(data);
    if (has_data) {
        fs::rename(data, parked);
    }
    try {
        fs::remove(schema_file);
    } catch (...) {
        // A data file that cannot be moved back is named with both paths, so the table's rows can be restored by hand.
        std::error_code restore;
        if (has_data) {
            fs::rename(parked, data, restore);
        }
        if (restore) {
            rethrow_adding(", and the table's data file stays at " + parked.string() + ", since it could not be moved back to " +
                           data.string() + ": " + restore.message());
        }
        throw;
    }
    // The table is gone, and a moved data file the system refuses to remove is left as it is and returned for the caller to report.
    if (has_data && discard_file(parked)) {
        return parked;
    }
    return {};
}

void append_rows(const fs::path& from, const fs::path& to, MemoryBudget& memory, std::size_t buffer_bytes) {
    const auto fail = [&to] { return std::runtime_error("cannot append rows to " + to.string()); };
    const auto charge = memory.reserve(buffer_bytes);
    std::vector<char> buffer(buffer_bytes);
    std::ifstream in;
    in.rdbuf()->pubsetbuf(nullptr, 0);
    in.open(from, std::ios::binary);
    // The header is skipped rather than read, so even a very long one takes no memory.
    if (!in.is_open() || !in.ignore(std::numeric_limits<std::streamsize>::max(), '\n') || in.eof()) {
        throw fail();
    }
    const std::uintmax_t rows_bytes = fs::file_size(from) - static_cast<std::uintmax_t>(in.gcount());
    const std::uintmax_t size = fs::file_size(to);
    bool ends_line = true;
    if (size > 0) {
        std::ifstream last;
        last.rdbuf()->pubsetbuf(nullptr, 0);
        last.open(to, std::ios::binary);
        char byte = 0;
        if (!last || !last.seekg(-1, std::ios::end) || !last.get(byte)) {
            throw fail();
        }
        ends_line = byte == '\n';
    }
    try {
        std::ofstream out;
        out.rdbuf()->pubsetbuf(nullptr, 0);
        out.open(to, std::ios::binary | std::ios::app);
        if (!ends_line) {
            out.put('\n');
        }
        std::uintmax_t copied = 0;
        while (out) {
            in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = in.gcount();
            if (count <= 0) {
                break;
            }
            out.write(buffer.data(), count);
            copied += static_cast<std::uintmax_t>(count);
        }
        out.close();
        if (!out || in.bad() || copied != rows_bytes || fs::file_size(to) != size + (ends_line ? 0 : 1) + rows_bytes) {
            throw fail();
        }
    } catch (...) {
        std::error_code error;
        fs::resize_file(to, size, error);
        // A table that cannot be cut back may keep some of the new rows, so the error says how to tell, and that a retry could repeat them.
        if (error) {
            rethrow_adding(", and its original length of " + std::to_string(size) + " bytes could not be restored (" + error.message() +
                           "), so it may hold some of the new rows: check the table before running the INSERT again");
        }
        throw;
    }
}

fs::path Catalog::scratch_path(const std::string& database, const std::string& table) const {
    static std::mt19937_64 random{std::random_device{}()};
    // The name leaves the table out, so a table name near the file name limit still has room for its scratch file.
    // It is one that nothing holds yet, so writing or renaming to it never touches someone else's file.
    (void)checked_name(table, "Table");
    fs::path path;
    do {
        path = folder(database) / (".scratch-" + std::to_string(random()) + ".tmp");
    } while (fs::exists(fs::symlink_status(path)));
    return path;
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
