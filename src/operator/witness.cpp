#include "rqe/operator/witness.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/budget_allocator.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/sort/row_comparator.hpp"

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

namespace rqe {

namespace {

// FNV-1a over a fixed encoding: little-endian 64-bit lengths and scalar payloads, plus type and NULL tags.
class Fnv {
public:
    void byte(std::uint8_t value) noexcept {
        hash_ = (hash_ ^ value) * 1099511628211ULL;
    }

    void integer(std::uint64_t value) noexcept {
        for (int i = 0; i < 8; i++) {
            byte(static_cast<std::uint8_t>(value & 0xff));
            value >>= 8;
        }
    }

    // Exact hashing preserves floating-point bits, including NaNs and signed zero.
    // Normalized hashing follows the comparator instead, so -0.0 matches 0.0 and every NaN matches every other.
    void value(const Value& value, bool normalized) {
        byte(static_cast<std::uint8_t>(value.type()));
        byte(value.is_null() ? 0 : 1);
        if (value.is_null()) {
            return;
        }
        switch (value.type()) {
            case DataType::Int64:
                integer(std::bit_cast<std::uint64_t>(std::get<std::int64_t>(value.storage())));
                break;
            case DataType::Double: {
                double number = std::get<double>(value.storage());
                if (normalized && std::isnan(number)) {
                    number = std::numeric_limits<double>::quiet_NaN();
                } else if (normalized && number == 0.0) {
                    number = 0.0;
                }
                integer(std::bit_cast<std::uint64_t>(number));
                break;
            }
            case DataType::Boolean:
                byte(std::get<bool>(value.storage()) ? 1 : 0);
                break;
            case DataType::String: {
                const auto& text = std::get<ValueString>(value.storage());
                integer(text.size());
                for (unsigned char character : text) {
                    byte(character);
                }
                break;
            }
        }
    }

    [[nodiscard]] std::uint64_t hash() const noexcept {
        return hash_;
    }

private:
    std::uint64_t hash_ = 14695981039346656037ULL;
};

std::uint64_t fingerprint(const Row& row) {
    Fnv fnv;
    fnv.integer(row.column_count());
    for (std::size_t i = 0; i < row.column_count(); i++) {
        fnv.value(row.value(i), false);
    }
    return fnv.hash();
}

// The splitmix64 finalizer spreads every input bit across the result, which filter positions and weighted sums rely on.
std::uint64_t mix(std::uint64_t value) noexcept {
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    value ^= value >> 31;
    return value;
}

class ChildCallGuard {
public:
    explicit ChildCallGuard(bool* flag) noexcept : flag_(flag) {
        if (flag_) {
            *flag_ = true;
        }
    }
    ~ChildCallGuard() {
        if (flag_) {
            *flag_ = false;
        }
    }
    ChildCallGuard(const ChildCallGuard&) = delete;
    ChildCallGuard& operator=(const ChildCallGuard&) = delete;

private:
    bool* flag_;
};

}

using WitnessWords = std::vector<std::uint64_t, BudgetAllocator<std::uint64_t>>;

// Duplicate-insensitive facts about one side of a distinct or grouping operator, charged to the execution budget.
struct WitnessState::Facts {
    Facts(const WitnessCheck& check, MemoryBudget& budget)
        : keys(check.filter_bits / 64, 0, BudgetAllocator<std::uint64_t>{budget}),
          members(check.filter_bits / 64, 0, BudgetAllocator<std::uint64_t>{budget}),
          weighted(check.aggregates.size(), 0, BudgetAllocator<std::uint64_t>{budget}),
          totals(check.aggregates.size(), 0, BudgetAllocator<std::uint64_t>{budget}) {}

    std::uint64_t rows = 0;
    // Bit-vector filters of key hashes, and of full rows (Distinct) or group MIN and MAX values (Grouping).
    WitnessWords keys;
    WitnessWords members;
    // Per aggregate, the modular sums of key hash times contribution, and of the contributions alone.
    WitnessWords weighted;
    WitnessWords totals;
};

WitnessState::WitnessState() = default;
WitnessState::~WitnessState() = default;

WitnessCheck WitnessCheck::multiset() {
    return {Kind::Multiset, {}, {}};
}

WitnessCheck WitnessCheck::distinct(SortKey input_key) {
    return {Kind::Distinct, std::move(input_key), {}};
}

WitnessCheck WitnessCheck::grouping(SortKey input_key, std::vector<Aggregate> aggregates) {
    return {Kind::Grouping, std::move(input_key), std::move(aggregates)};
}

class WitnessIterator final : public Iterator {
public:
    WitnessIterator(std::unique_ptr<Iterator> child, std::shared_ptr<WitnessState> state,
                    WitnessRole role, Schema schema, std::optional<SortKey> order_key,
                    std::shared_ptr<const WitnessCheck> check, bool strict_order, ExecutionContext& context)
        : child_(std::move(child)), state_(std::move(state)), role_(role), context_(context),
          check_(std::move(check)), strict_order_(strict_order) {
        if (order_key) {
            comparator_.emplace(std::move(schema), std::move(*order_key), witness_stats_);
        }
    }

    ~WitnessIterator() override {
        try {
            close();
        } catch (...) {
            // Destruction must not propagate child cleanup failures.
        }
    }

    void open() override {
        if (is_open_ || role_open()) {
            throw std::logic_error("Witness role is already open");
        }
        if (role_ == WitnessRole::Output && state_->input_open_) {
            throw std::logic_error("Cannot open output while an independent input witness is open");
        }
        if (role_ == WitnessRole::Input && state_->output_open_ && !state_->pulling_child_) {
            throw std::logic_error("Input witness is outside the output pipeline");
        }
        if (role_ == WitnessRole::Input && state_->output_open_ && state_->input_claimed_) {
            throw std::logic_error("Witness input already claimed for this execution");
        }
        const bool claimed_input = role_ == WitnessRole::Input && state_->output_open_;
        if (role_ == WitnessRole::Output) {
            std::unique_ptr<WitnessState::Facts> input_facts;
            std::unique_ptr<WitnessState::Facts> output_facts;
            if (check_ && check_->kind != WitnessCheck::Kind::Multiset) {
                input_facts = std::make_unique<WitnessState::Facts>(*check_, context_.memory());
                output_facts = std::make_unique<WitnessState::Facts>(*check_, context_.memory());
            }
            state_->verifying_ = check_ != nullptr;
            state_->check_ = check_;
            state_->input_facts_ = std::move(input_facts);
            state_->input_summary_ = {};
            state_->input_complete_ = false;
            output_summary_ = {};
            output_facts_ = std::move(output_facts);
        }
        if (claimed_input) {
            state_->input_claimed_ = true;
        }
        role_open() = true;
        try {
            {
                ChildCallGuard guard{role_ == WitnessRole::Output ? &state_->pulling_child_ : nullptr};
                child_->open();
            }
            failed_ = false;
            is_open_ = true;
        } catch (...) {
            try {
                child_->close();
            } catch (...) {
                // Preserve the original open failure.
            }
            role_open() = false;
            if (claimed_input || role_ == WitnessRole::Output) {
                state_->input_claimed_ = false;
            }
            if (role_ == WitnessRole::Output) {
                end_session();
            }
            throw;
        }
    }

    bool next(Row& output) override {
        if (!is_open_) {
            throw std::logic_error("Witness iterator is not open");
        }
        if (failed_) {
            throw std::logic_error("Witness must be closed after a verification failure");
        }
        const bool record_input = role_ == WitnessRole::Input && state_->output_open_ && state_->verifying_;
        if (!comparator_ && !record_input && !check_) {
            return next_child(output);
        }
        try {
            Row candidate;
            if (!next_child(candidate)) {
                previous_.reset();
                if (record_input) {
                    state_->input_complete_ = true;
                }
                if (check_) {
                    verify_result();
                }
                return false;
            }
            std::optional<Row> retained;
            if (comparator_) {
                comparator_->validate_row(candidate);
                if (previous_) {
                    const int order = comparator_->compare(*previous_, candidate);
                    if (order > 0) {
                        throw std::runtime_error("Witness detected out-of-order rows");
                    }
                    if (order == 0 && strict_order_) {
                        throw std::runtime_error("Witness detected a repeated key");
                    }
                }
                // The old row is no longer needed once the comparison succeeds.
                previous_.reset();
                retained = candidate.clone(context_.memory());
            }
            if (record_input) {
                record(*state_->check_, state_->input_summary_, state_->input_facts_.get(), candidate, false);
            }
            if (check_) {
                record(*check_, output_summary_, output_facts_.get(), candidate, true);
            }
            output = std::move(candidate);
            previous_ = std::move(retained);
            return true;
        } catch (...) {
            previous_.reset();
            failed_ = true;
            throw;
        }
    }

    void close() override {
        if (!is_open_) {
            return;
        }
        is_open_ = false;
        role_open() = false;
        if (role_ == WitnessRole::Output) {
            state_->input_claimed_ = false;
            end_session();
        }
        previous_.reset();
        failed_ = false;
        child_->close();
    }

private:
    static void add_row(WitnessState::Summary& summary, const Row& row) {
        if (summary.count == std::numeric_limits<std::uint64_t>::max()) {
            throw std::overflow_error("Witness row count overflow");
        }
        const auto hash = fingerprint(row);
        summary.count++;
        summary.sum += hash;
        summary.sum_of_squares += hash * hash;
    }

    static void set_bits(WitnessWords& filter, std::uint64_t hash) {
        const std::uint64_t mask = filter.size() * 64 - 1;
        for (const auto position : {hash & mask, mix(hash) & mask}) {
            filter[position / 64] |= std::uint64_t{1} << (position % 64);
        }
    }

    static bool is_subset(const WitnessWords& small, const WitnessWords& large) {
        for (std::size_t i = 0; i < small.size(); i++) {
            if ((small[i] & ~large[i]) != 0) {
                return false;
            }
        }
        return true;
    }

    // Input rows address the key through the input key, and grouped output rows hold it in their leading columns.
    static std::uint64_t key_hash(const WitnessCheck& check, const Row& row, bool output) {
        Fnv fnv;
        for (std::size_t i = 0; i < check.input_key.size(); i++) {
            const bool leading = output && check.kind == WitnessCheck::Kind::Grouping;
            fnv.value(row.value(leading ? i : check.input_key[i].index), true);
        }
        return mix(fnv.hash());
    }

    static void record(const WitnessCheck& check, WitnessState::Summary& summary, WitnessState::Facts* facts,
                       const Row& row, bool output) {
        if (check.kind == WitnessCheck::Kind::Multiset) {
            add_row(summary, row);
            return;
        }
        if (facts->rows == std::numeric_limits<std::uint64_t>::max()) {
            throw std::overflow_error("Witness row count overflow");
        }
        facts->rows++;
        const auto key = key_hash(check, row, output);
        set_bits(facts->keys, key);
        if (check.kind == WitnessCheck::Kind::Distinct) {
            set_bits(facts->members, mix(fingerprint(row)));
            return;
        }
        for (std::size_t i = 0; i < check.aggregates.size(); i++) {
            const auto& aggregate = check.aggregates[i];
            const bool counts_rows = aggregate.function == AggregateFunction::CountRows;
            if (!output && counts_rows) {
                facts->weighted[i] += key;
                facts->totals[i] += 1;
                continue;
            }
            const Value& value = row.value(output ? check.input_key.size() + i : aggregate.column);
            std::uint64_t contribution = 0;
            switch (aggregate.function) {
                case AggregateFunction::CountRows:
                case AggregateFunction::Count:
                    if (output) {
                        contribution = std::bit_cast<std::uint64_t>(std::get<std::int64_t>(value.storage()));
                    } else {
                        contribution = value.is_null() ? 0 : 1;
                    }
                    break;
                case AggregateFunction::Sum:
                    // Floating-point sums depend on addition order, so only Int64 sums are reconciled.
                    if (value.type() != DataType::Int64) {
                        continue;
                    }
                    if (!value.is_null()) {
                        contribution = std::bit_cast<std::uint64_t>(std::get<std::int64_t>(value.storage()));
                    }
                    break;
                case AggregateFunction::Min:
                case AggregateFunction::Max:
                    if (!value.is_null()) {
                        Fnv fnv;
                        fnv.value(value, false);
                        set_bits(facts->members, mix(key ^ mix(fnv.hash() + i)));
                    }
                    continue;
                case AggregateFunction::Average:
                    continue;
            }
            facts->weighted[i] += key * contribution;
            facts->totals[i] += contribution;
        }
    }

    void verify_result() const {
        if (!state_->input_claimed_ || !state_->input_complete_) {
            throw std::runtime_error("Witness input did not reach normal EOF, so the result cannot be verified");
        }
        if (check_->kind == WitnessCheck::Kind::Multiset) {
            if (!(state_->input_summary_ == output_summary_)) {
                throw std::runtime_error("Witness input/output multiset verification failed");
            }
            return;
        }
        const auto& input = *state_->input_facts_;
        const auto& output = *output_facts_;
        if (output.rows > input.rows) {
            throw std::runtime_error("Witness output has more rows than its input");
        }
        if (input.keys != output.keys) {
            throw std::runtime_error("Witness input and output key sets differ");
        }
        if (!is_subset(output.members, input.members)) {
            throw std::runtime_error(check_->kind == WitnessCheck::Kind::Distinct ?
                                         "Witness output row does not occur in the input" :
                                         "Witness MIN or MAX value does not occur in its group");
        }
        if (input.weighted != output.weighted || input.totals != output.totals) {
            throw std::runtime_error("Witness aggregate values do not match the input");
        }
    }

    // Releases the session's shared verification state, including the charged filters.
    void end_session() noexcept {
        state_->verifying_ = false;
        state_->check_.reset();
        state_->input_facts_.reset();
        output_facts_.reset();
    }

    bool next_child(Row& output) {
        ChildCallGuard guard{role_ == WitnessRole::Output ? &state_->pulling_child_ : nullptr};
        return child_->next(output);
    }

    bool& role_open() noexcept {
        return role_ == WitnessRole::Input ? state_->input_open_ : state_->output_open_;
    }

    std::unique_ptr<Iterator> child_;
    std::shared_ptr<WitnessState> state_;
    WitnessRole role_;
    ExecutionContext& context_;
    ExecutionStats witness_stats_{};
    std::optional<RowComparator> comparator_;
    std::optional<Row> previous_;
    std::shared_ptr<const WitnessCheck> check_;
    WitnessState::Summary output_summary_{};
    std::unique_ptr<WitnessState::Facts> output_facts_;
    bool strict_order_;
    bool is_open_ = false;
    bool failed_ = false;
};

WitnessPlan::WitnessPlan(std::unique_ptr<Plan> child, std::shared_ptr<WitnessState> state,
                         WitnessRole role, std::optional<SortKey> order_key, bool verify_multiset)
    : child_(std::move(child)), state_(std::move(state)), role_(role), order_key_(std::move(order_key)) {
    if (!child_ || !state_) {
        throw std::invalid_argument("Witness requires a child and shared state");
    }
    if (role_ != WitnessRole::Input && role_ != WitnessRole::Output) {
        throw std::invalid_argument("Invalid witness role");
    }
    if ((order_key_ || verify_multiset) && role_ != WitnessRole::Output) {
        throw std::invalid_argument("Verification can only be enabled on an output witness");
    }
    if (verify_multiset) {
        check_ = std::make_shared<const WitnessCheck>(WitnessCheck::multiset());
    }
}

WitnessPlan::WitnessPlan(std::unique_ptr<Plan> child, std::shared_ptr<WitnessState> state, WitnessCheck check)
    : child_(std::move(child)), state_(std::move(state)), role_(WitnessRole::Output) {
    if (!child_ || !state_) {
        throw std::invalid_argument("Witness requires a child and shared state");
    }
    if (check.kind != WitnessCheck::Kind::Multiset) {
        if (check.filter_bits < 64 || !std::has_single_bit(check.filter_bits)) {
            throw std::invalid_argument("Witness filter size must be a power of two of at least 64 bits");
        }
        const auto& output = child_->schema();
        SortKey order;
        for (std::size_t i = 0; i < check.input_key.size(); i++) {
            const auto& column = check.input_key[i];
            order.emplace_back(check.kind == WitnessCheck::Kind::Grouping ? i : column.index,
                               column.direction, column.null_order);
        }
        const std::size_t expected = check.input_key.size() + check.aggregates.size();
        if (check.kind == WitnessCheck::Kind::Grouping && output.column_count() != expected) {
            throw std::invalid_argument("Grouping witness output must hold the key and one column per aggregate");
        }
        for (const auto& column : order) {
            if (column.index >= output.column_count()) {
                throw std::invalid_argument("Witness key column index out of range");
            }
        }
        order_key_ = std::move(order);
        strict_order_ = true;
    }
    check_ = std::make_shared<const WitnessCheck>(std::move(check));
}

const Schema& WitnessPlan::schema() const noexcept {
    return child_->schema();
}

std::unique_ptr<Iterator> WitnessPlan::make_iterator(ExecutionContext& context) const {
    auto child = child_->make_iterator(context);
    if (!child) {
        throw std::logic_error("Witness child plan returned a null iterator");
    }
    return std::make_unique<WitnessIterator>(std::move(child), state_, role_, child_->schema(),
                                             order_key_, check_, strict_order_, context);
}

}
