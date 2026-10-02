#ifndef RQE_DATA_SCHEMA_HPP
#define RQE_DATA_SCHEMA_HPP

#include "rqe/data/column.hpp"

#include <cstddef>
#include <stdexcept>
#include <utility>
#include <vector>

namespace rqe {

class Row;

class Schema {
    public:
        explicit Schema(std::vector<Column> columns);

        void validate(const Row &row) const;

        [[nodiscard]] std::size_t column_count() const noexcept;
        [[nodiscard]] const Column& column(std::size_t index) const;

    private:
        std::vector<Column> columns_;
};

}

#endif
