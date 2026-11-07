#ifndef RQE_GROUPING_GROUPING_HPP
#define RQE_GROUPING_GROUPING_HPP

#include <cstddef>
#include <string>
#include <vector>

namespace rqe {

enum class AggregateFunction {
    CountRows,
    Count,
    Sum,
    Min,
    Max,
    Average
};

// One aggregate over an input column, which CountRows ignores.
// Count, Sum, Min, Max and Average skip NULL inputs, and a group with no non-NULL input yields NULL except for Count, which yields zero.
struct Aggregate {
    AggregateFunction function;
    std::size_t column;
    std::string name;

    [[nodiscard]] static Aggregate count_rows(std::string name);
    [[nodiscard]] static Aggregate count(std::size_t column, std::string name);
    [[nodiscard]] static Aggregate sum(std::size_t column, std::string name);
    [[nodiscard]] static Aggregate min(std::size_t column, std::string name);
    [[nodiscard]] static Aggregate max(std::size_t column, std::string name);
    [[nodiscard]] static Aggregate average(std::size_t column, std::string name);
};

// How Sort or InStream collapses rows whose keys tie, where NULL key values tie with each other.
// Distinct keeps the first such row unchanged, so it is SQL DISTINCT when the key covers every column.
// Aggregate emits one row per group: the key columns in key order, then one column per aggregate.
struct Grouping {
    enum class Mode {
        Distinct,
        Aggregate
    };

    Mode mode;
    std::vector<Aggregate> aggregates;
    // When named, Distinct appends an Int64 column of this name counting the input rows each output row stands for.
    // A witness uses the counts to prove that no key was lost.
    std::string row_count;

    [[nodiscard]] static Grouping distinct(std::string row_count = {});
    [[nodiscard]] static Grouping aggregate(std::vector<Aggregate> aggregates);
};

}

#endif
