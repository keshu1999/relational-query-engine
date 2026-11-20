#ifndef RQE_TESTS_COMMON_JOIN_TUPLES_HPP
#define RQE_TESTS_COMMON_JOIN_TUPLES_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/data/value.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>

namespace rqe::test {

// A join test row: a nullable integer key and a text payload.
struct Tuple {
    std::optional<std::int64_t> key;
    std::string text;
};

inline Schema tuple_schema(const char* text_name) {
    return Schema{{{"k", DataType::Int64, true}, {text_name, DataType::String}}};
}

inline Row to_row(const Tuple& tuple) {
    return Row{{tuple.key ? Value{*tuple.key} : Value::null(DataType::Int64), Value{tuple.text}}};
}

// A canonical rendering, so results compare as multisets regardless of emission order.
inline std::string describe(const Row& row) {
    std::string text;
    for (std::size_t i = 0; i < row.column_count(); i++) {
        const auto& value = row.value(i);
        if (value.is_null()) {
            text += "NULL|";
        } else if (const auto* integer = std::get_if<std::int64_t>(&value.storage())) {
            text += std::to_string(*integer) + "|";
        } else if (const auto* real = std::get_if<double>(&value.storage())) {
            text += (std::isnan(*real) ? std::string{"nan"} : std::to_string(*real)) + "|";
        } else {
            const auto& string = std::get<ValueString>(value.storage());
            text += std::string{string.data(), string.size()} + "|";
        }
    }
    return text;
}

// The rendering of a tuple as a row, or of the NULLs that pad a missing side.
inline std::string describe(const std::optional<Tuple>& tuple) {
    if (!tuple) {
        return "NULL|NULL|";
    }
    return (tuple->key ? std::to_string(*tuple->key) : std::string{"NULL"}) + "|" + tuple->text + "|";
}

}

#endif
