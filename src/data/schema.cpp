#include "rqe/data/schema.hpp"
#include "rqe/data/row.hpp"

#include <cstddef>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace rqe {

Schema::Schema(std::vector<Column> columns) : columns_(std::move(columns)) {
}

std::size_t Schema::column_count() const noexcept {
    return columns_.size();
}

const Column& Schema::column(std::size_t index) const {
    return columns_.at(index);
}

/**
    Validates the following:
    1. The number of values = number of columns
    2. Each value's type matches the column's declared type
    3. NULL appearing only in nullable columns
*/
void Schema::validate(const Row& row) const {
    if (row.column_count() != column_count()) {
        throw std::invalid_argument("Row column count does not match schema");
    }

    for (std::size_t i = 0; i < column_count(); i++) {
        const auto& col = column(i);
        const auto& val = row.value(i);

        if (val.type() != col.type) {
            throw std::invalid_argument("Type mismatch at column " + std::to_string(i));
        }

        if (val.is_null() && !col.nullable) {
            throw std::invalid_argument("NULL in non-nullable column " + std::to_string(i));
        }
    }
}

}
