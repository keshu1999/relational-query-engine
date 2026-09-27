#ifndef RQE_DATA_COLUMN_HPP
#define RQE_DATA_COLUMN_HPP

#include "rqe/data/data_type.hpp"

#include <string>

namespace rqe {

struct Column {
    std::string name;
    DataType type;
    bool nullable = false;
};

}

#endif
