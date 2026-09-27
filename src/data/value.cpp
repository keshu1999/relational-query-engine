#include "rqe/data/value.hpp"

#include <stdexcept>
#include <string>

namespace rqe {

Value::Value(DataType type, ValueStorage storage) {
    this->type_ = type;
    this->storage_ = std::move(storage);                // transfer contents into member, avoiding string copy
}

Value Value::null(DataType type) {
    return Value(type, std::monostate{});
}

Value::Value(std::int64_t value) : Value(DataType::Int64, ValueStorage(value)){
}

Value::Value(double value) : Value(DataType::Double, ValueStorage(value)) {
}

Value::Value(bool value) : Value(DataType::Boolean, ValueStorage(value)) {
}

Value::Value(std::string value) : Value(DataType::String, ValueStorage{std::move(value)}) {
}

Value::Value(int value) : Value(static_cast<std::int64_t>(value)){
}

Value::Value(const char* value) : Value(
    value != nullptr ?
        std::string{value} :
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

}
