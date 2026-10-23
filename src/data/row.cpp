#include "rqe/data/row.hpp"

#include <cstddef>
#include <utility>
#include <vector>

namespace rqe {

Row::Row(std::vector<Value> values) : values_(std::move(values)) {
}

std::size_t Row::column_count() const noexcept {
    return values_.size();
}

const Value& Row::value(std::size_t index) const {
    return values_.at(index);
}

}
