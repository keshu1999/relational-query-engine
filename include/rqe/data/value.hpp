#ifndef RQE_DATA_VALUE_HPP
#define RQE_DATA_VALUE_HPP

#include "rqe/data/data_type.hpp"
#include "rqe/execution/budget_allocator.hpp"

#include <concepts>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>

namespace rqe {

using ValueString = std::basic_string<
    char,
    std::char_traits<char>,
    BudgetAllocator<char>
>;

using ValueStorage = std::variant<
    std::monostate,
    std::int64_t,
    double,
    bool,
    ValueString
>;

class Value {
public:
    static Value null(DataType type);

    explicit Value(std::int64_t value);

    explicit Value(double value);
    explicit Value(std::string_view value);
    explicit Value(ValueString value);
    Value(std::string_view value, MemoryBudget& budget);

    explicit Value(int value);
    explicit Value(const char* value);

    // Accept only bool. Prevent pointers from converting to Boolean values.
    template <typename T> requires std::same_as<T, bool>
    explicit Value(T value)
        : Value(DataType::Boolean, ValueStorage{value}) {
    }

    [[nodiscard]] DataType type() const noexcept;
    [[nodiscard]] bool is_null() const noexcept;
    [[nodiscard]] const ValueStorage& storage() const noexcept;
    [[nodiscard]] Value clone(MemoryBudget& budget) const;

private:
    Value(DataType type, ValueStorage storage);

    DataType type_;
    ValueStorage storage_;
};

}

#endif
