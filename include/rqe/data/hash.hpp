#ifndef RQE_DATA_HASH_HPP
#define RQE_DATA_HASH_HPP

#include <cstdint>

namespace rqe {

// The splitmix64 finalizer, which spreads every input bit across the result.
[[nodiscard]] constexpr std::uint64_t mix64(std::uint64_t value) noexcept {
    value ^= value >> 30;
    value *= 0xbf58476d1ce4e5b9ULL;
    value ^= value >> 27;
    value *= 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

}

#endif
