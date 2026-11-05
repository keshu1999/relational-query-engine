#ifndef RQE_TESTS_PLANS_GROUPING_ORACLE_HPP
#define RQE_TESTS_PLANS_GROUPING_ORACLE_HPP

#include "rqe/data/row.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/plan.hpp"
#include "common/test_helpers.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace rqe::test {

// Oracle map key ordered like ascending B with NULL last.
using GroupKey = std::pair<bool, std::string>;

struct RelationRow {
    std::optional<std::int64_t> a;
    GroupKey b;
};

// Reads the relation through its own iterator only, independently of Sort and InStream.
inline std::vector<RelationRow> read_relation(const Plan& relation) {
    ExecutionContext context{ExecutionOptions{1024 * 1024, ".", 42, false}};
    auto iterator = relation.make_iterator(context);
    std::vector<RelationRow> rows;
    iterator->open();
    Row row;
    while (iterator->next(row)) {
        RelationRow copy;
        if (!row.value(0).is_null()) {
            copy.a = std::get<std::int64_t>(row.value(0).storage());
        }
        if (row.value(1).is_null()) {
            copy.b = {true, ""};
        } else {
            const auto& text = std::get<ValueString>(row.value(1).storage());
            copy.b = {false, std::string{text.data(), text.size()}};
        }
        rows.push_back(std::move(copy));
    }
    iterator->close();
    return rows;
}

inline std::vector<Row> expected_rows(const std::map<GroupKey, std::int64_t>& counts) {
    std::vector<Row> rows;
    for (const auto& [key, count] : counts) {
        rows.push_back(Row{{key.first ? Value::null(DataType::String) : Value{key.second}, Value{count}}});
    }
    return rows;
}

// Streams the plan against the expected rows, so the check holds no more than one result row.
inline void require_result(const Plan& plan, ExecutionContext& context, const std::vector<Row>& expected) {
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row output;
    for (const auto& row : expected) {
        require(iterator->next(output), "query result ended early");
        check_row(output, row);
    }
    require(!iterator->next(output) && !iterator->next(output), "query result has extra rows");
    iterator->close();
}

}

#endif
