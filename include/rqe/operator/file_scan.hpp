#ifndef RQE_OPERATOR_FILE_SCAN_HPP
#define RQE_OPERATOR_FILE_SCAN_HPP

#include "rqe/data/schema.hpp"
#include "rqe/execution/plan.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>

namespace rqe {

// Reads the versioned run-file format, opening only when the iterator opens.
// Caller keeps the input immutable and present while each iterator reads it.
class FileScanPlan final : public Plan {
public:
    // A nullopt limit means unlimited, and a limit of zero emits no rows.
    // Limited scans stop without draining the rest of the file or verifying its footer.
    FileScanPlan(
        Schema schema,
        std::filesystem::path input,
        std::size_t buffer_bytes,
        std::optional<std::uint64_t> row_limit = std::nullopt
    );

    [[nodiscard]] const Schema& schema() const noexcept override;
    [[nodiscard]] std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override;

private:
    Schema schema_;
    std::filesystem::path input_;
    std::size_t buffer_bytes_;
    std::optional<std::uint64_t> row_limit_;
};

}

#endif
