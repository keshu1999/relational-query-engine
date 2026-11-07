#ifndef RQE_OPERATOR_WITNESS_HPP
#define RQE_OPERATOR_WITNESS_HPP

#include "rqe/execution/plan.hpp"
#include "rqe/grouping/grouping.hpp"
#include "rqe/operator/filter.hpp"
#include "rqe/operator/merge_join.hpp"
#include "rqe/sort/sort_key.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace rqe {

// Input is an operator's first input, and RightInput is the second input of a binary operator such as MergeJoin.
enum class WitnessRole { Input, RightInput, Output };

// The check an output witness runs at normal exhaustion, where Multiset and Filter require exactly the (qualifying) input rows.
// Distinct and Grouping require strictly increasing keys and equal bit-vector key filters, so a match is probabilistic evidence and a mismatch proves an error.
// Grouping also reconciles key-weighted COUNT and Int64 SUM totals and finds every MIN and MAX in its group's input.
// Join pairs per-key group facts from both sorted inputs to predict every result row, and Project requires exactly the input rows' chosen columns.
struct WitnessCheck {
    enum class Kind {
        Multiset,
        Distinct,
        Grouping,
        Filter,
        Join,
        Project
    };

    Kind kind;
    // Key columns in the input schema, with the order the operator sorted them in, or for Join the left input's key.
    SortKey input_key;
    std::vector<Aggregate> aggregates;
    // Size of each bit-vector filter, a power of two of at least 64.
    // Larger filters detect errors on more keys.
    std::size_t filter_bits = std::size_t{1} << 15;
    RowPredicate predicate;
    MergeJoinMode join_mode = MergeJoinMode::Inner;
    SortKey right_key;
    // For Project, the input columns each output row holds, in order.
    std::vector<std::size_t> columns;

    [[nodiscard]] static WitnessCheck multiset();
    [[nodiscard]] static WitnessCheck distinct(SortKey input_key);
    [[nodiscard]] static WitnessCheck grouping(SortKey input_key, std::vector<Aggregate> aggregates);
    [[nodiscard]] static WitnessCheck filter(RowPredicate predicate);
    [[nodiscard]] static WitnessCheck join(MergeJoinMode mode, SortKey left_key, SortKey right_key);
    [[nodiscard]] static WitnessCheck projection(std::vector<std::size_t> columns);
};

// Single-threaded: one input may join an output session during a child pull.
class WitnessState {
public:
    WitnessState();
    ~WitnessState();
    WitnessState(const WitnessState&) = delete;
    WitnessState& operator=(const WitnessState&) = delete;

private:
    friend class WitnessIterator;
    struct Summary {
        std::uint64_t count = 0;
        std::uint64_t sum = 0;
        std::uint64_t sum_of_squares = 0;
        bool operator==(const Summary&) const = default;
    };
    struct Facts;
    struct JoinFacts;
    bool input_open_ = false;
    bool right_input_open_ = false;
    bool output_open_ = false;
    bool input_claimed_ = false;
    bool right_input_claimed_ = false;
    bool pulling_child_ = false;
    bool verifying_ = false;
    bool input_complete_ = false;
    bool right_input_complete_ = false;
    Summary input_summary_{};
    std::shared_ptr<const WitnessCheck> check_;
    std::unique_ptr<Facts> input_facts_;
    std::unique_ptr<JoinFacts> join_facts_;
};

// Result checks run only at normal exhaustion.
class WitnessPlan final : public Plan {
public:
    WitnessPlan(std::unique_ptr<Plan> child, std::shared_ptr<WitnessState> state,
                WitnessRole role, std::optional<SortKey> order_key = std::nullopt,
                bool verify_multiset = false);

    // An output witness running an operator-specific result check.
    // Distinct and Grouping derive their strict key order from the check.
    WitnessPlan(std::unique_ptr<Plan> child, std::shared_ptr<WitnessState> state, WitnessCheck check);

    [[nodiscard]] const Schema& schema() const noexcept override;
    [[nodiscard]] std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override;

private:
    std::unique_ptr<Plan> child_;
    std::shared_ptr<WitnessState> state_;
    WitnessRole role_;
    std::optional<SortKey> order_key_;
    std::shared_ptr<const WitnessCheck> check_;
    bool strict_order_ = false;
};

}

#endif
