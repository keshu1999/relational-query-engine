#ifndef RQE_EXAMPLES_QUERY_PLANS_HPP
#define RQE_EXAMPLES_QUERY_PLANS_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/plan.hpp"
#include "rqe/sort/sort_key.hpp"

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

// Key distributions of the generated sort relation.
enum class KeyDistribution {
    Random,
    Ascending,
    Descending,
    Duplicates,
    Constant,
    Nulls
};

// sort_input(key INT64 nullable, seq INT64, payload STRING), where seq is each row's input position.
[[nodiscard]] Schema sort_relation_schema();

// Rows carry 20 to 60 payload bytes.
// Duplicates draws keys from ten values, and Nulls makes every fourth key NULL.
[[nodiscard]] std::unique_ptr<Plan> generated_sort_relation(std::uint64_t rows, KeyDistribution distribution);

// The sort key on key ascending with NULLs last, and for a compound key then seq descending.
[[nodiscard]] SortKey sort_relation_key(bool compound);

// A witnessed plain sort of the generated relation.
[[nodiscard]] std::unique_ptr<Plan> make_sort(std::unique_ptr<Plan> relation, bool compound,
                                              const QueryOptions& options);

// students(id INT64, name STRING, year STRING nullable), the left relation of queries 1 to 4.
[[nodiscard]] Schema students_schema();

// enrollment(id INT64 nullable, no INT64, grade STRING nullable), joined to students on id and to courses on no.
[[nodiscard]] Schema enrollment_schema();

// courses(no INT64, title STRING), the third relation of query 4.
[[nodiscard]] Schema courses_schema();

// Six students, including two sharing id 2 for a many-to-many join, a NULL year, and one without enrollments.
[[nodiscard]] std::vector<Row> students_fixture();

// Nine enrollments, including a NULL student id, an unknown student, an unknown course, and a NULL grade.
[[nodiscard]] std::vector<Row> enrollment_fixture();

// Four courses, one of which nobody takes.
[[nodiscard]] std::vector<Row> courses_fixture();

// Generated relations of any size with the same edge cases as the fixtures.
[[nodiscard]] std::unique_ptr<Plan> generated_students(std::uint64_t rows);
[[nodiscard]] std::unique_ptr<Plan> generated_enrollment(std::uint64_t rows, std::uint64_t students,
                                                         std::uint64_t courses);
[[nodiscard]] std::unique_ptr<Plan> generated_courses(std::uint64_t rows);

// Query 1: students joined with enrollment on id (sort both, inner MergeJoin), in ascending id.
[[nodiscard]] std::unique_ptr<Plan> make_query_1(std::unique_ptr<Plan> students, std::unique_ptr<Plan> enrollment,
                                                 const QueryOptions& options);

// Query 2, query 1 restricted to s.year = 'junior' and e.grade = 'D', filtering each input before it is sorted.
[[nodiscard]] std::unique_ptr<Plan> make_query_2(std::unique_ptr<Plan> students, std::unique_ptr<Plan> enrollment,
                                                 const QueryOptions& options);

// Query 3, students s left join enrollment e on s.id = e.id, padding students without enrollments with NULLs.
[[nodiscard]] std::unique_ptr<Plan> make_query_3(std::unique_ptr<Plan> students, std::unique_ptr<Plan> enrollment,
                                                 const QueryOptions& options);

// Query 4: students, enrollment and courses joined on id and then no, re-sorting the first join's output on e.no.
[[nodiscard]] std::unique_ptr<Plan> make_query_4(std::unique_ptr<Plan> students, std::unique_ptr<Plan> enrollment,
                                                 std::unique_ptr<Plan> courses, const QueryOptions& options);

// T(A INT64 nullable, B STRING nullable), the relation queries 5 and 6 read.
[[nodiscard]] Schema grouping_relation_schema();

// Thirteen unsorted rows covering duplicates, NULL A values, a group whose A values are all NULL, and a NULL B group.
[[nodiscard]] std::vector<Row> grouping_relation_fixture();

// A generated relation of any size.
// Every 19th B and every 5th A is NULL, and group "b0" has only NULL A values.
[[nodiscard]] std::unique_ptr<Plan> generated_grouping_relation(std::uint64_t rows, std::uint64_t groups);

// Query 5: count(A) group by B as (B, count_a), with NULL B last.
// A group whose A values are all NULL still reports zero.
// InStream sorts on B and groups in InStream, while InSort groups inside Sort.
[[nodiscard]] std::unique_ptr<Plan> make_query_5(std::unique_ptr<Plan> relation, const QueryOptions& options);

// Query 6: count(distinct A) group by B as (B, count_distinct_a), with NULL B last.
// A group whose A values are all NULL reports zero.
// InSort is the two-operator plan: a Sort distinct on (B, A), then an InStream count.
// InStream uses a Sort, an InStream distinct and an InStream count.
[[nodiscard]] std::unique_ptr<Plan> make_query_6(std::unique_ptr<Plan> relation, const QueryOptions& options);

}

#endif
