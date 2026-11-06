#include "query_plans.hpp"
#include "generated_relation.hpp"

#include "rqe/execution/budget_allocator.hpp"

#include <optional>
#include <string>
#include <utility>

namespace rqe::queries {

namespace {

Row student(std::int64_t id, const char* name, const char* year) {
    return Row{{Value{id}, Value{name}, year ? Value{year} : Value::null(DataType::String)}};
}

Row enrollment(std::optional<std::int64_t> id, std::int64_t no, const char* grade) {
    return Row{{id ? Value{*id} : Value::null(DataType::Int64), Value{no},
                grade ? Value{grade} : Value::null(DataType::String)}};
}

Value text(const std::string& value, MemoryBudget& budget) {
    return Value{value, budget};
}

}

Schema students_schema() {
    return Schema{{{"id", DataType::Int64}, {"name", DataType::String}, {"year", DataType::String, true}}};
}

Schema enrollment_schema() {
    return Schema{{{"id", DataType::Int64, true}, {"no", DataType::Int64}, {"grade", DataType::String, true}}};
}

Schema courses_schema() {
    return Schema{{{"no", DataType::Int64}, {"title", DataType::String}}};
}

std::vector<Row> students_fixture() {
    return {student(3, "Cy", "junior"), student(1, "Ann", "junior"), student(2, "Bob", "senior"),
            student(5, "Ed", "junior"), student(4, "Di", nullptr), student(2, "Bea", "junior")};
}

std::vector<Row> enrollment_fixture() {
    return {enrollment(2, 764, "D"), enrollment(1, 764, "A"), enrollment(std::nullopt, 764, "D"),
            enrollment(3, 540, "D"), enrollment(1, 540, "D"), enrollment(7, 540, "C"),
            enrollment(3, 764, nullptr), enrollment(2, 640, "B"), enrollment(4, 999, "D")};
}

std::vector<Row> courses_fixture() {
    return {Row{{Value{764}, Value{"Advanced DBMS"}}}, Row{{Value{540}, Value{"Algorithms"}}},
            Row{{Value{800}, Value{"Unused"}}}, Row{{Value{640}, Value{"Networks"}}}};
}

// Every 50th student repeats the previous id, and every 13th has a NULL year.
std::unique_ptr<Plan> generated_students(std::uint64_t rows) {
    return std::make_unique<GeneratedRelationPlan>(students_schema(), rows, [](std::uint64_t i, MemoryBudget& budget) {
        static const char* const years[] = {"freshman", "sophomore", "junior", "senior"};
        RowStorage values{BudgetAllocator<Value>{budget}};
        values.reserve(3);
        values.emplace_back(static_cast<std::int64_t>(i % 50 == 49 ? i - 1 : i));
        values.push_back(text("student-" + std::to_string(i), budget));
        values.push_back(i % 13 == 0 ? Value::null(DataType::String) : text(years[(i * 7) % 4], budget));
        return Row::from_storage(std::move(values));
    });
}

// Ids range a tenth beyond the students, skip multiples of 37 so those students stay unmatched, and every 17th is NULL.
// Course numbers reach a tenth beyond the courses, and every 11th grade is NULL.
std::unique_ptr<Plan> generated_enrollment(std::uint64_t rows, std::uint64_t students, std::uint64_t courses) {
    const std::uint64_t ids = students + students / 10 + 1;
    const std::uint64_t numbers = courses + courses / 10 + 1;
    return std::make_unique<GeneratedRelationPlan>(enrollment_schema(), rows,
                                                   [ids, numbers](std::uint64_t i, MemoryBudget& budget) {
        static const char* const grades[] = {"A", "B", "C", "D"};
        RowStorage values{BudgetAllocator<Value>{budget}};
        values.reserve(3);
        if (i % 17 == 0) {
            values.push_back(Value::null(DataType::Int64));
        } else {
            const std::uint64_t id = (i * 7919) % ids;
            values.emplace_back(static_cast<std::int64_t>(id % 37 == 0 ? id + 1 : id));
        }
        values.emplace_back(static_cast<std::int64_t>(100 + (i * 31) % numbers));
        values.push_back(i % 11 == 0 ? Value::null(DataType::String) : text(grades[(i * 3) % 4], budget));
        return Row::from_storage(std::move(values));
    });
}

std::unique_ptr<Plan> generated_courses(std::uint64_t rows) {
    return std::make_unique<GeneratedRelationPlan>(courses_schema(), rows, [](std::uint64_t i, MemoryBudget& budget) {
        RowStorage values{BudgetAllocator<Value>{budget}};
        values.reserve(2);
        values.emplace_back(static_cast<std::int64_t>(100 + i));
        values.push_back(text("course-" + std::to_string(100 + i), budget));
        return Row::from_storage(std::move(values));
    });
}

}
