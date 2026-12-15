#ifndef RQE_SQL_CSV_SCHEMA_HPP
#define RQE_SQL_CSV_SCHEMA_HPP

#include "rqe/data/schema.hpp"

#include <filesystem>

namespace rqe::sql {

// The delimiter a file's extension implies: a tab for .tsv in any case, and a comma otherwise.
[[nodiscard]] char delimiter_for(const std::filesystem::path& file);

// Infers a schema from a CSV or TSV file whose header names the columns, typing each column by its first non-empty value.
// True or false in any case make it BOOLEAN, a whole number that fits 64 bits INTEGER, another number DOUBLE, and anything else TEXT.
// A quoted empty value means TEXT, a column empty in every row is TEXT, and every inferred column is nullable, since later rows may be empty.
// Throws invalid_argument for a missing file, a missing header, or a file without any data row.
[[nodiscard]] Schema infer_schema(const std::filesystem::path& file);

}

#endif
