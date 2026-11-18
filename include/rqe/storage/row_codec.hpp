#ifndef RQE_STORAGE_ROW_CODEC_HPP
#define RQE_STORAGE_ROW_CODEC_HPP

#include "rqe/data/row.hpp"
#include "rqe/data/schema.hpp"
#include "rqe/execution/budget_allocator.hpp"
#include "rqe/execution/memory_budget.hpp"
#include "rqe/sort/sort_key.hpp"

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

namespace rqe {

using EncodedRow = std::vector<std::byte, BudgetAllocator<std::byte>>;

// Version 1, with all multi-byte numbers little-endian: "RQER", version:u8, column_count:u64, then tagged fields.
// Tags: Int64=1, Double=2, Boolean=3, String=4, and present is 0 or 1.
// Present scalars use 8/8/1 bytes, strings use length:u64 followed by bytes, and NULL fields have no payload.
// Column names are excluded, and schema checks cover count, types and NULL constraints.
class RowCodec {
public:
    // Validates the row and returns its wire bytes, excluding allocator overhead.
    // Invalid rows throw invalid_argument, and size overflow throws length_error.
    [[nodiscard]] static std::size_t encoded_size(const Row& row, const Schema& schema);

    // Input and output coexist, and the supplied budget charges the output buffer.
    [[nodiscard]] static EncodedRow encode(
        const Row& row, const Schema& schema, MemoryBudget& budget);

    // Accepts exactly one complete record, rejecting trailing bytes.
    // Validates before allocating, and malformed records throw invalid_argument.
    // Decoded values own their storage and use budget (bad_alloc on exhaustion).
    // The caller owns the input span and keeps it valid throughout this call.
    [[nodiscard]] static Row decode(
        std::span<const std::byte> bytes, const Schema& schema, MemoryBudget& budget);

    // Orders two encoded rows by key as RowComparator does, reading their key fields in place without decoding or allocating.
    // Returns -1, 0 or 1, or nothing when either record is malformed, and counts no comparison.
    [[nodiscard]] static std::optional<int> compare_keys(
        std::span<const std::byte> left, std::span<const std::byte> right,
        const Schema& schema, const SortKey& key) noexcept;
};

}

#endif
