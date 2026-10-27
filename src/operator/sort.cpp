#include "rqe/operator/sort.hpp"
#include "rqe/data/schema.hpp"

#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace rqe {

SortPlan::SortPlan(std::unique_ptr<Plan> child, SortKey key)
    : child_(std::move(child)), key_(std::move(key)) {

    if (!child_) {
        throw std::invalid_argument("SortPlan requires a child plan");
    }

    for (const auto& column : key_) {
        if (column.index >= child_->schema().column_count()) {
            throw std::invalid_argument(
                "Sort key column index out of range: " +
                std::to_string(column.index));
        }
    }
}

const Schema& SortPlan::schema() const noexcept {
    return child_->schema();
}

}
