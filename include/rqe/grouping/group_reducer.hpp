#ifndef RQE_GROUPING_GROUP_REDUCER_HPP
#define RQE_GROUPING_GROUP_REDUCER_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/memory_budget.hpp"
#include "rqe/grouping/grouping.hpp"
#include "rqe/sort/sort_key.hpp"

#include <cstddef>
#include <vector>

namespace rqe {

// Shared by Sort and InStream, it moves rows through three record formats: input rows, intermediate rows that hold partial aggregates, and output rows.
// Intermediate rows are what Sort keeps in memory, spills and merges, so combining two of them must merge partial states rather than count rows.
// In Distinct mode all three formats are the input row itself.
class GroupReducer {
public:
    // Throws invalid_argument for out-of-range columns or an aggregate the column type cannot support.
    GroupReducer(const Schema& input, SortKey key, Grouping grouping);

    [[nodiscard]] const Schema& intermediate_schema() const noexcept;
    [[nodiscard]] const SortKey& intermediate_key() const noexcept;
    [[nodiscard]] const Schema& output_schema() const noexcept;
    [[nodiscard]] Grouping::Mode mode() const noexcept;

    // Validates one input row and builds its intermediate row from budgeted storage.
    [[nodiscard]] Row initialize(Row input, MemoryBudget& budget) const;

    // Absorbs a later intermediate row whose key ties into an earlier one, leaving the later row empty.
    // Integer overflow in a count or sum throws overflow_error.
    void combine(Row& into, Row&& from) const;

    // Converts one finished group's intermediate row into its output row.
    [[nodiscard]] Row finalize(Row intermediate, MemoryBudget& budget) const;

private:
    Schema input_schema_;
    Grouping grouping_;
    SortKey key_;
    SortKey intermediate_key_;
    Schema intermediate_schema_;
    Schema output_schema_;
    // First intermediate column of each aggregate; Average uses two, its sum and then its count.
    std::vector<std::size_t> state_columns_;
    bool has_average_ = false;
};

}

#endif
