#include "rqe/sort/loser_tree.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/execution_stats.hpp"
#include "rqe/execution/memory_budget.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <random>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
using namespace rqe;
using rqe::test::require;
using rqe::test::require_throws;

class VectorSource final : public MergeSource {
public:
    explicit VectorSource(std::vector<Row> rows) : rows_(std::move(rows)) {}

    bool next(Row& output) override {
        if (index_ == rows_.size()) {
            return false;
        }
        output = std::move(rows_[index_]);
        index_++;
        return true;
    }

private:
    std::vector<Row> rows_;
    std::size_t index_ = 0;
};

// A sorted source that knows each row's offset against its previous row, computed by its own comparator so the tree's counts stay its own.
class CodedVectorSource final : public MergeSource {
public:
    CodedVectorSource(std::vector<Row> rows, const RowComparator& oracle) : rows_(std::move(rows)), oracle_(oracle) {}

    bool next(Row& output) override {
        std::size_t offset = 0;
        return next_coded(output, offset);
    }

    bool next_coded(Row& output, std::size_t& offset) override {
        if (index_ == rows_.size()) {
            return false;
        }
        offset = 0;
        if (index_ > 0) {
            (void)oracle_.compare_from(rows_[index_ - 1], rows_[index_], 0, offset);
        }
        output = rows_[index_];
        index_++;
        return true;
    }

private:
    std::vector<Row> rows_;
    const RowComparator& oracle_;
    std::size_t index_ = 0;
};

Schema make_schema() {
    return Schema{{{"key", DataType::Int64}, {"id", DataType::Int64}}};
}

Row row(std::int64_t key, std::int64_t id) {
    return Row{{Value{key}, Value{id}}};
}

std::unique_ptr<MergeSource> source(std::vector<Row> rows) {
    return std::make_unique<VectorSource>(std::move(rows));
}

std::vector<std::int64_t> drain_ids(LoserTree& tree) {
    std::vector<std::int64_t> ids;
    Row output;
    std::int64_t previous_key = std::numeric_limits<std::int64_t>::min();
    while (tree.next(output)) {
        const auto key = std::get<std::int64_t>(output.value(0).storage());
        require(previous_key <= key, "merged output is out of order");
        previous_key = key;
        ids.push_back(std::get<std::int64_t>(output.value(1).storage()));
    }
    require(!tree.next(output), "EOF was not repeatable");
    return ids;
}

void test_empty_single_and_validation() {
    ExecutionStats stats;
    RowComparator comparator{make_schema(), SortKey{KeyColumn{0}}, stats};
    MemoryBudget budget{65536};

    Row output{{Value{7}, Value{8}}};
    {
        LoserTree none{{}, comparator, budget};
        const auto sentinel = output;
        require(!none.next(output) && !none.next(output), "empty tree produced a row");
        rqe::test::check_row(output, sentinel);
    }
    {
        LoserTree empty_source{[&] {
            std::vector<std::unique_ptr<MergeSource>> sources;
            sources.push_back(source({}));
            return sources;
        }(), comparator, budget};
        require(!empty_source.next(output), "tree over one empty source produced a row");
    }
    {
        LoserTree single{[&] {
            std::vector<std::unique_ptr<MergeSource>> sources;
            sources.push_back(source({row(1, 0), row(2, 1), row(2, 2)}));
            return sources;
        }(), comparator, budget};
        require(drain_ids(single) == std::vector<std::int64_t>({0, 1, 2}),
                "single source was not passed through in order");
    }

    require_throws<std::invalid_argument>([&] {
        std::vector<std::unique_ptr<MergeSource>> sources;
        sources.push_back(nullptr);
        LoserTree tree{std::move(sources), comparator, budget};
    }, "null source accepted");
    require(budget.used_bytes() == 0, "destroyed trees retained bookkeeping memory");
}

void test_stable_multiway_merge() {
    ExecutionStats stats;
    RowComparator comparator{make_schema(), SortKey{KeyColumn{0}}, stats};
    MemoryBudget budget{65536};

    // Sources model consecutive input segments: ids increase with the segment, so global stability demands ties ordered by source index then position.
    std::vector<std::unique_ptr<MergeSource>> sources;
    sources.push_back(source({row(1, 0), row(3, 1), row(5, 2)}));
    sources.push_back(source({row(1, 3), row(3, 4)}));
    sources.push_back(source({row(2, 5), row(3, 6), row(9, 7)}));

    LoserTree tree{std::move(sources), comparator, budget};
    require(drain_ids(tree) == std::vector<std::int64_t>({0, 3, 5, 1, 4, 6, 2, 7}),
            "tied keys lost their input order");
}

void test_unequal_lengths_and_exhaustion() {
    ExecutionStats stats;
    RowComparator comparator{make_schema(), SortKey{KeyColumn{0}}, stats};
    MemoryBudget budget{65536};

    std::vector<std::unique_ptr<MergeSource>> sources;
    sources.push_back(source({row(10, 0)}));
    sources.push_back(source({}));
    sources.push_back(source({row(1, 1), row(2, 2), row(3, 3), row(20, 4)}));
    sources.push_back(source({row(2, 5)}));

    LoserTree tree{std::move(sources), comparator, budget};
    require(drain_ids(tree) == std::vector<std::int64_t>({1, 2, 5, 3, 0, 4}),
            "unequal sources merged incorrectly");
}

void test_comparison_bound() {
    ExecutionStats stats;
    RowComparator comparator{make_schema(), SortKey{KeyColumn{0}}, stats};
    MemoryBudget budget{65536};

    // Four sources with 64 distinct interleaved keys each.
    constexpr std::int64_t per_source = 64;
    std::vector<std::unique_ptr<MergeSource>> sources;
    for (std::int64_t segment = 0; segment < 4; segment++) {
        std::vector<Row> rows;
        for (std::int64_t i = 0; i < per_source; i++) {
            rows.push_back(row(i * 4 + segment, segment * per_source + i));
        }
        sources.push_back(source(std::move(rows)));
    }

    LoserTree tree{std::move(sources), comparator, budget};
    const auto ids = drain_ids(tree);
    require(ids.size() == 4 * per_source, "merge lost rows");

    // Build plays K-1 matches, and each output replays one root path of ceil(log2 K) matches.
    const std::uint64_t bound = 3 + 4 * per_source * 2;
    require(stats.row_comparisons <= bound, "merge exceeded the comparison bound");
    require(stats.row_comparisons > 0, "merge reported no comparisons");
}

// Every variant merges to the same rows and tie order as a tree without coding, with as many matches and no more column reads.
// Coded sources stream each row's first key difference from the row before it, plain sources leave the tree to find offsets itself, and a mix of both works.
void test_offset_value_codes_settle_matches() {
    const Schema schema{{{"a", DataType::Int64}, {"b", DataType::Int64}, {"id", DataType::Int64}}};
    const SortKey key{KeyColumn{0}, KeyColumn{1, SortDirection::Descending}};
    std::mt19937_64 generator{3};
    std::uint64_t coded_columns = 0;
    std::uint64_t uncoded_columns = 0;
    for (int trial = 0; trial < 60; trial++) {
        const std::size_t sources = 1 + generator() % 9;
        ExecutionStats oracle_stats{};
        const RowComparator oracle{schema, key, oracle_stats};
        std::vector<std::vector<Row>> runs(sources);
        std::int64_t id = 0;
        for (auto& run : runs) {
            const std::size_t length = generator() % 40;
            for (std::size_t i = 0; i < length; i++) {
                run.push_back(Row{{Value{static_cast<std::int64_t>(generator() % 3)},
                                   Value{static_cast<std::int64_t>(generator() % 4)}, Value{id++}}});
            }
            std::stable_sort(run.begin(), run.end(), oracle);
        }
        struct Merged {
            std::vector<std::int64_t> ids;
            std::vector<std::size_t> offsets;
            ExecutionStats stats{};
        };
        // Sources below coded_until stream offsets, and the rest are plain.
        const auto merge = [&](std::size_t coded_until, bool coding) {
            Merged merged;
            const RowComparator comparator{schema, key, merged.stats};
            std::vector<std::unique_ptr<MergeSource>> inputs;
            for (std::size_t s = 0; s < sources; s++) {
                if (s < coded_until) {
                    inputs.push_back(std::make_unique<CodedVectorSource>(runs[s], oracle));
                } else {
                    inputs.push_back(std::make_unique<VectorSource>(runs[s]));
                }
            }
            MemoryBudget memory{1 << 20};
            LoserTree tree{std::move(inputs), comparator, memory, coding};
            Row row;
            std::size_t offset = 0;
            std::optional<Row> previous;
            while (tree.next(row, offset)) {
                if (coding && offset != RowComparator::unknown_offset) {
                    std::size_t expected = 0;
                    if (previous) {
                        (void)oracle.compare_from(*previous, row, 0, expected);
                    }
                    require(offset == expected, "a coded merge streamed the wrong offset");
                }
                merged.ids.push_back(std::get<std::int64_t>(row.value(2).storage()));
                merged.offsets.push_back(offset);
                previous = row;
            }
            return merged;
        };
        const auto uncoded = merge(sources, false);
        const auto coded = merge(sources, true);
        const auto plain = merge(0, true);
        const auto mixed = merge(generator() % (sources + 1), true);
        require(uncoded.stats.offset_decided_comparisons == 0 &&
                std::all_of(uncoded.offsets.begin(), uncoded.offsets.end(),
                            [](std::size_t offset) { return offset == RowComparator::unknown_offset; }),
                "a tree without coding used offsets");
        require(std::none_of(coded.offsets.begin(), coded.offsets.end(),
                             [](std::size_t offset) { return offset == RowComparator::unknown_offset; }),
                "a merge of coded sources lost an offset");
        for (const Merged* variant : {&coded, &plain, &mixed}) {
            require(variant->ids == uncoded.ids, "a coded merge changed the order or tie order");
            require(variant->stats.row_comparisons == uncoded.stats.row_comparisons, "coding changed the number of matches");
            require(variant->stats.key_column_comparisons <= uncoded.stats.key_column_comparisons,
                    "coding read more key columns");
        }
        coded_columns += coded.stats.key_column_comparisons;
        uncoded_columns += uncoded.stats.key_column_comparisons;
    }
    require(coded_columns < uncoded_columns, "offset-value codes saved no column reads in the merges");
}

void test_budget_charging_and_failure() {
    ExecutionStats stats;
    RowComparator comparator{make_schema(), SortKey{KeyColumn{0}}, stats};

    MemoryBudget budget{65536};
    {
        std::vector<std::unique_ptr<MergeSource>> sources;
        sources.push_back(source({row(1, 0)}));
        sources.push_back(source({row(2, 1)}));
        LoserTree tree{std::move(sources), comparator, budget};
        require(budget.used_bytes() > 0, "tree bookkeeping was not charged");
    }
    require(budget.used_bytes() == 0, "tree bookkeeping was not released");

    MemoryBudget tiny{1};
    std::vector<std::unique_ptr<MergeSource>> sources;
    sources.push_back(source({row(1, 0)}));
    require_throws<std::bad_alloc>([&] {
        LoserTree tree{std::move(sources), comparator, tiny};
    }, "tree ignored an exhausted budget");
    require(tiny.used_bytes() == 0, "failed construction leaked bookkeeping");
}
}

int main() {
    return rqe::test::run_tests({
        {"empty, single and validation", test_empty_single_and_validation},
        {"stable multiway merge", test_stable_multiway_merge},
        {"unequal lengths and exhaustion", test_unequal_lengths_and_exhaustion},
        {"comparison bound", test_comparison_bound},
        {"budget charging and failure", test_budget_charging_and_failure},
        {"offset-value codes settle matches", test_offset_value_codes_settle_matches},
    });
}
