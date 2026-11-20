#ifndef RQE_TESTS_COMMON_EXECUTION_HELPERS_HPP
#define RQE_TESTS_COMMON_EXECUTION_HELPERS_HPP

#include "rqe/data/row.hpp"
#include "rqe/execution/execution_context.hpp"
#include "rqe/execution/plan.hpp"
#include "common/test_helpers.hpp"

#include <bit>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace rqe::test {

inline std::vector<Row> execute(const Plan& plan, ExecutionContext& context)
{
    auto iterator = plan.make_iterator(context);
    if (!iterator) {
        throw std::logic_error("Plan returned a null iterator");
    }

    std::vector<Row> rows;
    try {
        iterator->open();
        Row output;
        while (iterator->next(output)) {
            rows.push_back(std::move(output));
        }
    } catch (...) {
        // Also clean up an open() that failed after partially acquiring resources.
        // A cleanup failure must not replace the original execution exception.
        try {
            iterator->close();
        } catch (...) {}
        throw;
    }

    iterator->close();
    return rows;
}

// After a failure, an iterator must refuse further rows until it is closed.
inline void require_closed_after_failure(Iterator& iterator, const char* message)
{
    Row row;
    try {
        (void)iterator.next(row);
        throw std::runtime_error("a further next() succeeded after a failure");
    } catch (const std::logic_error& error) {
        require(std::string{error.what()}.find("must be closed") != std::string::npos, message);
    }
}

// Streams a plan and renders each row exactly, doubles by their bits, so two results compare value for value without holding rows in the budget.
inline std::vector<std::string> rendered(const Plan& plan, ExecutionContext& context)
{
    std::vector<std::string> rows;
    auto iterator = plan.make_iterator(context);
    iterator->open();
    Row row;
    while (iterator->next(row)) {
        std::string text;
        for (std::size_t i = 0; i < row.column_count(); i++) {
            const auto& value = row.value(i);
            if (value.is_null()) {
                text += "NULL";
            } else if (const auto* real = std::get_if<double>(&value.storage())) {
                text += std::to_string(std::bit_cast<std::uint64_t>(*real));
            } else if (const auto* integer = std::get_if<std::int64_t>(&value.storage())) {
                text += std::to_string(*integer);
            } else if (const auto* flag = std::get_if<bool>(&value.storage())) {
                text += *flag ? "true" : "false";
            } else {
                const auto& string = std::get<ValueString>(value.storage());
                text += '"' + std::string{string.data(), string.size()} + '"';
            }
            text += '|';
        }
        rows.push_back(std::move(text));
    }
    iterator->close();
    return rows;
}

}

#endif
