/**
 * @file transform/dedup/delta/delta_types.hpp
 * @brief Helper structs for delta encoding.
 * 
 * @copyright 
 * MIT License
 * 
 * For the full copyright and license information, please view the LICENSE file that was distributed with this project.
 * 
 * @author Johannes Pietrzyk
 */

#pragma once
#include <cstdint>
#include <limits>
#include <type_traits>


/**
 * @brief Type trait selecting the smallest fixed-width unsigned integer type that can hold values up to N.
 *
 * @tparam N Positive compile-time constant representing the maximum value that must be representable (> 0).
 *
 * Resolves to a member type alias `type` that is one of `std::uint8_t`, `std::uint16_t`,
 * `std::uint32_t`, or `std::uint64_t`, whichever is sufficient to represent `N`.
 *
 * Example:
 * @code
 * using U8  = smallest_uint<200>::type;                  // U8  == std::uint8_t
 * using U16 = smallest_uint<1000>::type;                 // U16 == std::uint16_t
 * using U32 = smallest_uint<70000>::type;                // U32 == std::uint32_t
 * using U64 = smallest_uint<5'000'000'000ULL>::type;     // U64 == std::uint64_t
 * @endcode
 *
 * @note If N exceeds std::numeric_limits<std::uint64_t>::max(), the selected type is still
 *       `std::uint64_t` and therefore cannot represent `N`.
 * @throws static_assert If `N == 0`.
 * @see std::conditional, std::numeric_limits
 */
template <std::uintmax_t N>
struct smallest_uint {
    static_assert(N > 0, "N must be greater than 0");
    using type = typename std::conditional<
        ((N - 1) <= std::numeric_limits<std::uint8_t>::max()),  std::uint8_t,
        typename std::conditional<
            ((N - 1) <= std::numeric_limits<std::uint16_t>::max()), std::uint16_t,
            typename std::conditional<
                ((N - 1) <= std::numeric_limits<std::uint32_t>::max()), std::uint32_t,
                std::uint64_t
            >::type
        >::type
    >::type;
};


/**
 * @brief Selected unsigned integer type.
 *
 * The smallest `std::uint*_t` able to represent all values in the range `[0, N]`.
 */
template <std::uintmax_t N>
using smallest_uint_t = typename smallest_uint<N>::type;


/**
 * @brief Compact representation of a change to be applied at a specific offset.
 *
 * Pairs a relative position within a contiguous sequence with a value to apply
 * at that position. Suitable for expressing sparse modifications such as patching,
 * diff/delta encoding, and change tracking.
 *
 * @tparam ValueT   Type of the delta value stored.
 * @tparam OffsetT  Unsigned integral type for the relative offset from a base
 *                  position. Defaults to std::uint16_t.
 */
template <typename ValueT, typename OffsetT = std::uint16_t>
struct [[gnu::packed]] Delta {
    using offset_t = OffsetT;
    using value_t  = ValueT;
    offset_t _offset{};
    value_t  _delta{};
    bool operator<(const Delta& o) const { return _offset < o._offset; }
    size_t offset() const noexcept { return static_cast<size_t>(_offset); }
    ValueT value() const noexcept { return _delta; }
};
