/**
 * @file types.hpp
 * @brief Type utilities.
 * 
 * @copyright 
 * MIT License
 * 
 * For the full copyright and license information, please view the LICENSE file that was distributed with this project.
 * 
 * @author Johannes Pietrzyk
 */

#pragma once
#include <cstddef>
#include <cstdint>
#include <tuple>
#include <string>
#include <type_traits>
#include <typeinfo>
#include <cxxabi.h>
#include <memory>
#include <cstdlib>
#include <limits>
#include <variant>

/**
 * @brief A macro to get the type name of a variable.
 */
#define TYPENAME(x) tuddbs::type_name<decltype(x)>()

namespace tuddbs {

    /**
     * @brief A function to get the type name of a variable.
     * @tparam T The type of the variable.
     * @return The type name of the variable.
     */
    template<class T>
    std::string type_name( ) {
        typedef typename std::remove_reference<T>::type TR;
        std::unique_ptr<char, void (*)(void *)> own (
            abi::__cxa_demangle( typeid( TR ).name(), nullptr,nullptr, nullptr ),
            std::free
        );
        std::string r = own != nullptr ? own.get() : typeid( TR ).name();
        if(std::is_const<TR>::value) {
            r += " const";
        }
        if (std::is_volatile<TR>::value) {
            r += " volatile";
            }
        if (std::is_lvalue_reference<T>::value) {
            r += "&";
        } else if(std::is_rvalue_reference<T>::value) {
            r += "&&";
        }
        return r;
    }
    template <>
    inline std::string type_name<uint8_t>() {
        return "uint8_t";
    }
    template <>
    inline std::string type_name<uint16_t>() {
        return "uint16_t";
    }
    template <>
    inline std::string type_name<uint32_t>() {
        return "uint32_t";
    }
    template <>
    inline std::string type_name<uint64_t>() {
        return "uint64_t";
    }
    template <>
    inline std::string type_name<int8_t>() {
        return "int8_t";
    }
    template <>
    inline std::string type_name<int16_t>() {
        return "int16_t";
    }
    template <>
    inline std::string type_name<int32_t>() {
        return "int32_t";
    }
    template <>
    inline std::string type_name<int64_t>() {
        return "int64_t";
    }
    template <>
    inline std::string type_name<float>() {
        return "float";
    }
    template <>
    inline std::string type_name<double>() {
        return "double";
    }
    template <class... Args>
    auto expand_args(std::string const & sep, Args&&... args) {
      std::ostringstream oss;
      ((oss << std::forward<Args>(args) << sep), ...);
      auto msg = oss.str();
      if (!msg.empty() && !sep.empty()) {
        msg.erase(msg.size() - sep.size());
      }
      return msg;
    }
} // namespace tuddbs