#include "rqe/sort/loser_tree.hpp"

#include <stdexcept>
#include <utility>

namespace rqe {

namespace {

// A slot's state byte holds its offset up to 253, or one of these, so an offset of 254 or more counts as unknown.
constexpr std::uint8_t unknown_state = 254;
constexpr std::uint8_t exhausted_state = 255;

}

LoserTree::LoserTree(std::vector<std::unique_ptr<MergeSource>> sources,
                     const RowComparator& comparator, MemoryBudget& memory, bool coding)
    : comparator_(comparator), coding_(coding) {
    for (const auto& source : sources) {
        if (!source) {
            throw std::invalid_argument("Loser tree requires non-null merge sources");
        }
    }

    const std::size_t count = sources.size();
    bookkeeping_ = memory.reserve(bookkeeping_bytes(count));
    sources_ = std::move(sources);
    current_.resize(count);
    losers_.assign(count, 0);
    states_.assign(count, unknown_state);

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
    return sources * (sizeof(Row) + sizeof(std::size_t) + sizeof(std::uint8_t) +
                      sizeof(std::unique_ptr<MergeSource>) + source_object_bytes);
}

bool LoserTree::next(Row& output) {
    std::size_t offset = 0;
    return next(output, offset);
}

bool LoserTree::next(Row& output, std::size_t& offset) {
    if (failed_) {
        throw std::logic_error("Loser tree merge already failed");
    }
    if (sources_.empty() || exhausted(winner_)) {
        return false;
    }
    offset = offset_of(winner_);
    output = std::move(current_[winner_]);
    failed_ = true;
    advance(winner_);
    replay(winner_);
    failed_ = false;
    return true;
}

// Plays slot a against slot b and returns the winner, leaving the loser's offset against the winner.
// Exhausted slots lose, and equal keys go to the lower slot index for stability.
std::size_t LoserTree::play(std::size_t a, std::size_t b) {
    if (exhausted(a) || exhausted(b)) {
        if (exhausted(a) && exhausted(b)) {
            return a < b ? a : b;
        }
        return exhausted(a) ? b : a;
    }
    if (!coding_) {
        const int order = comparator_.compare(current_[a], current_[b]);
        return order < 0 || (order == 0 && a < b) ? a : b;
    }
    std::size_t loser_offset = 0;
    const int order = comparator_.compare_coded(current_[a], offset_of(a), current_[b], offset_of(b), loser_offset);
    const std::size_t winner = order < 0 || (order == 0 && a < b) ? a : b;
    set_offset(winner == a ? b : a, loser_offset);
    return winner;
}

bool LoserTree::exhausted(std::size_t slot) const noexcept {
    return states_[slot] == exhausted_state;
}

std::size_t LoserTree::offset_of(std::size_t slot) const noexcept {
    return states_[slot] >= unknown_state ? RowComparator::unknown_offset : states_[slot];
}

void LoserTree::set_offset(std::size_t slot, std::size_t offset) noexcept {
    states_[slot] = offset < unknown_state ? static_cast<std::uint8_t>(offset) : unknown_state;
}

// Plays the initial tournament for the subtree at node, storing each match's loser and returning its winner.
// Leaves k..2k-1 map to slots 0..k-1.
std::size_t LoserTree::build(std::size_t node) {
    if (node >= sources_.size()) {
        return node - sources_.size();
    }
    const std::size_t left = build(2 * node);
    const std::size_t right = build(2 * node + 1);
    const std::size_t winner = play(left, right);
    losers_[node] = winner == left ? right : left;
    return winner;
}

// A slot's next row is coded against its previous row, the winner just streamed, as every loser on its path is.
void LoserTree::advance(std::size_t slot) {
    Row row;
    std::size_t offset = 0;
    if (sources_[slot]->next_coded(row, offset)) {
        current_[slot] = std::move(row);
        set_offset(slot, coding_ ? offset : RowComparator::unknown_offset);
    } else {
        current_[slot] = Row{};
        states_[slot] = exhausted_state;
    }
}

void LoserTree::replay(std::size_t slot) {
    std::size_t challenger = slot;
    for (std::size_t node = (slot + sources_.size()) / 2; node >= 1; node /= 2) {
        const std::size_t winner = play(losers_[node], challenger);
        losers_[node] = winner == challenger ? losers_[node] : challenger;
        challenger = winner;
    }
    winner_ = challenger;
}

}
