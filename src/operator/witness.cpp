#include "rqe/operator/witness.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/budget_allocator.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/operator/file_scan.hpp"
#include "rqe/operator/sort.hpp"
#include "rqe/sort/key_comparator.hpp"
#include "rqe/sort/row_comparator.hpp"
#include "rqe/storage/run_file.hpp"
#include "rqe/storage/temp_run_file.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

namespace rqe {

namespace {

// Feeds a value to a hash as a fixed encoding: type and NULL tags, then little-endian 64-bit lengths and scalar payloads.
// Exact encoding preserves floating-point bits, including NaNs and signed zero.
// Normalized encoding follows the comparator instead, so -0.0 matches 0.0 and every NaN matches every other.
template <typename Hash>
void encode_value(Hash& hash, const Value& value, bool normalized) {
    const auto integer = [&hash](std::uint64_t number) {
        for (int i = 0; i < 8; i++) {
            hash.byte(static_cast<std::uint8_t>(number & 0xff));
            number >>= 8;
        }
    };
    hash.byte(static_cast<std::uint8_t>(value.type()));
    hash.byte(value.is_null() ? 0 : 1);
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
            hash.byte(std::get<bool>(value.storage()) ? 1 : 0);
            break;
        case DataType::String: {
            const auto& text = std::get<ValueString>(value.storage());
            integer(text.size());
            for (unsigned char character : text) {
                hash.byte(character);
            }
            break;
        }
    }
}

// FNV-1a over the fixed encoding.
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

    void value(const Value& value, bool normalized) {
        encode_value(*this, value, normalized);
    }

    [[nodiscard]] std::uint64_t hash() const noexcept {
        return hash_;
    }

private:
    std::uint64_t hash_ = 14695981039346656037ULL;
};

// Hashes a run of columns exactly as a row of those columns alone, so a joined row's halves match their input rows.
std::uint64_t fingerprint_columns(const Row& row, std::size_t begin, std::size_t count) {
    Fnv fnv;
    fnv.integer(count);
    for (std::size_t i = begin; i < begin + count; i++) {
        fnv.value(row.value(i), false);
    }
    return fnv.hash();
}

std::uint64_t fingerprint(const Row& row) {
    return fingerprint_columns(row, 0, row.column_count());
}

// Hashes the chosen columns exactly as a row holding only those columns, in that order.
std::uint64_t fingerprint_selected(const Row& row, const std::vector<std::size_t>& columns) {
    Fnv fnv;
    fnv.integer(columns.size());
    for (const auto column : columns) {
        fnv.value(row.value(column), false);
    }
    return fnv.hash();
}

bool columns_all_null(const Row& row, std::size_t begin, std::size_t count) {
    for (std::size_t i = begin; i < begin + count; i++) {
        if (!row.value(i).is_null()) {
            return false;
        }
    }
    return true;
}

bool key_has_null(const Row& row, const SortKey& key, std::size_t offset) {
    for (const auto& column : key) {
        if (row.value(column.index + offset).is_null()) {
            return true;
        }
    }
    return false;
}

bool forms_pairs(MergeJoinMode mode) noexcept {
    return mode == MergeJoinMode::Inner || mode == MergeJoinMode::LeftOuter ||
           mode == MergeJoinMode::RightOuter || mode == MergeJoinMode::FullOuter;
}

bool is_set_operation(MergeJoinMode mode) noexcept {
    return mode == MergeJoinMode::Intersect || mode == MergeJoinMode::Union || mode == MergeJoinMode::Except;
}

// splitmix64 finalizer, which spreads every input bit for filter positions and weighted sums.
std::uint64_t mix(std::uint64_t value) noexcept {
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    value ^= value >> 31;
    return value;
}

// Weighted sums are also kept modulo the prime 2^61 - 1.
// Modulo 2^64 an error of 2^63 in two groups cancels whenever their key hashes have the same parity, which a prime modulus rules out.
// Every such sum is still a linear check, so errors correlated across enough groups, or chosen as multiples of the moduli, can cancel all of them.
constexpr std::uint64_t field_prime = (std::uint64_t{1} << 61) - 1;

std::uint64_t field_reduce(std::uint64_t value) noexcept {
    value = (value & field_prime) + (value >> 61);
    return value >= field_prime ? value - field_prime : value;
}

std::uint64_t field_from(std::int64_t value) noexcept {
    const std::uint64_t magnitude =
        field_reduce(value < 0 ? 0 - static_cast<std::uint64_t>(value) : static_cast<std::uint64_t>(value));
    return value < 0 && magnitude != 0 ? field_prime - magnitude : magnitude;
}

// Multiplies two field elements through their 122-bit product, assembled from 32-bit partial products, using 2^64 = 8 modulo the prime.
std::uint64_t field_multiply(std::uint64_t a, std::uint64_t b) noexcept {
    constexpr std::uint64_t half = 0xffffffffULL;
    const std::uint64_t low_low = (a & half) * (b & half);
    const std::uint64_t low_high = (a & half) * (b >> 32);
    const std::uint64_t high_low = (a >> 32) * (b & half);
    const std::uint64_t middle = (low_low >> 32) + (low_high & half) + (high_low & half);
    const std::uint64_t low = (middle << 32) | (low_low & half);
    const std::uint64_t high = (a >> 32) * (b >> 32) + (low_high >> 32) + (high_low >> 32) + (middle >> 32);
    return field_reduce(field_reduce(low) + 8 * high);
}

// A polynomial hash modulo the field prime over the same encoding, unrelated to FNV, so two keys share an unordered join's summary only when both hashes collide.
class FieldHash {
public:
    void byte(std::uint8_t value) noexcept {
        hash_ = field_reduce(field_multiply(hash_, base) + value + 1);
    }

    [[nodiscard]] std::uint64_t hash() const noexcept {
        return hash_;
    }

private:
    static constexpr std::uint64_t base = 0x2545f4914f6cdd1dULL % field_prime;
    std::uint64_t hash_ = 0;
};

// An exact signed 128-bit total, so sums of counts and integers compare without wrapping.
struct ExactTotal {
    std::uint64_t low = 0;
    std::uint64_t high = 0;

    void add(std::int64_t value) noexcept {
        const auto part = static_cast<std::uint64_t>(value);
        low += part;
        high += (low < part ? 1 : 0) + (value < 0 ? ~std::uint64_t{0} : 0);
    }

    bool operator==(const ExactTotal&) const = default;
};

// Exact equality, so doubles must match bit for bit and strings byte for byte.
bool same_value(const Value& left, const Value& right) {
    if (left.is_null() || right.is_null()) {
        return left.is_null() && right.is_null() && left.type() == right.type();
    }
    if (const auto* real = std::get_if<double>(&left.storage())) {
        const auto* other = std::get_if<double>(&right.storage());
        return other && std::bit_cast<std::uint64_t>(*real) == std::bit_cast<std::uint64_t>(*other);
    }
    return left.type() == right.type() && compare_values(left, right) == 0;
}

// A NaN sum's payload depends on operand order, which an optimizing compiler may swap, so for arithmetic results any NaN matches any NaN.
// Everything else, including signed zeros and finite values, still has to match exactly.
bool same_arithmetic_result(const Value& left, const Value& right) {
    if (!left.is_null() && !right.is_null()) {
        const auto* real = std::get_if<double>(&left.storage());
        const auto* other = std::get_if<double>(&right.storage());
        if (real && other && std::isnan(*real) && std::isnan(*other)) {
            return true;
        }
    }
    return same_value(left, right);
}

// Comparison-normalized hash of key columns, so keys that tie hash alike on either side of a join.
std::uint64_t normalized_key_hash(const Row& row, const SortKey& key, std::size_t offset) {
    Fnv fnv;
    for (const auto& column : key) {
        fnv.value(row.value(column.index + offset), true);
    }
    return mix(fnv.hash());
}

// A second normalized key hash, which an unordered join's summaries carry beside the first.
std::uint64_t key_check_hash(const Row& row, const SortKey& key) {
    FieldHash hash;
    for (const auto& column : key) {
        encode_value(hash, row.value(column.index), true);
    }
    return hash.hash();
}

// Each summary of an unordered join input row: both key hashes, the row's side, and its fingerprint.
const Schema& summary_schema() {
    static const Schema schema{{{"key_hash", DataType::Int64}, {"key_check", DataType::Int64},
                                {"side", DataType::Int64}, {"row_fingerprint", DataType::Int64}}};
    return schema;
}

std::int64_t as_column(std::uint64_t value) noexcept {
    return std::bit_cast<std::int64_t>(value);
}

std::uint64_t column_bits(const Row& row, std::size_t column) {
    return std::bit_cast<std::uint64_t>(std::get<std::int64_t>(row.value(column).storage()));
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
          weighted(sums(check), 0, BudgetAllocator<std::uint64_t>{budget}),
          field_weighted(sums(check), 0, BudgetAllocator<std::uint64_t>{budget}),
          square_weighted(sums(check), 0, BudgetAllocator<std::uint64_t>{budget}),
          totals(sums(check), ExactTotal{}, BudgetAllocator<ExactTotal>{budget}) {}

    // Adds one contribution to sum number index, weighted by the key hash and by its square.
    // The squared weight defeats the three-group forgery whose errors are differences of the key hashes, not every correlated error.
    void add(std::size_t index, std::uint64_t key, std::int64_t amount) {
        weighted[index] += key * static_cast<std::uint64_t>(amount);
        const std::uint64_t reduced_key = field_reduce(key);
        const std::uint64_t term = field_multiply(reduced_key, field_from(amount));
        field_weighted[index] = field_reduce(field_weighted[index] + term);
        square_weighted[index] = field_reduce(square_weighted[index] + field_multiply(reduced_key, term));
        totals[index].add(amount);
    }

    [[nodiscard]] bool same_sums(const Facts& other) const {
        return weighted == other.weighted && field_weighted == other.field_weighted &&
               square_weighted == other.square_weighted && totals == other.totals;
    }

    // Distinct reconciles one sum, its row counts, and Grouping one per aggregate.
    static std::size_t sums(const WitnessCheck& check) noexcept {
        return check.kind == WitnessCheck::Kind::Distinct ? 1 : check.aggregates.size();
    }

    std::uint64_t rows = 0;
    // Bit-vector filters of key hashes, and of full rows (Distinct) or group MIN and MAX values (Grouping).
    WitnessWords keys;
    WitnessWords members;
    // Per aggregate (or for Distinct its row counts), the sums of key hash times contribution modulo 2^64 and modulo the prime, and the exact sum of the contributions.
    WitnessWords weighted;
    WitnessWords field_weighted;
    WitnessWords square_weighted;
    std::vector<ExactTotal, BudgetAllocator<ExactTotal>> totals;
};

// For a streamed Distinct or Grouping, the input group being read and the one finished but not yet emitted.
// Aggregates are recomputed in input order exactly as GroupReducer combines them, so even double sums must match bit for bit, except that any NaN matches any NaN.
struct WitnessState::StreamedGroups {
    struct Accumulator {
        std::uint64_t values = 0;
        std::int64_t integer = 0;
        bool overflow = false;
        double real = 0.0;
        std::optional<Value> extreme;
    };

    struct Group {
        Row first;
        std::uint64_t rows = 0;
        std::vector<Accumulator, BudgetAllocator<Accumulator>> aggregates;
    };

    explicit StreamedGroups(std::shared_ptr<const WitnessCheck> streamed_check) : check(std::move(streamed_check)) {}

    void add(const Row& row, const Schema& schema, const RowComparator& order, MemoryBudget& memory) {
        if (current) {
            const int position = order.compare(current->first, row);
            if (position > 0) {
                throw std::runtime_error("Witness streamed input is not sorted on its key");
            }
            if (position < 0) {
                finish();
            }
        }
        if (!current) {
            input = schema;
            current.emplace(Group{row.clone(memory), 0,
                                  {check->aggregates.size(), Accumulator{}, BudgetAllocator<Accumulator>{memory}}});
        }
        current->rows++;
        for (std::size_t i = 0; i < check->aggregates.size(); i++) {
            accumulate(check->aggregates[i], current->aggregates[i], row, current->rows == 1, memory);
        }
    }

    // A streamed operator emits a group before reading past the next one, so at most one finished group can wait.
    void finish() {
        if (finished) {
            throw std::runtime_error("Witness streamed operator held a finished group while its input moved on");
        }
        finished = std::move(current);
        current.reset();
    }

    void check_output(const Row& row) const {
        if (!finished) {
            throw std::runtime_error("Witness streamed operator emitted a group before its input group ended");
        }
        const Group& group = *finished;
        const bool distinct = check->kind == WitnessCheck::Kind::Distinct;
        for (std::size_t i = 0; i < check->input_key.size(); i++) {
            const auto column = check->input_key[i].index;
            if (!same_value(row.value(distinct ? column : i), group.first.value(column))) {
                throw std::runtime_error("Witness group key does not match its input group");
            }
        }
        if (distinct) {
            const std::size_t columns = row.column_count() - 1;
            for (std::size_t c = 0; c < columns; c++) {
                if (!same_value(row.value(c), group.first.value(c))) {
                    throw std::runtime_error("Witness distinct row is not its group's first row");
                }
            }
            if (std::get<std::int64_t>(row.value(columns).storage()) != static_cast<std::int64_t>(group.rows)) {
                throw std::runtime_error("Witness distinct row count does not match its group");
            }
            return;
        }
        for (std::size_t i = 0; i < check->aggregates.size(); i++) {
            const auto& aggregate = check->aggregates[i];
            const bool arithmetic = aggregate.function == AggregateFunction::Sum ||
                                    aggregate.function == AggregateFunction::Average;
            const Value& actual = row.value(check->input_key.size() + i);
            const Value wanted = expected(aggregate, group, group.aggregates[i]);
            if (arithmetic ? !same_arithmetic_result(actual, wanted) : !same_value(actual, wanted)) {
                throw std::runtime_error(
                    aggregate.function == AggregateFunction::Min || aggregate.function == AggregateFunction::Max ?
                        "Witness MIN or MAX is not its group's extreme" :
                    aggregate.function == AggregateFunction::Sum || aggregate.function == AggregateFunction::Average ?
                        "Witness SUM or AVG does not match its group's values" :
                        "Witness COUNT does not match its group");
            }
        }
    }

    void emitted() noexcept {
        finished.reset();
    }

    [[nodiscard]] bool settled() const noexcept {
        return !current && !finished;
    }

    std::shared_ptr<const WitnessCheck> check;
    Schema input{{}};
    std::optional<Group> current;
    std::optional<Group> finished;

private:
    static void accumulate(const Aggregate& aggregate, Accumulator& state, const Row& row, bool first_row,
                           MemoryBudget& memory) {
        if (aggregate.function == AggregateFunction::CountRows) {
            return;
        }
        const Value& value = row.value(aggregate.column);
        if (aggregate.function == AggregateFunction::Average) {
            // GroupReducer starts AVG from the first row and adds 0.0 for each NULL, so the witness does the same.
            const double term = value.is_null() ? 0.0 : value.type() == DataType::Int64 ?
                static_cast<double>(std::get<std::int64_t>(value.storage())) : std::get<double>(value.storage());
            state.real = first_row ? term : state.real + term;
            state.values += value.is_null() ? 0 : 1;
            return;
        }
        if (value.is_null()) {
            return;
        }
        state.values++;
        switch (aggregate.function) {
            case AggregateFunction::Sum:
                if (value.type() == DataType::Int64) {
                    const auto term = std::get<std::int64_t>(value.storage());
                    const bool overflows = (term > 0 && state.integer > std::numeric_limits<std::int64_t>::max() - term) ||
                                           (term < 0 && state.integer < std::numeric_limits<std::int64_t>::min() - term);
                    state.overflow = state.overflow || (state.values > 1 && overflows);
                    state.integer = state.values == 1 ? term : overflows ? state.integer : state.integer + term;
                } else {
                    const double term = std::get<double>(value.storage());
                    state.real = state.values == 1 ? term : state.real + term;
                }
                break;
            case AggregateFunction::Min:
            case AggregateFunction::Max:
                if (!state.extreme || (aggregate.function == AggregateFunction::Min ? compare_values(value, *state.extreme) < 0
                                                                                    : compare_values(value, *state.extreme) > 0)) {
                    state.extreme = value.clone(memory);
                }
                break;
            default:
                break;
        }
    }

    [[nodiscard]] Value expected(const Aggregate& aggregate, const Group& group, const Accumulator& state) const {
        switch (aggregate.function) {
            case AggregateFunction::CountRows:
                return Value{static_cast<std::int64_t>(group.rows)};
            case AggregateFunction::Count:
                return Value{static_cast<std::int64_t>(state.values)};
            case AggregateFunction::Average:
                return state.values == 0 ? Value::null(DataType::Double)
                                         : Value{state.real / static_cast<double>(state.values)};
            case AggregateFunction::Sum: {
                const auto type = input.column(aggregate.column).type;
                if (state.values == 0) {
                    return Value::null(type);
                }
                if (state.overflow) {
                    throw std::runtime_error("Witness SUM overflowed its group, so no result can be correct");
                }
                return type == DataType::Int64 ? Value{state.integer} : Value{state.real};
            }
            case AggregateFunction::Min:
            case AggregateFunction::Max:
                return state.extreme ? *state.extreme : Value::null(input.column(aggregate.column).type);
        }
        throw std::logic_error("Unsupported aggregate");
    }
};

// Per-key group facts from both sorted join inputs, paired like a merge to predict every result the join can produce.
struct WitnessState::JoinFacts {
    struct Group {
        Row first;
        bool null_key = false;
        std::uint64_t key_hash = 0;
        Summary rows{};
        // Sum of the rows' pair factors.
        // The product of two matched groups' sums predicts all their pairings.
        std::uint64_t factor_sum = 0;
        std::uint64_t all_null_rows = 0;
    };

    // Joined-pair count and sums.
    // product_sum ties each left row to its partners, so re-pairing inside a group is caught.
    struct Pairs {
        std::uint64_t count = 0;
        std::uint64_t key_sum = 0;
        std::uint64_t left_sum = 0;
        std::uint64_t right_sum = 0;
        std::uint64_t product_sum = 0;
        bool operator==(const Pairs&) const = default;
    };

    // A side-specific odd remix of a row fingerprint, so pair products stay invertible and the two halves cannot trade places.
    static std::uint64_t pair_factor(int side, std::uint64_t row_fingerprint) noexcept {
        return mix(row_fingerprint + (side == 0 ? 0x9e3779b97f4a7c15ULL : 0xc2b2ae3d27d4eb4fULL)) | 1;
    }

    static Summary without(Summary summary, std::uint64_t rows, std::uint64_t row_fingerprint) noexcept {
        summary.count -= rows;
        summary.sum -= rows * row_fingerprint;
        summary.sum_of_squares -= rows * row_fingerprint * row_fingerprint;
        return summary;
    }

    // An unordered check spools through a context that shares the execution budget, so its run files and sort stay out of the operator's statistics.
    // It also holds back memory for the sort at the end, whatever the operators above hold then: 8 KiB or a quarter of a smaller budget, growing with each spooled row up to a sixteenth of the budget.
    JoinFacts(std::shared_ptr<const WitnessCheck> join_check, ExecutionContext& context) : check(std::move(join_check)) {
        if (!check->unordered) {
            return;
        }
        ExecutionOptions options = context.options();
        options.device_latency_seconds = 0;
        options.device_bandwidth_bytes_per_second = 0;
        io = std::make_unique<ExecutionContext>(std::move(options), context.memory());
        const std::size_t limit = context.memory().limit_bytes();
        reserve_floor = std::min<std::size_t>(limit / 4, 8192);
        reserve_cap = std::max(limit / 16, reserve_floor);
        grow_reserve();
    }

    // Each spooled row adds what sorting its summary in memory would take, a row slot and four values with their allocation headers.
    void grow_reserve() {
        constexpr std::size_t summary_footprint = sizeof(Row) + 4 * sizeof(Value) + 2 * 64;
        const std::size_t target = std::min<std::uint64_t>(reserve_cap, reserve_floor + spooled * summary_footprint);
        if (target <= reserve.bytes()) {
            return;
        }
        const std::size_t held = reserve.bytes();
        reserve.reset();
        reserve = io->memory().reserve(std::min(target, held + io->memory().remaining_bytes()));
    }

    static void add(Summary& summary, std::uint64_t hash) noexcept {
        summary.count++;
        summary.sum += hash;
        summary.sum_of_squares += hash * hash;
    }

    static void add(Summary& summary, const Summary& other) noexcept {
        summary.count += other.count;
        summary.sum += other.sum;
        summary.sum_of_squares += other.sum_of_squares;
    }

    [[nodiscard]] const SortKey& key(int side) const noexcept {
        return side == 0 ? check->input_key : check->right_key;
    }

    // Adds one input row, completing that side's previous group when the key changes.
    void add_input(int side, const Row& row, const RowComparator& order, MemoryBudget& budget) {
        if (!open[side] || order.compare(open[side]->first, row) != 0) {
            if (open[side]) {
                completed[side].push_back(std::move(*open[side]));
                open[side].reset();
            }
            open[side] = Group{row.clone(budget), key_has_null(row, key(side), 0),
                               normalized_key_hash(row, key(side), 0)};
            resolve();
        }
        const auto row_fingerprint = fingerprint(row);
        auto& group = *open[side];
        add(group.rows, row_fingerprint);
        group.factor_sum += pair_factor(side, row_fingerprint);
        if (columns_all_null(row, 0, row.column_count())) {
            group.all_null_rows++;
            all_null_fingerprint[side] = row_fingerprint;
        }
    }

    // An unordered input row with a NULL key matches nothing, so it is settled at once, and any other row is spooled.
    void add_unordered(int side, const Row& row) {
        const auto row_fingerprint = fingerprint(row);
        if (key_has_null(row, key(side), 0)) {
            add(unmatched[side], row_fingerprint);
            if (columns_all_null(row, 0, row.column_count())) {
                unmatched_all_null[side]++;
                all_null_fingerprint[side] = row_fingerprint;
            }
            return;
        }
        auto& memory = io->memory();
        if (!spool) {
            const std::size_t page = std::max<std::size_t>(io->options().page_bytes, 64);
            spool.emplace(TempRunFile::create(io->options().temporary_directory));
            spool_writer = std::make_unique<RunWriter>(*spool, summary_schema(), *io,
                                                       std::clamp<std::size_t>(memory.limit_bytes() / 64, 64, page));
        }
        RowStorage values{BudgetAllocator<Value>{memory}};
        values.reserve(4);
        values.emplace_back(as_column(normalized_key_hash(row, key(side), 0)));
        values.emplace_back(as_column(key_check_hash(row, key(side))));
        values.emplace_back(std::int64_t{side});
        values.emplace_back(as_column(row_fingerprint));
        spool_writer->append(Row::from_storage(std::move(values)));
        spooled++;
        grow_reserve();
    }

    // Sorts the spooled summaries by both key hashes and settles each key's rows on the two sides as one matched or unmatched pair of groups.
    void settle_unordered() {
        if (!spool) {
            return;
        }
        (void)spool_writer->finish();
        spool_writer.reset();
        reserve.reset();
        const std::size_t page = std::max<std::size_t>(io->options().page_bytes, 64);
        const SortPlan sorted{std::make_unique<FileScanPlan>(summary_schema(), spool->path(),
                                                              std::clamp<std::size_t>(io->memory().limit_bytes() / 64, 64, page)),
                              SortKey{KeyColumn{0}, KeyColumn{1}}};
        auto rows = sorted.make_iterator(*io);
        rows->open();
        Group groups[2];
        std::optional<std::pair<std::uint64_t, std::uint64_t>> current;
        const auto settle = [&] {
            if (groups[0].rows.count > 0 && groups[1].rows.count > 0) {
                match(groups[0], groups[1]);
            } else {
                for (int side = 0; side < 2; side++) {
                    if (groups[side].rows.count > 0) {
                        leave_unmatched(side, groups[side]);
                    }
                }
            }
            groups[0] = Group{};
            groups[1] = Group{};
        };
        Row summary;
        while (rows->next(summary)) {
            const std::pair<std::uint64_t, std::uint64_t> hashes{column_bits(summary, 0), column_bits(summary, 1)};
            if (current && *current != hashes) {
                settle();
            }
            current = hashes;
            const auto side = std::get<std::int64_t>(summary.value(2).storage()) == 0 ? 0 : 1;
            const auto row_fingerprint = column_bits(summary, 3);
            auto& group = groups[side];
            group.key_hash = hashes.first;
            add(group.rows, row_fingerprint);
            group.factor_sum += pair_factor(side, row_fingerprint);
        }
        if (current) {
            settle();
        }
        rows->close();
        summary = Row{};
        spool.reset();
    }

    void end_input(int side) {
        if (check->unordered) {
            ended[side] = true;
            return;
        }
        if (open[side]) {
            completed[side].push_back(std::move(*open[side]));
            open[side].reset();
        }
        ended[side] = true;
        resolve();
    }

    // A completed group is unmatched once the other side has ended or passed its key, or at once for a NULL join key.
    [[nodiscard]] bool settled_unmatched(int side, const Group& group) const {
        const int other = 1 - side;
        if (ended[other] || (!is_set_operation(check->join_mode) && group.null_key)) {
            return true;
        }
        if (!open[other] || !cross) {
            return false;
        }
        return side == 0 ? cross->compare(group.first, open[other]->first) < 0
                         : cross->compare(open[other]->first, group.first) > 0;
    }

    void resolve() {
        if (!cross && schemas[0] && schemas[1]) {
            cross.emplace(*schemas[0], key(0), *schemas[1], key(1), stats);
        }
        const bool sql_equality = !is_set_operation(check->join_mode);
        while (true) {
            auto& left = completed[0];
            auto& right = completed[1];
            if (!left.empty() && !right.empty()) {
                if (!cross) {
                    throw std::logic_error("Join witness inputs did not both register their schemas");
                }
                int order = cross->compare(left.front().first, right.front().first);
                if (order == 0 && sql_equality && left.front().null_key) {
                    order = -1;
                }
                if (order < 0) {
                    resolve_unmatched(0);
                } else if (order > 0) {
                    resolve_unmatched(1);
                } else {
                    resolve_matched();
                }
            } else if (!left.empty() && settled_unmatched(0, left.front())) {
                resolve_unmatched(0);
            } else if (!right.empty() && settled_unmatched(1, right.front())) {
                resolve_unmatched(1);
            } else {
                break;
            }
        }
    }

    void resolve_matched() {
        const Group left = std::move(completed[0].front());
        const Group right = std::move(completed[1].front());
        completed[0].pop_front();
        completed[1].pop_front();
        match(left, right);
    }

    void resolve_unmatched(int side) {
        const Group group = std::move(completed[side].front());
        completed[side].pop_front();
        leave_unmatched(side, group);
    }

    // Two groups with one key predict every pairing of their rows.
    void match(const Group& left, const Group& right) {
        const auto left_rows = left.rows.count;
        const auto right_rows = right.rows.count;
        expected_pairs.count += left_rows * right_rows;
        expected_pairs.key_sum += left.key_hash * left_rows * right_rows;
        expected_pairs.left_sum += right_rows * left.rows.sum;
        expected_pairs.right_sum += left_rows * right.rows.sum;
        expected_pairs.product_sum += left.factor_sum * right.factor_sum;
        add(matched[0], left.rows);
        add(matched[1], right.rows);
        if (check->join_mode == MergeJoinMode::Intersect || check->join_mode == MergeJoinMode::Union) {
            add(distinct, left.key_hash);
        }
    }

    void leave_unmatched(int side, const Group& group) {
        add(unmatched[side], group.rows);
        unmatched_all_null[side] += group.all_null_rows;
        const auto mode = check->join_mode;
        if (mode == MergeJoinMode::Union || (mode == MergeJoinMode::Except && side == 0)) {
            add(distinct, group.key_hash);
        }
    }

    void add_output(const Row& row) {
        const auto mode = check->join_mode;
        if (is_set_operation(mode)) {
            add(output_rows, normalized_key_hash(row, key(0), 0));
            return;
        }
        if (!forms_pairs(mode)) {
            add(output_rows, fingerprint(row));
            return;
        }
        if (!schemas[0] || !schemas[1]) {
            throw std::runtime_error("Join witness needs input witnesses on both sides");
        }
        const std::size_t left_columns = schemas[0]->column_count();
        const std::size_t right_columns = schemas[1]->column_count();
        if (!pair_keys) {
            std::vector<Column> columns;
            for (const auto* schema : {&*schemas[0], &*schemas[1]}) {
                for (std::size_t i = 0; i < schema->column_count(); i++) {
                    columns.push_back(schema->column(i));
                }
            }
            SortKey shifted;
            for (const auto& column : key(1)) {
                shifted.emplace_back(column.index + left_columns, column.direction, column.null_order);
            }
            const Schema combined{std::move(columns)};
            pair_keys.emplace(combined, key(0), combined, std::move(shifted), stats);
        }
        const bool keeps_left = mode == MergeJoinMode::LeftOuter || mode == MergeJoinMode::FullOuter;
        const bool keeps_right = mode == MergeJoinMode::RightOuter || mode == MergeJoinMode::FullOuter;
        if (!key_has_null(row, key(0), 0) && !key_has_null(row, key(1), left_columns)) {
            if (pair_keys->compare(row, row) != 0) {
                throw std::runtime_error("Witness found joined rows whose keys differ");
            }
            output_pairs.count++;
            output_pairs.key_sum += normalized_key_hash(row, key(0), 0);
            const auto left_fingerprint = fingerprint_columns(row, 0, left_columns);
            const auto right_fingerprint = fingerprint_columns(row, left_columns, right_columns);
            output_pairs.left_sum += left_fingerprint;
            output_pairs.right_sum += right_fingerprint;
            output_pairs.product_sum += pair_factor(0, left_fingerprint) * pair_factor(1, right_fingerprint);
        } else if (keeps_left && keeps_right && columns_all_null(row, 0, left_columns + right_columns)) {
            // An entirely NULL full outer row may be a padded all-NULL row from either side, so it is reconciled only by count.
            output_all_null++;
        } else if (keeps_left && columns_all_null(row, left_columns, right_columns)) {
            add(output_unmatched[0], fingerprint_columns(row, 0, left_columns));
        } else if (keeps_right && columns_all_null(row, 0, left_columns)) {
            add(output_unmatched[1], fingerprint_columns(row, left_columns, right_columns));
        } else {
            throw std::runtime_error("Witness found a joined row with a NULL key");
        }
    }

    void verify() {
        if (check->unordered) {
            settle_unordered();
        }
        const auto mode = check->join_mode;
        if (is_set_operation(mode)) {
            if (!(output_rows == distinct)) {
                throw std::runtime_error("Witness set operation rows do not match the inputs");
            }
            return;
        }
        if (!forms_pairs(mode)) {
            const auto& expected = mode == MergeJoinMode::LeftSemi ? matched[0] :
                                   mode == MergeJoinMode::RightSemi ? matched[1] :
                                   mode == MergeJoinMode::LeftAnti ? unmatched[0] : unmatched[1];
            if (!(output_rows == expected)) {
                throw std::runtime_error("Witness semi or anti join rows do not match the inputs");
            }
            return;
        }
        if (!(output_pairs == expected_pairs)) {
            throw std::runtime_error("Witness joined pairs do not match the inputs");
        }
        const bool keeps_left = mode == MergeJoinMode::LeftOuter || mode == MergeJoinMode::FullOuter;
        const bool keeps_right = mode == MergeJoinMode::RightOuter || mode == MergeJoinMode::FullOuter;
        auto expected_left = unmatched[0];
        auto expected_right = unmatched[1];
        if (mode == MergeJoinMode::FullOuter) {
            expected_left = without(expected_left, unmatched_all_null[0], all_null_fingerprint[0]);
            expected_right = without(expected_right, unmatched_all_null[1], all_null_fingerprint[1]);
            if (output_all_null != unmatched_all_null[0] + unmatched_all_null[1]) {
                throw std::runtime_error("Witness unmatched rows do not match the inputs");
            }
        }
        if ((keeps_left && !(output_unmatched[0] == expected_left)) ||
            (keeps_right && !(output_unmatched[1] == expected_right))) {
            throw std::runtime_error("Witness unmatched rows do not match the inputs");
        }
    }

    std::shared_ptr<const WitnessCheck> check;
    // Registered by each input witness when it claims the session.
    std::optional<Schema> schemas[2];
    // Witness comparisons stay out of the operator's statistics.
    ExecutionStats stats;
    std::optional<KeyComparator> cross;
    std::optional<KeyComparator> pair_keys;
    std::optional<Group> open[2];
    std::deque<Group> completed[2];
    bool ended[2]{};
    Pairs expected_pairs;
    Pairs output_pairs;
    Summary matched[2]{};
    Summary unmatched[2]{};
    Summary distinct{};
    Summary output_unmatched[2]{};
    Summary output_rows{};
    // Entirely NULL rows of one side share a fingerprint, recorded here, and are counted separately for full outer joins.
    std::uint64_t all_null_fingerprint[2]{};
    std::uint64_t unmatched_all_null[2]{};
    std::uint64_t output_all_null = 0;
    // An unordered check's own context, its spool of input summaries, and the memory it holds back for sorting them.
    std::unique_ptr<ExecutionContext> io;
    std::optional<TempRunFile> spool;
    std::unique_ptr<RunWriter> spool_writer;
    MemoryReservation reserve;
    std::size_t reserve_floor = 0;
    std::size_t reserve_cap = 0;
    std::uint64_t spooled = 0;
};

namespace {

// The COUNT over the same column, which tells whether a SUM, MIN, MAX or AVG group had any non-NULL input.
std::optional<std::size_t> value_count(const WitnessCheck& check, std::size_t aggregate) {
    for (std::size_t i = 0; i < check.aggregates.size(); i++) {
        if (check.aggregates[i].function == AggregateFunction::Count &&
            check.aggregates[i].column == check.aggregates[aggregate].column) {
            return i;
        }
    }
    return std::nullopt;
}

bool may_be_null(AggregateFunction function) noexcept {
    return function == AggregateFunction::Sum || function == AggregateFunction::Min ||
           function == AggregateFunction::Max || function == AggregateFunction::Average;
}

}

WitnessState::WitnessState() = default;
WitnessState::~WitnessState() = default;

Grouping with_witness_counts(const Schema& input, Grouping grouping) {
    if (grouping.mode == Grouping::Mode::Distinct) {
        if (grouping.row_count.empty()) {
            grouping.row_count = "witness_rows";
        }
        return grouping;
    }
    const auto has = [&](AggregateFunction function, std::size_t column) {
        return std::any_of(grouping.aggregates.begin(), grouping.aggregates.end(), [&](const Aggregate& aggregate) {
            return aggregate.function == function &&
                   (function == AggregateFunction::CountRows || aggregate.column == column);
        });
    };
    if (!has(AggregateFunction::CountRows, 0)) {
        grouping.aggregates.push_back(Aggregate::count_rows("witness_rows"));
    }
    for (std::size_t i = 0; i < grouping.aggregates.size(); i++) {
        const auto aggregate = grouping.aggregates[i];
        if (may_be_null(aggregate.function) && aggregate.column < input.column_count() &&
            input.column(aggregate.column).nullable && !has(AggregateFunction::Count, aggregate.column)) {
            grouping.aggregates.push_back(
                Aggregate::count(aggregate.column, "witness_count_" + input.column(aggregate.column).name));
        }
    }
    return grouping;
}

WitnessCheck WitnessCheck::multiset() {
    WitnessCheck check{};
    check.kind = Kind::Multiset;
    return check;
}

WitnessCheck WitnessCheck::distinct(SortKey input_key) {
    WitnessCheck check{};
    check.kind = Kind::Distinct;
    check.input_key = std::move(input_key);
    return check;
}

WitnessCheck WitnessCheck::grouping(SortKey input_key, std::vector<Aggregate> aggregates) {
    WitnessCheck check{};
    check.kind = Kind::Grouping;
    check.input_key = std::move(input_key);
    check.aggregates = std::move(aggregates);
    return check;
}

WitnessCheck WitnessCheck::filter(RowPredicate predicate) {
    WitnessCheck check{};
    check.kind = Kind::Filter;
    check.predicate = std::move(predicate);
    return check;
}

WitnessCheck WitnessCheck::projection(std::vector<std::size_t> columns) {
    WitnessCheck check{};
    check.kind = Kind::Project;
    check.columns = std::move(columns);
    return check;
}

WitnessCheck WitnessCheck::join(MergeJoinMode mode, SortKey left_key, SortKey right_key) {
    WitnessCheck check{};
    check.kind = Kind::Join;
    check.join_mode = mode;
    check.input_key = std::move(left_key);
    check.right_key = std::move(right_key);
    return check;
}

WitnessCheck WitnessCheck::unordered_join(MergeJoinMode mode, SortKey left_key, SortKey right_key) {
    WitnessCheck check = join(mode, std::move(left_key), std::move(right_key));
    check.unordered = true;
    return check;
}

class WitnessIterator final : public Iterator {
public:
    WitnessIterator(std::unique_ptr<Iterator> child, std::shared_ptr<WitnessState> state,
                    WitnessRole role, Schema schema, std::optional<SortKey> order_key,
                    std::shared_ptr<const WitnessCheck> check, bool strict_order, ExecutionContext& context)
        : child_(std::move(child)), state_(std::move(state)), role_(role), schema_(std::move(schema)),
          context_(context), check_(std::move(check)), strict_order_(strict_order) {
        if (order_key) {
            comparator_.emplace(schema_, std::move(*order_key), witness_stats_);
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
        if (role_ == WitnessRole::Output && (state_->input_open_ || state_->right_input_open_)) {
            throw std::logic_error("Cannot open output while an independent input witness is open");
        }
        if (is_input() && state_->output_open_ && !state_->pulling_child_) {
            throw std::logic_error("Input witness is outside the output pipeline");
        }
        if (is_input() && state_->output_open_ && claimed()) {
            throw std::logic_error("Witness input already claimed for this execution");
        }
        const bool claimed_input = is_input() && state_->output_open_;
        if (role_ == WitnessRole::Output) {
            std::unique_ptr<WitnessState::Facts> input_facts;
            std::unique_ptr<WitnessState::Facts> output_facts;
            std::unique_ptr<WitnessState::JoinFacts> join_facts;
            const auto kind = check_ ? check_->kind : WitnessCheck::Kind::Multiset;
            if (kind == WitnessCheck::Kind::Distinct || kind == WitnessCheck::Kind::Grouping) {
                input_facts = std::make_unique<WitnessState::Facts>(*check_, context_.memory());
                output_facts = std::make_unique<WitnessState::Facts>(*check_, context_.memory());
            }
            if (kind == WitnessCheck::Kind::Join) {
                join_facts = std::make_unique<WitnessState::JoinFacts>(check_, context_);
            }
            state_->streamed_groups_ = check_ && check_->streamed ? std::make_unique<WitnessState::StreamedGroups>(check_)
                                                                  : nullptr;
            state_->verifying_ = check_ != nullptr;
            state_->check_ = check_;
            state_->input_facts_ = std::move(input_facts);
            state_->join_facts_ = std::move(join_facts);
            state_->input_summary_ = {};
            state_->input_complete_ = false;
            state_->right_input_complete_ = false;
            output_summary_ = {};
            output_facts_ = std::move(output_facts);
        }
        if (claimed_input) {
            claimed() = true;
            group_order_.reset();
            if (state_->join_facts_) {
                state_->join_facts_->schemas[side()] = schema_;
            }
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
            if (claimed_input) {
                claimed() = false;
            }
            if (role_ == WitnessRole::Output) {
                state_->input_claimed_ = false;
                state_->right_input_claimed_ = false;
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
        const bool record_input = is_input() && state_->output_open_ && state_->verifying_;
        if (!comparator_ && !record_input && !check_) {
            return next_child(output);
        }
        try {
            Row candidate;
            if (!next_child(candidate)) {
                previous_.reset();
                if (record_input) {
                    complete() = true;
                    if (state_->join_facts_) {
                        state_->join_facts_->end_input(side());
                    }
                    if (state_->streamed_groups_ && state_->streamed_groups_->current) {
                        state_->streamed_groups_->finish();
                    }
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
                previous_.reset();
                retained = candidate.clone(context_.memory());
            }
            if (record_input) {
                record_input_row(candidate);
            }
            if (check_) {
                record_output_row(candidate);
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
            state_->right_input_claimed_ = false;
            end_session();
        }
        previous_.reset();
        failed_ = false;
        child_->close();
    }

    std::size_t release_memory(std::size_t bytes) override {
        return is_open_ ? child_->release_memory(bytes) : 0;
    }

private:
    static void add_row(WitnessState::Summary& summary, const Row& row) {
        add_hash(summary, fingerprint(row));
    }

    static void add_hash(WitnessState::Summary& summary, std::uint64_t hash) {
        if (summary.count == std::numeric_limits<std::uint64_t>::max()) {
            throw std::overflow_error("Witness row count overflow");
        }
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
            // An output row carries its row count last, and each input row counts once.
            const std::size_t columns = output ? row.column_count() - 1 : row.column_count();
            set_bits(facts->members, mix(fingerprint_columns(row, 0, columns)));
            const std::int64_t count = output ? std::get<std::int64_t>(row.value(columns).storage()) : 1;
            if (count < 1) {
                throw std::runtime_error("Witness distinct row count is not positive");
            }
            facts->add(0, key, count);
            return;
        }
        // A group's COUNT(*) bounds its other counts, and the witness plan guarantees the check has one.
        std::int64_t group_rows = 0;
        if (output) {
            const auto rows = std::find_if(check.aggregates.begin(), check.aggregates.end(),
                                           [](const Aggregate& aggregate) {
                return aggregate.function == AggregateFunction::CountRows;
            });
            const auto column = check.input_key.size() + static_cast<std::size_t>(rows - check.aggregates.begin());
            group_rows = std::get<std::int64_t>(row.value(column).storage());
        }
        for (std::size_t i = 0; i < check.aggregates.size(); i++) {
            const auto& aggregate = check.aggregates[i];
            const bool counts_rows = aggregate.function == AggregateFunction::CountRows;
            if (!output && counts_rows) {
                facts->add(i, key, 1);
                continue;
            }
            const Value& value = row.value(output ? check.input_key.size() + i : aggregate.column);
            if (output && may_be_null(aggregate.function)) {
                // The paired COUNT is itself reconciled with the input, so this proves which results must be NULL.
                if (const auto count = value_count(check, i)) {
                    const auto& counted = row.value(check.input_key.size() + *count);
                    if (value.is_null() != (std::get<std::int64_t>(counted.storage()) == 0)) {
                        throw std::runtime_error("Witness aggregate is NULL when its group has values, or not NULL when it has none");
                    }
                }
            }
            std::int64_t contribution = 0;
            switch (aggregate.function) {
                case AggregateFunction::CountRows:
                case AggregateFunction::Count:
                    if (!output) {
                        contribution = value.is_null() ? 0 : 1;
                        break;
                    }
                    contribution = std::get<std::int64_t>(value.storage());
                    if (counts_rows ? contribution < 1 : (contribution < 0 || contribution > group_rows)) {
                        throw std::runtime_error("Witness COUNT is outside the range its group allows");
                    }
                    break;
                case AggregateFunction::Sum:
                    // Floating-point sums depend on addition order, so only Int64 sums are reconciled.
                    if (value.type() != DataType::Int64) {
                        continue;
                    }
                    if (!value.is_null()) {
                        contribution = std::get<std::int64_t>(value.storage());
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
            facts->add(i, key, contribution);
        }
    }

    void record_input_row(const Row& row) {
        const auto& check = *state_->check_;
        if (check.kind == WitnessCheck::Kind::Join && check.unordered) {
            state_->join_facts_->add_unordered(side(), row);
            return;
        }
        if (check.kind == WitnessCheck::Kind::Join) {
            if (!group_order_) {
                group_order_.emplace(schema_, state_->join_facts_->key(side()), witness_stats_);
            }
            state_->join_facts_->add_input(side(), row, *group_order_, context_.memory());
            return;
        }
        if (role_ == WitnessRole::RightInput) {
            throw std::logic_error("A right input witness requires a join check");
        }
        if (check.kind == WitnessCheck::Kind::Filter) {
            if (check.predicate(row)) {
                add_row(state_->input_summary_, row);
            }
            return;
        }
        if (check.kind == WitnessCheck::Kind::Project) {
            add_hash(state_->input_summary_, fingerprint_selected(row, check.columns));
            return;
        }
        record(check, state_->input_summary_, state_->input_facts_.get(), row, false);
        if (state_->streamed_groups_) {
            if (!group_order_) {
                group_order_.emplace(schema_, check.input_key, witness_stats_);
            }
            state_->streamed_groups_->add(row, schema_, *group_order_, context_.memory());
        }
    }

    void record_output_row(const Row& row) {
        if (check_->kind == WitnessCheck::Kind::Join) {
            state_->join_facts_->add_output(row);
            return;
        }
        if (check_->kind == WitnessCheck::Kind::Filter) {
            if (!check_->predicate(row)) {
                throw std::runtime_error("Witness output row fails the filter predicate");
            }
            add_row(output_summary_, row);
            return;
        }
        if (check_->kind == WitnessCheck::Kind::Project) {
            add_row(output_summary_, row);
            return;
        }
        if (state_->streamed_groups_) {
            state_->streamed_groups_->check_output(row);
        }
        record(*check_, output_summary_, output_facts_.get(), row, true);
        if (state_->streamed_groups_) {
            state_->streamed_groups_->emitted();
        }
    }

    void verify_result() const {
        if (!state_->input_claimed_ || !state_->input_complete_ ||
            (check_->kind == WitnessCheck::Kind::Join &&
             (!state_->right_input_claimed_ || !state_->right_input_complete_))) {
            throw std::runtime_error("Witness input did not reach normal EOF, so the result cannot be verified");
        }
        if (check_->kind == WitnessCheck::Kind::Multiset || check_->kind == WitnessCheck::Kind::Filter ||
            check_->kind == WitnessCheck::Kind::Project) {
            if (!(state_->input_summary_ == output_summary_)) {
                throw std::runtime_error(check_->kind == WitnessCheck::Kind::Filter ?
                                             "Witness filter output differs from the qualifying input rows" :
                                         check_->kind == WitnessCheck::Kind::Project ?
                                             "Witness projection output differs from the input rows' chosen columns" :
                                             "Witness input/output multiset verification failed");
            }
            return;
        }
        if (check_->kind == WitnessCheck::Kind::Join) {
            state_->join_facts_->verify();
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
        if (state_->streamed_groups_ && !state_->streamed_groups_->settled()) {
            throw std::runtime_error("Witness streamed input group has no result");
        }
        if (!input.same_sums(output)) {
            throw std::runtime_error(check_->kind == WitnessCheck::Kind::Distinct ?
                                         "Witness distinct row counts do not match the input, so a key was lost or added" :
                                         "Witness aggregate values do not match the input");
        }
    }

    void end_session() noexcept {
        state_->verifying_ = false;
        state_->check_.reset();
        state_->input_facts_.reset();
        state_->streamed_groups_.reset();
        state_->join_facts_.reset();
        output_facts_.reset();
    }

    bool next_child(Row& output) {
        ChildCallGuard guard{role_ == WitnessRole::Output ? &state_->pulling_child_ : nullptr};
        return child_->next(output);
    }

    bool& role_open() noexcept {
        return role_ == WitnessRole::Input ? state_->input_open_ :
               role_ == WitnessRole::RightInput ? state_->right_input_open_ : state_->output_open_;
    }

    [[nodiscard]] bool is_input() const noexcept {
        return role_ != WitnessRole::Output;
    }

    [[nodiscard]] int side() const noexcept {
        return role_ == WitnessRole::RightInput ? 1 : 0;
    }

    bool& claimed() noexcept {
        return role_ == WitnessRole::RightInput ? state_->right_input_claimed_ : state_->input_claimed_;
    }

    bool& complete() noexcept {
        return role_ == WitnessRole::RightInput ? state_->right_input_complete_ : state_->input_complete_;
    }

    std::unique_ptr<Iterator> child_;
    std::shared_ptr<WitnessState> state_;
    WitnessRole role_;
    Schema schema_;
    ExecutionContext& context_;
    ExecutionStats witness_stats_{};
    std::optional<RowComparator> comparator_;
    // A join input's comparator for detecting where its key groups end.
    std::optional<RowComparator> group_order_;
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
    if (role_ != WitnessRole::Input && role_ != WitnessRole::RightInput && role_ != WitnessRole::Output) {
        throw std::invalid_argument("Invalid witness role");
    }
    if ((order_key_ || verify_multiset) && role_ != WitnessRole::Output) {
        throw std::invalid_argument("Verification can only be enabled on an output witness");
    }
    if (verify_multiset) {
        check_ = std::make_shared<const WitnessCheck>(WitnessCheck::multiset());
    }
}

namespace {

// The order an output witness enforces for each check, which only set operations, Distinct and Grouping make strict.
std::optional<SortKey> result_order(const WitnessCheck& check) {
    switch (check.kind) {
        case WitnessCheck::Kind::Multiset:
        case WitnessCheck::Kind::Filter:
        case WitnessCheck::Kind::Project:
            return std::nullopt;
        case WitnessCheck::Kind::Distinct:
            return check.input_key;
        case WitnessCheck::Kind::Grouping: {
            SortKey order;
            for (std::size_t i = 0; i < check.input_key.size(); i++) {
                order.emplace_back(i, check.input_key[i].direction, check.input_key[i].null_order);
            }
            return order;
        }
        case WitnessCheck::Kind::Join:
            if (check.unordered) {
                return std::nullopt;
            }
            switch (check.join_mode) {
                case MergeJoinMode::RightSemi:
                case MergeJoinMode::RightAnti:
                    return check.right_key;
                // Padded rows of these joins carry their key on either side, so no single key orders them.
                case MergeJoinMode::RightOuter:
                case MergeJoinMode::FullOuter:
                    return std::nullopt;
                default:
                    return check.input_key;
            }
    }
    return std::nullopt;
}

}

WitnessPlan::WitnessPlan(std::unique_ptr<Plan> child, std::shared_ptr<WitnessState> state, WitnessCheck check)
    : child_(std::move(child)), state_(std::move(state)), role_(WitnessRole::Output) {
    if (!child_ || !state_) {
        throw std::invalid_argument("Witness requires a child and shared state");
    }
    const auto& output = child_->schema();
    if (check.kind == WitnessCheck::Kind::Distinct || check.kind == WitnessCheck::Kind::Grouping) {
        if (check.filter_bits < 64 || !std::has_single_bit(check.filter_bits)) {
            throw std::invalid_argument("Witness filter size must be a power of two of at least 64 bits");
        }
    }
    const std::size_t expected = check.input_key.size() + check.aggregates.size();
    if (check.kind == WitnessCheck::Kind::Grouping) {
        if (output.column_count() != expected) {
            throw std::invalid_argument("Grouping witness output must hold the key and one column per aggregate");
        }
        if (std::none_of(check.aggregates.begin(), check.aggregates.end(), [](const Aggregate& aggregate) {
                return aggregate.function == AggregateFunction::CountRows;
            })) {
            throw std::invalid_argument("Grouping witness needs COUNT(*) to prove no group was lost (see with_witness_counts)");
        }
        for (std::size_t i = 0; i < check.aggregates.size(); i++) {
            if (may_be_null(check.aggregates[i].function) && output.column(check.input_key.size() + i).nullable &&
                !value_count(check, i)) {
                throw std::invalid_argument("Grouping witness needs COUNT(column) beside each nullable SUM, MIN, MAX or AVG "
                                            "(see with_witness_counts)");
            }
        }
    }
    if (check.kind == WitnessCheck::Kind::Distinct) {
        const bool counted = output.column_count() > 0 &&
                             output.column(output.column_count() - 1).type == DataType::Int64 &&
                             !output.column(output.column_count() - 1).nullable;
        const bool keys_fit = std::all_of(check.input_key.begin(), check.input_key.end(), [&](const KeyColumn& column) {
            return column.index + 1 < output.column_count();
        });
        if (!counted || !keys_fit) {
            throw std::invalid_argument("Distinct witness output must end with the operator's row count column "
                                        "(see with_witness_counts)");
        }
    }
    if (check.streamed && check.kind != WitnessCheck::Kind::Distinct && check.kind != WitnessCheck::Kind::Grouping) {
        throw std::invalid_argument("Only Distinct and Grouping witnesses can be streamed");
    }
    if (check.kind == WitnessCheck::Kind::Filter && !check.predicate) {
        throw std::invalid_argument("Filter witness requires a predicate");
    }
    if (check.kind == WitnessCheck::Kind::Project &&
        (check.columns.empty() || output.column_count() != check.columns.size())) {
        throw std::invalid_argument("Projection witness output must hold one column per chosen input column");
    }
    if (check.kind == WitnessCheck::Kind::Join && check.input_key.size() != check.right_key.size()) {
        throw std::invalid_argument("Join witness keys must have the same number of columns");
    }
    if (check.unordered && (check.kind != WitnessCheck::Kind::Join || is_set_operation(check.join_mode))) {
        throw std::invalid_argument("Only joins can be witnessed unordered, since set operations need sorted inputs");
    }
    order_key_ = result_order(check);
    if (order_key_) {
        for (const auto& column : *order_key_) {
            if (column.index >= output.column_count()) {
                throw std::invalid_argument("Witness key column index out of range");
            }
        }
    }
    strict_order_ = check.kind == WitnessCheck::Kind::Distinct || check.kind == WitnessCheck::Kind::Grouping ||
                    (check.kind == WitnessCheck::Kind::Join && is_set_operation(check.join_mode));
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
