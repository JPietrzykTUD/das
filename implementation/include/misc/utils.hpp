/**
 * @file utils.hpp
 * @brief Utility functions and types for working with std::tuple and std::variant.
 * 
 * @copyright 
 * MIT License
 * 
 * For the full copyright and license information, please view the LICENSE file that was distributed with this project.
 * 
 * @author Johannes Pietrzyk
 */
#pragma once
#include <tuple>
#include <variant>

namespace tuddbs::utils {
    /**
     * @defgroup helper structs for std::tuple / std::variant 
     * @{
     */

    /**
     * @brief A helper struct to concatenate multiple std::tuple types into a single std::tuple type.
     * @tparam Tuples The types of the tuples to concatenate.
     */
    template <typename... Tuples>
    struct tuple_cat;
    template <typename... Ts, typename... Us>
    struct tuple_cat<std::tuple<Ts...>, std::tuple<Us...>> {
        using type = std::tuple<Ts..., Us...>;
    };
    template <typename T, typename... Rest>
    struct tuple_cat<T, Rest...> {
        using type = typename tuple_cat<T, typename tuple_cat<Rest...>::type>::type;
    };
    template <typename T>
    struct tuple_cat<T> {
        using type = T;
    };
    /**
     * @brief A helper struct to convert a std::tuple type to a std::variant type.
     * @tparam Tuple The type of the tuple to convert.
     */
    template <typename Tuple>
    struct tuple_to_variant;
    template <typename... Ts>
    struct tuple_to_variant<std::tuple<Ts...>> {
        using type = std::variant<Ts...>;
    };
    
    /** 
     * @brief A helper struct to check if a type is contained in a std::variant type.
     * @tparam T The type to check.
     * @tparam Variant The variant type to check against.
     * @note This struct uses SFINAE to check if the type is contained in the variant.
     * @note It uses std::is_same_v to check for type equality.
     */
    template <typename T, typename Variant>
    struct variant_contains;

    /**
     * @brief Specialization of variant_contains for std::variant.
     * @tparam T The type to check.
     * @tparam Types The types contained in the variant.
     * @note This specialization uses a fold expression to check if the type is contained in the variant.
     * @note It uses std::is_same_v to check for type equality.
     */
    template <typename T, typename... Types>
    struct variant_contains<T, std::variant<Types...>>
        : std::bool_constant<(std::is_same_v<T, Types> || ...)>
    {};

    /**
     * @brief A helper variable template to check if a type is contained in a std::variant type.
     * @tparam T The type to check.
     * @tparam Variant The variant type to check against.
     * @note This variable template uses the variant_contains struct to check for type containment.
     */
    template <typename T, typename Variant = std::variant<>>
    constexpr bool variant_contains_v = variant_contains<T, Variant>::value;

    /** @} */ // End of helper structs for std::tuple / std::variant

} // namespace tuddbs::utils


namespace bitmap_enum {
    template <class E>
    constexpr std::underlying_type_t<E> to_under(E e) noexcept {
        return static_cast<std::underlying_type_t<E>>(e);
    }
    template <class E>
    constexpr E operator|(E a, E b) noexcept {
        return static_cast<E>(to_under(a) | to_under(b));
    }
    template <class E>
    constexpr E operator&(E a, E b) noexcept {
        return static_cast<E>(to_under(a) & to_under(b));
    }
    template <class E>
    constexpr E& operator|=(E& a, E b) noexcept {
        return a = (a | b);
    }

    template <class E>
    consteval unsigned bits_needed() noexcept {
        using U = std::make_unsigned_t<std::underlying_type_t<E>>;
        U max_value = static_cast<U>(E::_max_value);
        return (max_value == 0) ? 1u: std::bit_width(max_value);
    }

    template <class E>
    consteval std::underlying_type_t<E> get_mask() noexcept {
        using U = std::make_unsigned_t<std::underlying_type_t<E>>;
        U bits = bits_needed<E>();
        return (bits >= sizeof(U) * 8) ? static_cast<U>(-1) : ((U{1} << bits) - U{1});
    }

}