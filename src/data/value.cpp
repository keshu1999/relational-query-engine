#include "rqe/data/value.hpp"

#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>

namespace rqe {

Value::Value(DataType type, ValueStorage storage)
    : type_(type), storage_(std::move(storage)) {
}

Value Value::null(DataType type) {
    return Value(type, std::monostate{});
}

Value::Value(std::int64_t value) : Value(DataType::Int64, ValueStorage(value)) {
}

Value::Value(double value) : Value(DataType::Double, ValueStorage(value)) {
}

Value::Value(std::string_view value) : Value(ValueString{value}) {
}

Value::Value(ValueString value) : Value(DataType::String, ValueStorage{std::move(value)}) {
}

Value::Value(std::string_view value, MemoryBudget& budget)
    : Value(ValueString{value, BudgetAllocator<char>{budget}}) {
}

Value::Value(int value) : Value(static_cast<std::int64_t>(value)) {
}

Value::Value(const char* value) : Value(
    value != nullptr ?
        std::string_view{value} :
        throw std::invalid_argument("Use Value::null() to construct SQL NULL")
) {
}

DataType Value::type() const noexcept {
    return type_;
}

bool Value::is_null() const noexcept {
    return std::holds_alternative<std::monostate>(storage_);
}

const ValueStorage& Value::storage() const noexcept {
    return storage_;
}

Value Value::clone(MemoryBudget& budget) const {
    if (const auto* text = std::get_if<ValueString>(&storage_)) {
        return Value{
            std::string_view{text->data(), text->size()},
            budget
        };
    }

    return *this;
}

}
