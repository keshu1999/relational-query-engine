#include "rqe/storage/row_codec.hpp"
#include "rqe/data/column.hpp"
#include "rqe/data/data_type.hpp"
#include "rqe/data/value.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>

namespace rqe {

namespace {

static_assert(CHAR_BIT == 8);
static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);
static_assert(sizeof(std::size_t) <= sizeof(std::uint64_t));

constexpr std::array magic{std::byte{0x52}, std::byte{0x51}, std::byte{0x45}, std::byte{0x52}};
constexpr std::uint8_t version = 1;
constexpr std::size_t header_size = magic.size() + 1 + 8;

std::uint8_t wire_type(DataType type) {
    // Explicit tags keep the format independent of enum declaration order.
    switch (type) {
        case DataType::Int64: return 1;
        case DataType::Double: return 2;
        case DataType::Boolean: return 3;
        case DataType::String: return 4;
    }
    throw std::invalid_argument("RowCodec: unsupported data type");
}

void add_size(std::size_t& size, std::size_t amount) {
    if (amount > std::numeric_limits<std::size_t>::max() - size) {
        throw std::length_error("RowCodec: encoded size overflow");
    }
    size += amount;
}

void append_integer(EncodedRow& output, std::uint64_t value) {
    for (int i = 0; i < 8; i++) {
        output.push_back(static_cast<std::byte>(value & 0xff));
        value >>= 8;
    }
}

// Called only with a checked eight-byte payload.
std::uint64_t integer_bits(std::span<const std::byte> payload) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; i++) {
        value |= std::uint64_t{std::to_integer<std::uint8_t>(payload[i])} << (8 * i);
    }
    return value;
}

class Reader {
public:
    explicit Reader(std::span<const std::byte> bytes) : bytes_(bytes) {}

    std::span<const std::byte> take(std::size_t size) {
        if (size > bytes_.size()) {
            throw std::invalid_argument("RowCodec: truncated record");
        }
        const auto result = bytes_.first(size);
        bytes_ = bytes_.subspan(size);
        return result;
    }

    std::uint8_t byte() {
        return std::to_integer<std::uint8_t>(take(1)[0]);
    }

    std::uint64_t integer() {
        return integer_bits(take(8));
    }

    std::size_t remaining() const noexcept {
        return bytes_.size();
    }

private:
    std::span<const std::byte> bytes_;
};

void read_header(Reader& reader, const Schema& schema) {
    for (const auto expected : magic) {
        if (reader.byte() != std::to_integer<std::uint8_t>(expected)) {
            throw std::invalid_argument("RowCodec: invalid magic");
        }
    }
    if (reader.byte() != version) {
        throw std::invalid_argument("RowCodec: unsupported version");
    }
    if (reader.integer() != schema.column_count()) {
        throw std::invalid_argument("RowCodec: column count does not match schema");
    }
}

struct Field {
    bool present;
    std::span<const std::byte> payload;
};

Field read_field(Reader& reader, const Column& column) {
    if (reader.byte() != wire_type(column.type)) {
        throw std::invalid_argument("RowCodec: type tag does not match schema");
    }
    const auto present = reader.byte();
    if (present > 1) {
        throw std::invalid_argument("RowCodec: invalid presence tag");
    }
    if (present == 0) {
        if (!column.nullable) {
            throw std::invalid_argument("RowCodec: NULL in non-nullable column");
        }
        return {false, {}};
    }
    switch (column.type) {
        case DataType::Int64:
        case DataType::Double:
            return {true, reader.take(8)};
        case DataType::Boolean: {
            const auto payload = reader.take(1);
            if (std::to_integer<std::uint8_t>(payload[0]) > 1) {
                throw std::invalid_argument("RowCodec: invalid Boolean payload");
            }
            return {true, payload};
        }
        case DataType::String: {
            const auto size = reader.integer();
            // Compare before narrowing, and never add an untrusted length.
            if (size > reader.remaining()) {
                throw std::invalid_argument("RowCodec: string length exceeds record");
            }
            return {true, reader.take(static_cast<std::size_t>(size))};
        }
    }
    throw std::invalid_argument("RowCodec: unsupported data type");
}

void validate_record(std::span<const std::byte> bytes, const Schema& schema) {
    Reader reader{bytes};
    read_header(reader, schema);
    for (std::size_t i = 0; i < schema.column_count(); i++) {
        (void)read_field(reader, schema.column(i));
    }
    if (reader.remaining() != 0) {
        throw std::invalid_argument("RowCodec: trailing bytes after row");
    }
}

// The field of one column, reached by reading the fields before it.
Field field_at(std::span<const std::byte> bytes, const Schema& schema, std::size_t index) {
    Reader reader{bytes};
    read_header(reader, schema);
    for (std::size_t i = 0; i < index; i++) {
        (void)read_field(reader, schema.column(i));
    }
    return read_field(reader, schema.column(index));
}

template <typename T>
int compare_ordered(const T& left, const T& right) {
    return left < right ? -1 : right < left ? 1 : 0;
}

// Orders two present payloads of one type as RowComparator orders their values, with NaN after every number and strings by unsigned bytes.
int compare_payloads(DataType type, std::span<const std::byte> left, std::span<const std::byte> right) {
    switch (type) {
        case DataType::Int64:
            return compare_ordered(std::bit_cast<std::int64_t>(integer_bits(left)),
                                   std::bit_cast<std::int64_t>(integer_bits(right)));
        case DataType::Double: {
            const double lhs = std::bit_cast<double>(integer_bits(left));
            const double rhs = std::bit_cast<double>(integer_bits(right));
            if (std::isnan(lhs) || std::isnan(rhs)) {
                return std::isnan(lhs) == std::isnan(rhs) ? 0 : std::isnan(lhs) ? 1 : -1;
            }
            return compare_ordered(lhs, rhs);
        }
        case DataType::Boolean:
            return compare_ordered(std::to_integer<std::uint8_t>(left[0]), std::to_integer<std::uint8_t>(right[0]));
        case DataType::String: {
            const auto bytes = [](std::byte byte) { return std::to_integer<std::uint8_t>(byte); };
            const std::size_t common = std::min(left.size(), right.size());
            for (std::size_t i = 0; i < common; i++) {
                if (const int order = compare_ordered(bytes(left[i]), bytes(right[i])); order != 0) {
                    return order;
                }
            }
            return compare_ordered(left.size(), right.size());
        }
    }
    throw std::invalid_argument("RowCodec: unsupported data type");
}

void decode_values(std::span<const std::byte> bytes, const Schema& schema,
                   MemoryBudget& budget, RowStorage& values) {
    Reader reader{bytes};
    read_header(reader, schema);
    for (std::size_t i = 0; i < schema.column_count(); i++) {
        const auto& column = schema.column(i);
        const auto field = read_field(reader, column);
        if (!field.present) {
            values.push_back(Value::null(column.type));
            continue;
        }
        switch (column.type) {
            case DataType::Int64:
                values.emplace_back(std::bit_cast<std::int64_t>(integer_bits(field.payload)));
                break;
            case DataType::Double:
                values.emplace_back(std::bit_cast<double>(integer_bits(field.payload)));
                break;
            case DataType::Boolean:
                values.emplace_back(field.payload[0] == std::byte{1});
                break;
            case DataType::String:
                values.emplace_back(std::string_view{
                    reinterpret_cast<const char*>(field.payload.data()), field.payload.size()}, budget);
                break;
        }
    }
}

}

std::size_t RowCodec::encoded_size(const Row& row, const Schema& schema) {
    schema.validate(row);
    std::size_t size = header_size;
    for (std::size_t i = 0; i < row.column_count(); i++) {
        const auto& value = row.value(i);
        (void)wire_type(value.type());
        add_size(size, 2);
        if (value.is_null()) {
            continue;
        }
        switch (value.type()) {
            case DataType::Int64:
            case DataType::Double:
                add_size(size, 8);
                break;
            case DataType::Boolean:
                add_size(size, 1);
                break;
            case DataType::String:
                add_size(size, 8);
                add_size(size, std::get<ValueString>(value.storage()).size());
                break;
        }
    }
    return size;
}

EncodedRow RowCodec::encode(const Row& row, const Schema& schema, MemoryBudget& budget) {
    const auto size = encoded_size(row, schema);
    EncodedRow output{BudgetAllocator<std::byte>{budget}};
    output.reserve(size);
    output.insert(output.end(), magic.begin(), magic.end());
    output.push_back(static_cast<std::byte>(version));
    append_integer(output, row.column_count());
    for (std::size_t i = 0; i < row.column_count(); i++) {
        const auto& value = row.value(i);
        output.push_back(static_cast<std::byte>(wire_type(value.type())));
        output.push_back(value.is_null() ? std::byte{0} : std::byte{1});
        if (value.is_null()) {
            continue;
        }
        switch (value.type()) {
            case DataType::Int64:
                append_integer(output, std::bit_cast<std::uint64_t>(std::get<std::int64_t>(value.storage())));
                break;
            case DataType::Double:
                append_integer(output, std::bit_cast<std::uint64_t>(std::get<double>(value.storage())));
                break;
            case DataType::Boolean:
                output.push_back(std::get<bool>(value.storage()) ? std::byte{1} : std::byte{0});
                break;
            case DataType::String: {
                const auto& text = std::get<ValueString>(value.storage());
                append_integer(output, text.size());
                for (unsigned char character : text) {
                    output.push_back(static_cast<std::byte>(character));
                }
                break;
            }
        }
    }
    return output;
}

Row RowCodec::decode(std::span<const std::byte> bytes, const Schema& schema, MemoryBudget& budget) {
    validate_record(bytes, schema);
    RowStorage values{BudgetAllocator<Value>{budget}};
    values.reserve(schema.column_count());
    decode_values(bytes, schema, budget, values);
    return Row::from_storage(std::move(values));
}

std::optional<int> RowCodec::compare_keys(std::span<const std::byte> left, std::span<const std::byte> right,
                                          const Schema& schema, const SortKey& key) noexcept {
    try {
        for (const auto& column : key) {
            if (column.index >= schema.column_count()) {
                return std::nullopt;
            }
            const auto lhs = field_at(left, schema, column.index);
            const auto rhs = field_at(right, schema, column.index);
            if (!lhs.present || !rhs.present) {
                if (!lhs.present && !rhs.present) {
                    continue;
                }
                const int result = lhs.present ? 1 : -1;
                return column.null_order == NullOrder::First ? result : -result;
            }
            const int result = compare_payloads(schema.column(column.index).type, lhs.payload, rhs.payload);
            if (result != 0) {
                return column.direction == SortDirection::Ascending ? result : -result;
            }
        }
        return 0;
    } catch (...) {
        return std::nullopt;
    }
}

}
