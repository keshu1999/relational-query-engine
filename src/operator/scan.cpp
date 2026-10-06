#include "rqe/operator/scan.hpp"

#include <memory>
#include <utility>

namespace rqe {



ScanPlan::ScanPlan(Schema schema, std::vector<Row> rows)
    : schema_(std::move(schema)),
    rows_(std::make_shared<const std::vector<Row>>(std::move(rows))) {
    for (const auto& row: *rows_) {
        schema_.validate(row);
    }
}

const Schema& ScanPlan::schema() const noexcept {
    return schema_;
}

}
