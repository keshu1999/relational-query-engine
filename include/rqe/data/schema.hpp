#ifndef RQE_DATA_SCHEMA_HPP
#define RQE_DATA_SCHEMA_HPP

#include "rqe/data/column.hpp"

#include <cstddef>
#include <optional>
#include <string_view>
#include <vector>

namespace rqe {

class Row;

class Schema {
public:
    explicit Schema(std::vector<Column> columns);

    void validate(const Row& row) const;

    [[nodiscard]] std::size_t column_count() const noexcept;
    [[nodiscard]] const Column& column(std::size_t index) const;

    // The index of the first column with this name, if any.
    [[nodiscard]] std::optional<std::size_t> find(std::string_view name) const;

private:
    std::vector<Column> columns_;
};

}

#endif
