#ifndef RQE_OPERATOR_CSV_SCAN_HPP
#define RQE_OPERATOR_CSV_SCAN_HPP

#include "rqe/data/schema.hpp"
#include "rqe/execution/plan.hpp"
#include "rqe/storage/csv.hpp"

#include <cstddef>
#include <filesystem>
#include <memory>

namespace rqe {

// Reads a CSV file as rows of a declared schema, one record per next() call, opening the file when the iterator opens.
// Every field must parse as its column's type, and an empty unquoted field must be in a nullable column.
// Malformed input throws invalid_argument naming the file and line, and a failed iterator must be closed before reuse.
class CsvScanPlan final : public Plan {
public:
    CsvScanPlan(Schema schema, std::filesystem::path input, CsvOptions options = {}, std::size_t buffer_bytes = 65536);

    [[nodiscard]] const Schema& schema() const noexcept override;

    [[nodiscard]] std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override;

private:
    Schema schema_;
    std::filesystem::path input_;
    CsvOptions options_;
    std::size_t buffer_bytes_;
};

}

#endif
