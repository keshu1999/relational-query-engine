#ifndef RQE_EXAMPLES_WITNESSING_HPP
#define RQE_EXAMPLES_WITNESSING_HPP

#include "query_plans.hpp"

#include "rqe/operator/filter.hpp"
#include "rqe/operator/hash_join.hpp"
#include "rqe/operator/in_stream.hpp"
#include "rqe/operator/merge_join.hpp"
#include "rqe/operator/project.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/operator/witness.hpp"

#include <cstddef>
#include <memory>
#include <numeric>
#include <utility>
#include <vector>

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

// A filter is witnessed by requiring its output to be exactly the input rows that satisfy the predicate.
inline std::unique_ptr<Plan> witnessed_filter(std::unique_ptr<Plan> child, const QueryOptions& options,
                                              const RowPredicate& predicate) {
    return witness_operator(std::move(child), options, WitnessCheck::filter(predicate),
                            [&](std::unique_ptr<Plan> input) {
        return std::make_unique<FilterPlan>(std::move(input), predicate);
    });
}

// A projection is witnessed by requiring its output to be exactly the input rows' chosen columns.
inline std::unique_ptr<Plan> witnessed_project(std::unique_ptr<Plan> child, const QueryOptions& options,
                                               const std::vector<std::size_t>& columns) {
    return witness_operator(std::move(child), options, WitnessCheck::projection(columns),
                            [&](std::unique_ptr<Plan> input) {
        return std::make_unique<ProjectPlan>(std::move(input), columns);
    });
}

// Witnesses a distinct or grouping that build places in a Sort or InStream, calling build with the grouping to run.
// Witnessed, that grouping also computes the counts with_witness_counts adds, and a witnessed projection removes them afterwards.
// A streamed witness also checks each group exactly, which needs an operator that emits each group right after its input, as InStream does.
template <typename Build>
std::unique_ptr<Plan> witnessed_grouping(std::unique_ptr<Plan> child, const QueryOptions& options, const SortKey& key,
                                         const Grouping& grouping, Build&& build, bool streamed = false) {
    if (!options.witnessed) {
        return build(std::move(child), grouping);
    }
    const Schema input = child->schema();
    const Grouping counted = with_witness_counts(input, grouping);
    const bool distinct = grouping.mode == Grouping::Mode::Distinct;
    auto check = distinct ? WitnessCheck::distinct(key) : WitnessCheck::grouping(key, counted.aggregates);
    check.streamed = streamed;
    auto plan = witness_operator(std::move(child), options, std::move(check), [&](std::unique_ptr<Plan> operator_input) {
        return build(std::move(operator_input), counted);
    });
    const std::size_t requested = distinct ? input.column_count() + (grouping.row_count.empty() ? 0 : 1)
                                           : key.size() + grouping.aggregates.size();
    if (plan->schema().column_count() == requested) {
        return plan;
    }
    std::vector<std::size_t> columns(requested);
    std::iota(columns.begin(), columns.end(), std::size_t{0});
    return witnessed_project(std::move(plan), options, columns);
}

// A distinct or grouping inside Sort, witnessed by its counts and filters.
inline std::unique_ptr<Plan> witnessed_in_sort(std::unique_ptr<Plan> child, const QueryOptions& options,
                                               const SortKey& key, const Grouping& grouping) {
    return witnessed_grouping(std::move(child), options, key, grouping,
                              [&](std::unique_ptr<Plan> input, const Grouping& run) {
        return std::make_unique<SortPlan>(std::move(input), key, run);
    });
}

// A distinct or grouping in InStream over input already sorted on key, witnessed exactly group by group.
inline std::unique_ptr<Plan> witnessed_in_stream(std::unique_ptr<Plan> child, const QueryOptions& options,
                                                 const SortKey& key, const Grouping& grouping) {
    return witnessed_grouping(std::move(child), options, key, grouping,
                              [&](std::unique_ptr<Plan> input, const Grouping& run) {
        return std::make_unique<InStreamPlan>(std::move(input), key, run);
    }, true);
}

// Places a MergeJoin between left and right input witnesses and a join output witness that share fresh state.
inline std::unique_ptr<Plan> witnessed_join(std::unique_ptr<Plan> left, std::unique_ptr<Plan> right,
                                            const SortKey& left_key, const SortKey& right_key, MergeJoinMode mode,
                                            const QueryOptions& options) {
    if (!options.witnessed) {
        return std::make_unique<MergeJoinPlan>(std::move(left), std::move(right), left_key, right_key, mode);
    }
    auto state = std::make_shared<WitnessState>();
    auto left_input = std::make_unique<WitnessPlan>(std::move(left), state, WitnessRole::Input);
    auto right_input = std::make_unique<WitnessPlan>(std::move(right), state, WitnessRole::RightInput);
    auto join = std::make_unique<MergeJoinPlan>(std::move(left_input), std::move(right_input), left_key, right_key,
                                                mode);
    return std::make_unique<WitnessPlan>(std::move(join), state, WitnessCheck::join(mode, left_key, right_key));
}

// Places a HashJoin between left and right input witnesses and an unordered join output witness that share fresh state.
inline std::unique_ptr<Plan> witnessed_hash_join(std::unique_ptr<Plan> left, std::unique_ptr<Plan> right,
                                                 const SortKey& left_key, const SortKey& right_key, MergeJoinMode mode,
                                                 const QueryOptions& options) {
    if (!options.witnessed) {
        return std::make_unique<HashJoinPlan>(std::move(left), std::move(right), left_key, right_key, mode);
    }
    auto state = std::make_shared<WitnessState>();
    auto left_input = std::make_unique<WitnessPlan>(std::move(left), state, WitnessRole::Input);
    auto right_input = std::make_unique<WitnessPlan>(std::move(right), state, WitnessRole::RightInput);
    auto join = std::make_unique<HashJoinPlan>(std::move(left_input), std::move(right_input), left_key, right_key,
                                               mode);
    return std::make_unique<WitnessPlan>(std::move(join), state, WitnessCheck::unordered_join(mode, left_key, right_key));
}

}

#endif
