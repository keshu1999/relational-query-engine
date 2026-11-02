#ifndef RQE_OPERATOR_WITNESS_HPP
#define RQE_OPERATOR_WITNESS_HPP

#include "rqe/execution/plan.hpp"
#include "rqe/sort/sort_key.hpp"

#include <cstdint>
#include <memory>
#include <optional>

namespace rqe {

enum class WitnessRole { Input, Output };

// Single-threaded: one input may join an output session during a child pull.
class WitnessState {
public:
    WitnessState() = default;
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
    bool input_open_ = false;
    bool output_open_ = false;
    bool input_claimed_ = false;
    bool pulling_child_ = false;
    bool verify_multiset_ = false;
    bool input_complete_ = false;
    Summary input_summary_{};
};

// Multiset checks are probabilistic; they run only at normal exhaustion.
class WitnessPlan final : public Plan {
public:
    WitnessPlan(std::unique_ptr<Plan> child, std::shared_ptr<WitnessState> state,
                WitnessRole role, std::optional<SortKey> order_key = std::nullopt,
                bool verify_multiset = false);
    [[nodiscard]] const Schema& schema() const noexcept override;
    [[nodiscard]] std::unique_ptr<Iterator> make_iterator(ExecutionContext& context) const override;

private:
    std::unique_ptr<Plan> child_;
    std::shared_ptr<WitnessState> state_;
    WitnessRole role_;
    std::optional<SortKey> order_key_;
    bool verify_multiset_;
};

}

#endif
