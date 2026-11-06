#include "rqe/sort/loser_tree.hpp"

#include <stdexcept>
#include <utility>

namespace rqe {

LoserTree::LoserTree(std::vector<std::unique_ptr<MergeSource>> sources,
                     const RowComparator& comparator, MemoryBudget& memory)
    : comparator_(comparator) {
    for (const auto& source : sources) {
        if (!source) {
            throw std::invalid_argument("Loser tree requires non-null merge sources");
        }
    }

    const std::size_t count = sources.size();
    bookkeeping_ = memory.reserve(bookkeeping_bytes(count));
    sources_ = std::move(sources);
    current_.resize(count);
    exhausted_.assign(count, 0);
    losers_.assign(count, 0);

    if (count > 0) {
        for (std::size_t slot = 0; slot < count; slot++) {
            advance(slot);
        }
        winner_ = build(1);
    }
}

std::size_t LoserTree::bookkeeping_bytes(std::size_t sources) noexcept {
    // The tree also owns each source object, estimated at one small allocation apiece.
    constexpr std::size_t source_object_bytes = 64;
    return sources * (sizeof(Row) + sizeof(std::size_t) + sizeof(unsigned char) +
                      sizeof(std::unique_ptr<MergeSource>) + source_object_bytes);
}

bool LoserTree::next(Row& output) {
    if (failed_) {
        throw std::logic_error("Loser tree merge already failed");
    }
    if (sources_.empty() || exhausted_[winner_]) {
        return false;
    }
    output = std::move(current_[winner_]);
    failed_ = true;
    advance(winner_);
    replay(winner_);
    failed_ = false;
    return true;
}

// True when slot a's row precedes slot b's.
// Exhausted slots order last, and equal keys resolve to the lower slot index for stability.
bool LoserTree::wins(std::size_t a, std::size_t b) const {
    if (exhausted_[a] || exhausted_[b]) {
        if (exhausted_[a] && exhausted_[b]) {
            return a < b;
        }
        return exhausted_[b] != 0;
    }
    const int order = comparator_.compare(current_[a], current_[b]);
    if (order != 0) {
        return order < 0;
    }
    return a < b;
}

// Plays the initial tournament for the subtree at node, storing each match's loser and returning its winner.
// Leaves k..2k-1 map to slots 0..k-1.
std::size_t LoserTree::build(std::size_t node) {
    if (node >= sources_.size()) {
        return node - sources_.size();
    }
    const std::size_t left = build(2 * node);
    const std::size_t right = build(2 * node + 1);
    if (wins(left, right)) {
        losers_[node] = right;
        return left;
    }
    losers_[node] = left;
    return right;
}

void LoserTree::advance(std::size_t slot) {
    Row row;
    if (sources_[slot]->next(row)) {
        current_[slot] = std::move(row);
    } else {
        current_[slot] = Row{};
        exhausted_[slot] = 1;
    }
}

void LoserTree::replay(std::size_t slot) {
    std::size_t challenger = slot;
    for (std::size_t node = (slot + sources_.size()) / 2; node >= 1; node /= 2) {
        if (wins(losers_[node], challenger)) {
            std::swap(losers_[node], challenger);
        }
    }
    winner_ = challenger;
}

}
