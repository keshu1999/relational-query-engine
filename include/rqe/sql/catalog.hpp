#ifndef RQE_SQL_CATALOG_HPP
#define RQE_SQL_CATALOG_HPP

#include "rqe/data/schema.hpp"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace rqe {
class MemoryBudget;
}

namespace rqe::sql {

// A stored table: its schema, which columns are UNIQUE, and the CSV file that holds its rows under a header line.
struct TableInfo {
    std::string name;
    Schema schema;
    std::vector<bool> unique;
    std::filesystem::path data;
};

// Databases as folders under a data root, and tables as a CSV file and a schema file in their database's folder.
// Database and table names are letters, digits and underscores, starting with a letter or underscore, and match without regard to case.
class Catalog {
public:
    // Creates the root folder if it does not exist.
    explicit Catalog(std::filesystem::path root);

    [[nodiscard]] const std::filesystem::path& root() const noexcept;

    void create_database(const std::string& name, bool if_not_exists);
    // Returns the hidden folder where files the system refused to delete remain, or an empty path when nothing does.
    std::filesystem::path drop_database(const std::string& name, bool if_exists);
    [[nodiscard]] bool has_database(const std::string& name) const;
    [[nodiscard]] std::vector<std::string> databases() const;

    [[nodiscard]] std::vector<std::string> tables(const std::string& database) const;
    [[nodiscard]] bool has_table(const std::string& database, const std::string& table) const;
    // Throws invalid_argument for a missing database or table.
    [[nodiscard]] TableInfo table(const std::string& database, const std::string& table) const;

    // Throws if the table could not be created: an unknown database, a table or data file already there, or invalid columns.
    void check_new_table(const std::string& database, const std::string& table, const Schema& schema) const;
    // Writes the schema and a CSV file holding only the header, and returns the new table.
    // A non-empty rows names a staged CSV file, checked by the caller, that becomes the table's data instead.
    // Once rows is renamed into place, rows_taken is called, so the caller knows its file is gone even if CREATE then fails.
    // Either both files appear or neither does, unless the system refuses to withdraw a published one, which the error then names.
    TableInfo create_table(const std::string& database, const std::string& table, const Schema& schema,
                           const std::vector<bool>& unique, const std::filesystem::path& rows = {},
                           const std::function<void()>& rows_taken = {});
    // Returns where a data file the system refused to delete remains, or an empty path when nothing does.
    std::filesystem::path drop_table(const std::string& database, const std::string& table, bool if_exists);

    // A fresh path in the database's folder for a file that replaces a table only once it is complete.
    [[nodiscard]] std::filesystem::path scratch_path(const std::string& database, const std::string& table) const;

private:
    [[nodiscard]] std::filesystem::path folder(const std::string& database) const;

    std::filesystem::path root_;
};

// The delimiter a file's extension implies: a tab for .tsv in any case, and a comma otherwise.
[[nodiscard]] char delimiter_for(const std::filesystem::path& file);

// Infers a schema from a CSV or TSV file whose header names the columns, typing each column by its first non-empty value.
// True or false in any case make it BOOLEAN, a whole number that fits 64 bits INTEGER, another number DOUBLE, and anything else TEXT.
// A quoted empty value means TEXT, a column empty in every row is TEXT, and every inferred column is nullable, since later rows may be empty.
// Throws invalid_argument for a missing file, a missing header, or a file without any data row.
[[nodiscard]] Schema infer_schema(const std::filesystem::path& file);

// Copies every line after the header of one CSV file to the end of a table's CSV file, through a copy buffer charged to memory.
// A table edited by hand may have lost its final line break, which is restored first so the new rows start on their own line.
// Every read and write is checked and the final size confirmed, and any failure cuts the table back to its old size.
// The streams are unbuffered and the header is skipped, and the copy buffer is charged to the statement's budget.
void append_rows(const std::filesystem::path& from, const std::filesystem::path& to, MemoryBudget& memory, std::size_t buffer_bytes);

}

#endif
