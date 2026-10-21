#ifndef RQE_SORT_SORT_KEY_HPP
#define RQE_SORT_SORT_KEY_HPP

#include <cstddef>
#include <vector>

namespace rqe {

enum class SortDirection {
    Ascending,
    Descending
};

enum class NullOrder {
    First,
    Last
};

struct KeyColumn {
    explicit KeyColumn(
        std::size_t index,
        SortDirection direction = SortDirection::Ascending,
        NullOrder null_order = NullOrder::Last
    ) : index(index), direction(direction), null_order(null_order) {}

    std::size_t index;
    SortDirection direction;
    NullOrder null_order;
};

using SortKey = std::vector<KeyColumn>;

}

#endif
