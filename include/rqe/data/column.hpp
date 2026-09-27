#ifndef RQE_DATA_COLUMN_HPP
#define RQE_DATA_COLUMN_HPP

#include "rqe/data/data_type.hpp"

#include <string>
#include <utility>

namespace rqe {

struct Column {
    Column(std::string _name, DataType _type, bool _nullable = false) {
        name = std::move(_name);
        type = _type;
        nullable = _nullable;
    }

    std::string name;
    DataType type;
    bool nullable = false;
};

}

#endif
