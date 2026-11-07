#include "rqe/data/schema.hpp"
#include "rqe/data/row.hpp"

#include <cstddef>
#include <optional>
#include <string_view>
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

std::optional<std::size_t> Schema::find(std::string_view name) const {
    for (std::size_t i = 0; i < columns_.size(); i++) {
        if (columns_[i].name == name) {
            return i;
        }
    }
    return std::nullopt;
}

// Checks the value count, each value's declared type, and that NULL appears only in nullable columns.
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
