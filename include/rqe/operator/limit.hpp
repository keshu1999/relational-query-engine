#ifndef RQE_OPERATOR_LIMIT_HPP
#define RQE_OPERATOR_LIMIT_HPP

#include "rqe/data/schema.hpp"
#include "rqe/execution/plan.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace rqe {

// Skips the first offset rows of its child and then streams at most limit rows, or all the rest without a limit.
// Once the limit is reached it closes its child at once, so the operators below free their memory before the consumer is done.
class LimitPlan final : public Plan {
public:
    LimitPlan(std::unique_ptr<Plan> child, std::optional<std::uint64_t> limit, std::uint64_t offset = 0);

    [[nodiscard]] const Schema& schema() const noexcept override;

    [[nodiscard]] std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override;

private:
    std::unique_ptr<Plan> child_;
    std::optional<std::uint64_t> limit_;
    std::uint64_t offset_;
};

// Streams each child's rows in turn, as UNION ALL does, opening each child only after the previous one ends.
// Children must agree on column count and types, and the output takes the first child's names and every child's nullability.
class ConcatPlan final : public Plan {
public:
    explicit ConcatPlan(std::vector<std::unique_ptr<Plan>> children);

    [[nodiscard]] const Schema& schema() const noexcept override;

    [[nodiscard]] std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override;

private:
    std::vector<std::unique_ptr<Plan>> children_;
    Schema schema_;
};

}

#endif
