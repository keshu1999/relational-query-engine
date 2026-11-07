#ifndef RQE_SORT_LOSER_TREE_HPP
#define RQE_SORT_LOSER_TREE_HPP

#include "rqe/data/row.hpp"
#include "rqe/execution/memory_budget.hpp"
#include "rqe/sort/row_comparator.hpp"

#include <cstddef>
#include <memory>
#include <vector>

namespace rqe {

// A cursor yielding rows in nondecreasing comparator order, returning false at the end.
class MergeSource {
public:
    virtual ~MergeSource() = default;

    // Returns an independently owned row.
    // Repeated normal EOF returns false.
    [[nodiscard]] virtual bool next(Row& output) = 0;
};

// Stable multiway merge of pre-sorted sources, where tied keys resolve to the lower source index, so callers must pass sources in original input order.
// Tree bookkeeping is reserved against the budget, and each source's current row carries its own storage charges.
// The comparator must outlive the tree.
// A source or allocation failure is terminal and leaves output unspecified.
class LoserTree {
public:
    LoserTree(std::vector<std::unique_ptr<MergeSource>> sources,
              const RowComparator& comparator, MemoryBudget& memory);

    // Bytes the constructor reserves for this many sources and their source objects, for merge planning.
    [[nodiscard]] static std::size_t bookkeeping_bytes(std::size_t sources) noexcept;

    // Streams the merged order.
    // Repeated normal EOF returns false.
    [[nodiscard]] bool next(Row& output);

private:
    [[nodiscard]] bool wins(std::size_t a, std::size_t b) const;
    [[nodiscard]] std::size_t build(std::size_t node);
    void advance(std::size_t slot);
    void replay(std::size_t slot);

    const RowComparator& comparator_;
    MemoryReservation bookkeeping_;
    std::vector<std::unique_ptr<MergeSource>> sources_;
    std::vector<Row> current_;
    std::vector<unsigned char> exhausted_;
    std::vector<std::size_t> losers_;
    std::size_t winner_ = 0;
    bool failed_ = false;
};

}

#endif
