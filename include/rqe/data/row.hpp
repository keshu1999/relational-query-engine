#ifndef RQE_DATA_ROW_HPP
#define RQE_DATA_ROW_HPP

#include "rqe/data/value.hpp"

#include <cstddef>
#include <stdexcept>
#include <utility>
#include <vector>

namespace rqe {

class Row {
    public:
        Row() = default;
        explicit Row(std::vector<Value> values);

        [[nodiscard]] std::size_t column_count() const noexcept;
        [[nodiscard]] const Value& value(std::size_t index) const;

    private:
        std::vector<Value> values_;
};

}

#endif
