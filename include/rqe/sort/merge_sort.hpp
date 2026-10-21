#ifndef RQE_SORT_MERGE_SORT_HPP
#define RQE_SORT_MERGE_SORT_HPP

#include "rqe/data/row.hpp"
#include "rqe/sort/row_comparator.hpp"

#include <vector>

namespace rqe {

// Preserves input order among rows whose sort keys compare equal.
void stable_merge_sort(std::vector<Row>& rows, const RowComparator& comparator);

}

#endif
