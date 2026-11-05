#ifndef RQE_OPERATOR_WITNESS_HPP
#define RQE_OPERATOR_WITNESS_HPP

#include "rqe/execution/plan.hpp"
#include "rqe/grouping/grouping.hpp"
#include "rqe/sort/sort_key.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace rqe {

enum class WitnessRole { Input, Output };

// The operator-specific result check an output witness runs at normal exhaustion against its paired input witness.
// Multiset requires the output to preserve the input rows exactly.
// Distinct and Grouping require strictly increasing output keys and equal duplicate-insensitive bit-vector filters of input and output keys, so a match is probabilistic evidence while a mismatch proves an error.
// Grouping also reconciles key-weighted sums of COUNT(*), COUNT(column) and Int64 SUM, and checks that every MIN and MAX value occurs in its group's input.
struct WitnessCheck {
    enum class Kind {
        Multiset,
        Distinct,
        Grouping
    };

    Kind kind;
    // Key columns in the input schema, with the order the operator sorted them in.
    SortKey input_key;
    std::vector<Aggregate> aggregates;
    // Size of each bit-vector filter, a power of two of at least 64; larger filters detect errors on more keys.
    std::size_t filter_bits = std::size_t{1} << 15;

    [[nodiscard]] static WitnessCheck multiset();
    [[nodiscard]] static WitnessCheck distinct(SortKey input_key);
    [[nodiscard]] static WitnessCheck grouping(SortKey input_key, std::vector<Aggregate> aggregates);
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
    bool input_open_ = false;
    bool output_open_ = false;
    bool input_claimed_ = false;
    bool pulling_child_ = false;
    bool verifying_ = false;
    bool input_complete_ = false;
    Summary input_summary_{};
    std::shared_ptr<const WitnessCheck> check_;
    std::unique_ptr<Facts> input_facts_;
};

// Result checks run only at normal exhaustion.
class WitnessPlan final : public Plan {
public:
    WitnessPlan(std::unique_ptr<Plan> child, std::shared_ptr<WitnessState> state,
                WitnessRole role, std::optional<SortKey> order_key = std::nullopt,
                bool verify_multiset = false);

    // An output witness running an operator-specific result check; Distinct and Grouping derive their strict key order from the check.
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
