#ifndef RQE_DATA_VALUE_HPP
#define RQE_DATA_VALUE_HPP

#include "rqe/data/data_type.hpp"

#include <concepts>
#include <cstdint>
#include <string>
#include <utility>
#include <variant>

namespace rqe {

using ValueStorage = std::variant<
    std::monostate,
    std::int64_t,
    double,
    bool,
    std::string
>;

class Value {
    public:
        static Value null(DataType type);

        explicit Value(std::int64_t value);

        explicit Value(double value);
        explicit Value(std::string value);

        explicit Value(int value);
        explicit Value(const char* value);

        // Not writing explicit Value(bool value) since we want to assert it accepts only a boolean value
        template <typename T> requires std::same_as<T, bool> explicit Value(T value)
            : Value(DataType::Boolean, ValueStorage{value}) {
        }

        [[nodiscard]] DataType type() const noexcept;
        [[nodiscard]] bool is_null() const noexcept;
        [[nodiscard]] const ValueStorage& storage() const noexcept;
    
    private:
        Value(DataType type, ValueStorage storage);

        DataType type_;
        ValueStorage storage_;
};

}

#endif
