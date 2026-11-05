#ifndef RQE_EXAMPLES_WITNESSING_HPP
#define RQE_EXAMPLES_WITNESSING_HPP

#include "query_plans.hpp"

#include "rqe/operator/sort.hpp"
#include "rqe/operator/witness.hpp"

#include <memory>
#include <utility>

namespace rqe::queries {

// Places the operator that build creates between an input witness and an output witness that share fresh state.
template <typename Build>
std::unique_ptr<Plan> witness_operator(std::unique_ptr<Plan> child, const QueryOptions& options, WitnessCheck check,
                                       Build&& build) {
    if (!options.witnessed) {
        return build(std::move(child));
    }
    auto state = std::make_shared<WitnessState>();
    auto input = std::make_unique<WitnessPlan>(std::move(child), state, WitnessRole::Input);
    check.filter_bits = options.witness_filter_bits;
    return std::make_unique<WitnessPlan>(build(std::move(input)), state, std::move(check));
}

// A plain sort is witnessed by its key order and full-row multiset preservation.
inline std::unique_ptr<Plan> witnessed_sort(std::unique_ptr<Plan> child, const QueryOptions& options, const SortKey& key) {
    if (!options.witnessed) {
        return std::make_unique<SortPlan>(std::move(child), key);
    }
    auto state = std::make_shared<WitnessState>();
    auto input = std::make_unique<WitnessPlan>(std::move(child), state, WitnessRole::Input);
    auto sort = std::make_unique<SortPlan>(std::move(input), key);
    return std::make_unique<WitnessPlan>(std::move(sort), state, WitnessRole::Output, key, true);
}

}

#endif
