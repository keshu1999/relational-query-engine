#ifndef RQE_EXAMPLES_QUERY_PLANS_HPP
#define RQE_EXAMPLES_QUERY_PLANS_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/plan.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace rqe::queries {

// Which operator removes duplicates and groups rows.
enum class Placement {
    InSort,
    InStream
};

struct QueryOptions {
    Placement placement = Placement::InStream;
    // Wraps every operator in input and output witnesses that verify its result at normal exhaustion.
    bool witnessed = true;
    std::size_t witness_filter_bits = std::size_t{1} << 15;
};

// T(A INT64 nullable, B STRING nullable), the relation queries 5 and 6 read.
[[nodiscard]] Schema grouping_relation_schema();

// Thirteen unsorted rows covering duplicates, NULL A values, a group whose A values are all NULL, and a NULL B group.
[[nodiscard]] std::vector<Row> grouping_relation_fixture();

// A deterministic relation of any size, generated row by row without holding the relation in memory.
// Every 19th B and every 5th A is NULL, and the group B = "b0" holds only NULL A values.
[[nodiscard]] std::unique_ptr<Plan> generated_grouping_relation(std::uint64_t rows, std::uint64_t groups);

// Query 5, count(A) group by B, output (B, count_a) in ascending B with NULL B last.
// NULL A values are not counted, but their rows still form groups, so an all-NULL group reports zero.
// InStream sorts on B and then groups in InStream; InSort groups inside Sort.
[[nodiscard]] std::unique_ptr<Plan> make_query_5(std::unique_ptr<Plan> relation, const QueryOptions& options);

// Query 6, count(distinct A) group by B, output (B, count_distinct_a) in ascending B with NULL B last.
// InSort is the two-operator plan: Sort with in-sort distinct on (B, A), then InStream grouped count(A).
// InStream sorts on (B, A), removes duplicates in one InStream and counts in another.
// Distinct keeps one NULL-A row per group, which COUNT(A) ignores, so an all-NULL group still reports zero.
[[nodiscard]] std::unique_ptr<Plan> make_query_6(std::unique_ptr<Plan> relation, const QueryOptions& options);

}

#endif
