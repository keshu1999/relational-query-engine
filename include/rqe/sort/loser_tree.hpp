#ifndef RQE_SORT_LOSER_TREE_HPP
#define RQE_SORT_LOSER_TREE_HPP

#include "rqe/data/row.hpp"
#include "rqe/execution/memory_budget.hpp"
#include "rqe/sort/row_comparator.hpp"

#include <cstddef>
#include <cstdint>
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

    // Like next(), and also sets offset to the first key position where the row differs from this source's previous row.
    // A source's first row has offset 0, and a source that keeps no offsets reports RowComparator::unknown_offset.
    [[nodiscard]] virtual bool next_coded(Row& output, std::size_t& offset) {
        offset = RowComparator::unknown_offset;
        return next(output);
    }
};

// Stable multiway merge of pre-sorted sources, where tied keys resolve to the lower source index, so callers must pass sources in original input order.
// Offset-value codes settle most matches without reading key columns, since every loser on the winner's path is coded against that winner.
// Tree bookkeeping is reserved against the budget, each source's current row carries its own storage charges, and the comparator must outlive the tree.
// A source or allocation failure is terminal and leaves output unspecified.
class LoserTree {
public:
    // Without coding, every match compares key columns from the first, and streamed offsets are unknown.
    LoserTree(std::vector<std::unique_ptr<MergeSource>> sources,
              const RowComparator& comparator, MemoryBudget& memory, bool coding = true);

    // Bytes the constructor reserves for this many sources and their source objects, for merge planning.
    [[nodiscard]] static std::size_t bookkeeping_bytes(std::size_t sources) noexcept;

    // Streams the merged order.
    // Repeated normal EOF returns false.
    [[nodiscard]] bool next(Row& output);
    // Also sets offset to the first key position where the row differs from the previous row streamed, or 0 for the first row.
    // It is RowComparator::unknown_offset when a source kept no offsets.
    [[nodiscard]] bool next(Row& output, std::size_t& offset);

private:
    [[nodiscard]] std::size_t play(std::size_t a, std::size_t b);
    [[nodiscard]] bool exhausted(std::size_t slot) const noexcept;
    [[nodiscard]] std::size_t offset_of(std::size_t slot) const noexcept;
    void set_offset(std::size_t slot, std::size_t offset) noexcept;
    [[nodiscard]] std::size_t build(std::size_t node);
    void advance(std::size_t slot);
    void replay(std::size_t slot);

    const RowComparator& comparator_;
    MemoryReservation bookkeeping_;
    std::vector<std::unique_ptr<MergeSource>> sources_;
    std::vector<Row> current_;
    std::vector<std::size_t> losers_;
    // Each slot's offset against the row it last lost to, or for the winner, against the previous row streamed, or that the slot is exhausted.
    std::vector<std::uint8_t> states_;
    std::size_t winner_ = 0;
    bool coding_ = true;
    bool failed_ = false;
};

}

#endif
