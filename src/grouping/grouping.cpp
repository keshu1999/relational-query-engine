#include "rqe/grouping/grouping.hpp"

#include <utility>

namespace rqe {

Aggregate Aggregate::count_rows(std::string name) {
    return {AggregateFunction::CountRows, 0, std::move(name)};
}

Aggregate Aggregate::count(std::size_t column, std::string name) {
    return {AggregateFunction::Count, column, std::move(name)};
}

Aggregate Aggregate::sum(std::size_t column, std::string name) {
    return {AggregateFunction::Sum, column, std::move(name)};
}

Aggregate Aggregate::min(std::size_t column, std::string name) {
    return {AggregateFunction::Min, column, std::move(name)};
}

Aggregate Aggregate::max(std::size_t column, std::string name) {
    return {AggregateFunction::Max, column, std::move(name)};
}

Aggregate Aggregate::average(std::size_t column, std::string name) {
    return {AggregateFunction::Average, column, std::move(name)};
}

Grouping Grouping::distinct(std::string row_count) {
    return {Mode::Distinct, {}, std::move(row_count)};
}

Grouping Grouping::aggregate(std::vector<Aggregate> aggregates) {
    return {Mode::Aggregate, std::move(aggregates), {}};
}

}
