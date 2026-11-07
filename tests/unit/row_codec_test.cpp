#include "rqe/storage/row_codec.hpp"
#include "common/test_helpers.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace {

using namespace rqe;
using rqe::test::check_row;
using rqe::test::require;
using rqe::test::require_throws;

std::vector<std::byte> bytes(std::initializer_list<unsigned char> values) {
    std::vector<std::byte> result;
    for (auto value : values) {
        result.push_back(static_cast<std::byte>(value));
    }
    return result;
}

Schema mixed_schema() {
    return Schema{{{"i", DataType::Int64}, {"d", DataType::Double},
                   {"b", DataType::Boolean}, {"s", DataType::String},
                   {"n", DataType::Int64, true}}};
}

Row mixed_row() {
    return Row{{Value{-2}, Value{1.5}, Value{true},
                Value{std::string{"a\0\xff", 3}}, Value::null(DataType::Int64)}};
}

std::vector<std::byte> known_record() {
    // Independent wire fixture: five fields, -2, 1.5, true, a/NUL/0xff, NULL Int64.
    return bytes({
        0x52, 0x51, 0x45, 0x52, 1, 5, 0, 0, 0, 0, 0, 0, 0,
        1, 1, 0xfe, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        2, 1, 0, 0, 0, 0, 0, 0, 0xf8, 0x3f,
        3, 1, 1,
        4, 1, 3, 0, 0, 0, 0, 0, 0, 0, 'a', 0, 0xff,
        1, 0,
    });
}

void expect_invalid(std::span<const std::byte> record, const Schema& schema) {
    // Insufficient for any decoded allocation: invalid data must be rejected first.
    MemoryBudget budget{1};
    require_throws<std::invalid_argument>([&] { (void)RowCodec::decode(record, schema, budget); },
                                          "malformed record was not rejected before allocation");
    require(budget.used_bytes() == 0 && budget.peak_bytes() == 0,
            "validation allocated decoded storage");
}

void test_known_wire_encoding() {
    MemoryBudget budget{65536};
    const auto expected = known_record();
    {
        const auto encoded = RowCodec::encode(mixed_row(), mixed_schema(), budget);
        require(encoded.size() == expected.size(), "wire size differs from independent fixture");
        require(std::equal(encoded.begin(), encoded.end(), expected.begin()), "incorrect wire encoding");
        require(RowCodec::encoded_size(mixed_row(), mixed_schema()) == expected.size(),
                "size estimate differs from wire format");
        require(budget.used_bytes() >= encoded.capacity(), "encoded buffer is not budgeted");
    }
    require(budget.used_bytes() == 0, "encoding leaked its buffer");
}

void test_known_wire_decoding() {
    MemoryBudget budget{65536};
    {
        const auto decoded = RowCodec::decode(known_record(), mixed_schema(), budget);
        check_row(decoded, mixed_row());
    }
    require(budget.used_bytes() == 0, "decoded fixture leaked memory");
}

void test_empty_row_and_typed_nulls() {
    MemoryBudget budget{65536};
    const Schema empty_schema{std::vector<Column>{}};
    const auto empty_wire = bytes({0x52, 0x51, 0x45, 0x52, 1, 0, 0, 0, 0, 0, 0, 0, 0});
    {
        auto encoded = RowCodec::encode(Row{}, empty_schema, budget);
        require(encoded.size() == empty_wire.size() &&
                std::equal(encoded.begin(), encoded.end(), empty_wire.begin()), "empty row format changed");
        const auto before = budget.used_bytes();
        require(RowCodec::decode(encoded, empty_schema, budget).column_count() == 0, "empty row gained fields");
        require(budget.used_bytes() == before, "empty decoded row allocated value storage");
    }
    const Schema schema{{{"i", DataType::Int64, true}, {"d", DataType::Double, true},
                         {"b", DataType::Boolean, true}, {"s", DataType::String, true}}};
    const Row nulls{{Value::null(DataType::Int64), Value::null(DataType::Double),
                     Value::null(DataType::Boolean), Value::null(DataType::String)}};
    {
        auto encoded = RowCodec::encode(nulls, schema, budget);
        require(encoded.size() == 21, "NULL fields unexpectedly have payloads");
        check_row(RowCodec::decode(encoded, schema, budget), nulls);
    }
    require(budget.used_bytes() == 0, "empty/NULL round trip leaked memory");
}

void test_scalar_bit_preservation() {
    MemoryBudget budget{65536};
    const Schema integer_schema{{{"i", DataType::Int64}}};
    for (auto value : {std::numeric_limits<std::int64_t>::min(), std::int64_t{-1},
                       std::int64_t{0}, std::numeric_limits<std::int64_t>::max()}) {
        const Row original{{Value{value}}};
        auto encoded = RowCodec::encode(original, integer_schema, budget);
        check_row(RowCodec::decode(encoded, integer_schema, budget), original);
    }
    const Schema double_schema{{{"d", DataType::Double}}};
    for (std::uint64_t bits : {0ULL, 0x8000000000000000ULL, 1ULL, 0x7fefffffffffffffULL,
                              0x7ff0000000000000ULL, 0xfff0000000000000ULL,
                              0x7ff8000000000001ULL, 0x7ff8000000000002ULL}) {
        const Row original{{Value{std::bit_cast<double>(bits)}}};
        auto encoded = RowCodec::encode(original, double_schema, budget);
        const auto decoded = RowCodec::decode(encoded, double_schema, budget);
        require(std::bit_cast<std::uint64_t>(std::get<double>(decoded.value(0).storage())) == bits,
                "floating representation changed");
    }
    const Schema bool_schema{{{"b", DataType::Boolean}}};
    for (bool value : {false, true}) {
        const Row original{{Value{value}}};
        auto encoded = RowCodec::encode(original, bool_schema, budget);
        check_row(RowCodec::decode(encoded, bool_schema, budget), original);
    }
    require(budget.used_bytes() == 0, "scalar round trips leaked memory");
}

void test_string_ownership_and_budget_lifetime() {
    const Schema schema{{{"text", DataType::String}}};
    for (const auto& text : {std::string{}, std::string{"a\0b", 3}, std::string(8192, 'x')}) {
        const Row original{{Value{text}}};
        Row decoded;
        {
            auto encoded = [&] {
                MemoryBudget budget{65536};
                return RowCodec::encode(original, schema, budget);
            }();
            MemoryBudget budget{65536};
            decoded = RowCodec::decode(encoded, schema, budget);
            require(budget.used_bytes() > 0, "decoded values were not charged");
            std::fill(encoded.begin(), encoded.end(), std::byte{0xff});
        }
        // Input buffer and both originating budgets have been destroyed.
        check_row(decoded, original);
        decoded = Row{};
    }
}

void test_truncation_and_trailing_bytes() {
    auto record = known_record();
    const auto schema = mixed_schema();
    for (std::size_t length = 0; length < record.size(); length++) {
        expect_invalid(std::span<const std::byte>{record}.first(length), schema);
    }
    record.push_back(std::byte{0});
    expect_invalid(record, schema);
}

void test_header_tags_and_schema_validation() {
    const auto original = known_record();
    const auto schema = mixed_schema();
    for (std::size_t offset : {std::size_t{0}, std::size_t{4}, std::size_t{5},
                               std::size_t{13}, std::size_t{14}, std::size_t{35}}) {
        auto changed = original;
        changed[offset] = std::byte{0xff};
        expect_invalid(changed, schema);
    }
    auto huge_count = original;
    std::fill(huge_count.begin() + 5, huge_count.begin() + 13, std::byte{0xff});
    expect_invalid(huge_count, schema);
    expect_invalid(original, Schema{{{"wrong_count", DataType::Int64}}});
    const Schema different_type{{{"i", DataType::Double}, {"d", DataType::Double},
                                 {"b", DataType::Boolean}, {"s", DataType::String},
                                 {"n", DataType::Int64, true}}};
    expect_invalid(original, different_type);
    const Schema not_nullable{{{"i", DataType::Int64}, {"d", DataType::Double},
                               {"b", DataType::Boolean}, {"s", DataType::String},
                               {"n", DataType::Int64}}};
    expect_invalid(original, not_nullable);
    // Names and permission to accept NULL do not change a non-NULL field's wire representation.
    MemoryBudget budget{65536};
    const auto boolean = bytes({0x52, 0x51, 0x45, 0x52, 1, 1, 0, 0, 0, 0, 0, 0, 0, 3, 1, 0});
    check_row(RowCodec::decode(boolean, Schema{{{"renamed", DataType::Boolean, true}}}, budget),
              Row{{Value{false}}});
    expect_invalid(boolean, Schema{{{"bad", static_cast<DataType>(99)}}});
}

void test_untrusted_string_lengths() {
    const Schema schema{{{"s", DataType::String}}};
    auto record = bytes({0x52, 0x51, 0x45, 0x52, 1, 1, 0, 0, 0, 0, 0, 0, 0,
                         4, 1, 1, 0, 0, 0, 0, 0, 0, 0, 'x'});
    record[15] = std::byte{2};
    expect_invalid(record, schema);
    std::fill(record.begin() + 15, record.begin() + 23, std::byte{0xff});
    expect_invalid(record, schema);
    std::fill(record.begin() + 15, record.begin() + 23, std::byte{0});
    expect_invalid(record, schema); // Declared empty string leaves an extra byte.
}

void test_invalid_encode_allocates_nothing() {
    MemoryBudget budget{1};
    const Schema schema{{{"i", DataType::Int64}}};
    for (const Row& row : {Row{}, Row{{Value{true}}}, Row{{Value::null(DataType::Int64)}}}) {
        require_throws<std::invalid_argument>([&] { (void)RowCodec::encoded_size(row, schema); },
                                              "size calculation accepted invalid row");
        require_throws<std::invalid_argument>([&] { (void)RowCodec::encode(row, schema, budget); },
                                              "encoding allocated before schema validation");
    }
    const auto invalid_type = static_cast<DataType>(99);
    require_throws<std::invalid_argument>([&] {
        (void)RowCodec::encode(Row{{Value::null(invalid_type)}},
                              Schema{{{"bad", invalid_type, true}}}, budget);
    }, "unsupported NULL type was encoded");
    require(budget.peak_bytes() == 0, "invalid encoding consumed budget");
}

void test_encode_and_decode_exact_budget_boundaries() {
    const Schema schema{{{"s", DataType::String}}};
    const Row original{{Value{std::string(4096, 'x')}}};
    MemoryBudget calibration{65536};
    std::size_t encode_charge = 0;
    std::size_t decode_charge = 0;
    std::vector<std::byte> fixture;
    {
        auto encoded = RowCodec::encode(original, schema, calibration);
        encode_charge = calibration.used_bytes();
        fixture.assign(encoded.begin(), encoded.end());
        const auto decoded = RowCodec::decode(encoded, schema, calibration);
        decode_charge = calibration.used_bytes() - encode_charge;
    }
    require(calibration.used_bytes() == 0, "calibration leaked storage");
    for (auto limit : {encode_charge - 1, encode_charge, encode_charge + 1}) {
        MemoryBudget budget{limit};
        if (limit < encode_charge) {
            require_throws<std::bad_alloc>([&] { (void)RowCodec::encode(original, schema, budget); },
                                          "encoder exceeded budget");
        } else {
            auto encoded = RowCodec::encode(original, schema, budget);
            require(budget.used_bytes() == encode_charge, "unexpected encoded memory charge");
        }
        require(budget.used_bytes() == 0 && budget.peak_bytes() <= limit, "encode leaked or exceeded cap");
    }
    for (auto limit : {decode_charge - 1, decode_charge, decode_charge + 1}) {
        MemoryBudget budget{limit};
        if (limit < decode_charge) {
            require_throws<std::bad_alloc>([&] { (void)RowCodec::decode(fixture, schema, budget); },
                                          "decoder exceeded budget");
        } else {
            auto decoded = RowCodec::decode(fixture, schema, budget);
            check_row(decoded, original);
            require(budget.used_bytes() == decode_charge, "unexpected decoded memory charge");
        }
        require(budget.used_bytes() == 0 && budget.peak_bytes() <= limit, "decode leaked or exceeded cap");
    }
    // A live encoded buffer must remain charged while the row is materialized.
    MemoryBudget shared{encode_charge + decode_charge - 1};
    auto encoded = RowCodec::encode(original, schema, shared);
    require_throws<std::bad_alloc>([&] { (void)RowCodec::decode(encoded, schema, shared); },
                                  "decoder ignored the live encoded buffer");
    require(shared.used_bytes() == encode_charge, "failed decode released input or leaked output");

    MemoryBudget encode_shared{encode_charge + decode_charge - 1};
    const auto budgeted_input = original.clone(encode_shared);
    require_throws<std::bad_alloc>([&] { (void)RowCodec::encode(budgeted_input, schema, encode_shared); },
                                  "encoder ignored the live source row");
    require(encode_shared.used_bytes() == decode_charge, "failed encoding changed source accounting");
}

void test_partial_string_decode_failure_cleanup() {
    const Schema schema{{{"a", DataType::String}, {"b", DataType::String}}};
    const Row original{{Value{std::string(4096, 'a')}, Value{std::string(4096, 'b')}}};
    MemoryBudget source_budget{65536};
    auto encoded = RowCodec::encode(original, schema, source_budget);
    std::size_t partial_charge = 0;
    {
        MemoryBudget calibration{65536};
        const auto partial = Row{{Value{std::string(4096, 'a')}, Value{""}}}.clone(calibration);
        partial_charge = calibration.used_bytes();
    }
    // The value array and first string fit, but constructing the second string fails.
    MemoryBudget budget{partial_charge};
    require_throws<std::bad_alloc>([&] { (void)RowCodec::decode(encoded, schema, budget); },
                                  "second string unexpectedly fit");
    require(budget.peak_bytes() == partial_charge, "failure did not exercise partially decoded values");
    require(budget.used_bytes() == 0, "partially decoded strings leaked");
    MemoryBudget retry{65536};
    check_row(RowCodec::decode(encoded, schema, retry), original);
    require(retry.used_bytes() == 0, "successful retry leaked storage");
}

}

int main() {
    return rqe::test::run_tests({
        {"known wire encoding", test_known_wire_encoding},
        {"known wire decoding", test_known_wire_decoding},
        {"empty row and typed NULLs", test_empty_row_and_typed_nulls},
        {"scalar bit preservation", test_scalar_bit_preservation},
        {"string ownership and budget lifetime", test_string_ownership_and_budget_lifetime},
        {"truncation and trailing bytes", test_truncation_and_trailing_bytes},
        {"header tags and schema validation", test_header_tags_and_schema_validation},
        {"untrusted string lengths", test_untrusted_string_lengths},
        {"invalid encoding allocates nothing", test_invalid_encode_allocates_nothing},
        {"encode/decode exact budget boundaries", test_encode_and_decode_exact_budget_boundaries},
        {"partial string decode failure cleanup", test_partial_string_decode_failure_cleanup},
    });
}
