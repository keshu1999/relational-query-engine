#include "rqe/data/schema.hpp"

namespace rqe {

Schema::Schema(std::vector<Column> columns) : columns_(std::move(columns)) {
}

std::size_t Schema::column_count() const noexcept {
    return columns_.size();
}

const Column& Schema::column(std::size_t index) const {
    return columns_.at(index);
}

}
