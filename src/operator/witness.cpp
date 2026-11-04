#include "rqe/operator/witness.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/sort/row_comparator.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <variant>

namespace rqe {

namespace {

// Fixed encoding of little-endian 64-bit lengths and scalar payloads, plus type and NULL tags.
// Floating-point bits are preserved, including NaNs and signed zero.
std::uint64_t fingerprint(const Row& row) {
    std::uint64_t hash = 14695981039346656037ULL;
    const auto byte = [&hash](std::uint8_t value) {
        hash = (hash ^ value) * 1099511628211ULL;
    };
    const auto integer = [&byte](std::uint64_t value) {
        for (int i = 0; i < 8; i++) {
            byte(static_cast<std::uint8_t>(value & 0xff));
            value >>= 8;
        }
    };
    integer(row.column_count());
    for (std::size_t i = 0; i < row.column_count(); i++) {
        const auto& value = row.value(i);
        byte(static_cast<std::uint8_t>(value.type()));
        byte(value.is_null() ? 0 : 1);
        if (value.is_null()) {
            continue;
        }
        switch (value.type()) {
            case DataType::Int64:
                integer(std::bit_cast<std::uint64_t>(std::get<std::int64_t>(value.storage())));
                break;
            case DataType::Double:
                integer(std::bit_cast<std::uint64_t>(std::get<double>(value.storage())));
                break;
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
    return hash;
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

class WitnessIterator final : public Iterator {
public:
    WitnessIterator(std::unique_ptr<Iterator> child, std::shared_ptr<WitnessState> state,
                    WitnessRole role, Schema schema, std::optional<SortKey> order_key,
                    bool verify_multiset, ExecutionContext& context)
        : child_(std::move(child)), state_(std::move(state)), role_(role), context_(context),
          verify_multiset_(verify_multiset) {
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
            state_->verify_multiset_ = verify_multiset_;
            state_->input_summary_ = {};
            state_->input_complete_ = false;
            output_summary_ = {};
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
                state_->verify_multiset_ = false;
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
        const bool record_input = role_ == WitnessRole::Input && state_->output_open_
                                  && state_->verify_multiset_;
        if (!comparator_ && !record_input && !verify_multiset_) {
            return next_child(output);
        }
        try {
            Row candidate;
            if (!next_child(candidate)) {
                previous_.reset();
                if (record_input) {
                    state_->input_complete_ = true;
                }
                if (verify_multiset_ && (!state_->input_claimed_ || !state_->input_complete_
                                         || !(state_->input_summary_ == output_summary_))) {
                    throw std::runtime_error("Witness input/output multiset verification failed");
                }
                return false;
            }
            std::optional<Row> retained;
            if (comparator_) {
                comparator_->validate_row(candidate);
                if (previous_ && comparator_->compare(*previous_, candidate) > 0) {
                    throw std::runtime_error("Witness detected out-of-order rows");
                }
                // The old row is no longer needed once the comparison succeeds.
                previous_.reset();
                retained = candidate.clone(context_.memory());
            }
            if (record_input) {
                add_row(state_->input_summary_, candidate);
            }
            if (verify_multiset_) {
                add_row(output_summary_, candidate);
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
            state_->verify_multiset_ = false;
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
    WitnessState::Summary output_summary_{};
    bool verify_multiset_;
    bool is_open_ = false;
    bool failed_ = false;
};

WitnessPlan::WitnessPlan(std::unique_ptr<Plan> child, std::shared_ptr<WitnessState> state,
                         WitnessRole role, std::optional<SortKey> order_key, bool verify_multiset)
    : child_(std::move(child)), state_(std::move(state)), role_(role),
      order_key_(std::move(order_key)), verify_multiset_(verify_multiset) {
    if (!child_ || !state_) {
        throw std::invalid_argument("Witness requires a child and shared state");
    }
    if (role_ != WitnessRole::Input && role_ != WitnessRole::Output) {
        throw std::invalid_argument("Invalid witness role");
    }
    if ((order_key_ || verify_multiset_) && role_ != WitnessRole::Output) {
        throw std::invalid_argument("Verification can only be enabled on an output witness");
    }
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
                                             order_key_, verify_multiset_, context);
}

}
