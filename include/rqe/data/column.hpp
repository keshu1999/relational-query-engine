#ifndef RQE_DATA_COLUMN_HPP
#define RQE_DATA_COLUMN_HPP

#include "rqe/data/data_type.hpp"

#include <string>
#include <utility>

namespace rqe {

struct Column {
    Column(std::string name, DataType type, bool nullable = false)
        : name(std::move(name)), type(type), nullable(nullable) {
    }

    std::string name;
    DataType type;
    bool nullable = false;
};

}

#endif
