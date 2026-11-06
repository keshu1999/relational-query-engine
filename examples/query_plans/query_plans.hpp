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

// Deterministic generated relations of any size with the same edge cases: duplicate ids, students without enrollments, unknown students and courses, and NULL ids, years and grades.
[[nodiscard]] std::unique_ptr<Plan> generated_students(std::uint64_t rows);
[[nodiscard]] std::unique_ptr<Plan> generated_enrollment(std::uint64_t rows, std::uint64_t students,
                                                         std::uint64_t courses);
[[nodiscard]] std::unique_ptr<Plan> generated_courses(std::uint64_t rows);

// Query 1, from students s, enrollment e where s.id = e.id: sort both on id, then an inner MergeJoin.
// Output is the student columns then the enrollment columns, in ascending id.
[[nodiscard]] std::unique_ptr<Plan> make_query_1(std::unique_ptr<Plan> students, std::unique_ptr<Plan> enrollment,
                                                 const QueryOptions& options);

// Query 2, query 1 restricted to s.year = 'junior' and e.grade = 'D', filtering each input before it is sorted.
[[nodiscard]] std::unique_ptr<Plan> make_query_2(std::unique_ptr<Plan> students, std::unique_ptr<Plan> enrollment,
                                                 const QueryOptions& options);

// Query 3, students s left join enrollment e on s.id = e.id, padding students without enrollments with NULLs.
[[nodiscard]] std::unique_ptr<Plan> make_query_3(std::unique_ptr<Plan> students, std::unique_ptr<Plan> enrollment,
                                                 const QueryOptions& options);

// Query 4, from students s, enrollment e, courses c where c.no = e.no and s.id = e.id, as two merge joins.
// The students-enrollment result is re-sorted on e.no before it joins courses sorted on no.
[[nodiscard]] std::unique_ptr<Plan> make_query_4(std::unique_ptr<Plan> students, std::unique_ptr<Plan> enrollment,
                                                 std::unique_ptr<Plan> courses, const QueryOptions& options);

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
