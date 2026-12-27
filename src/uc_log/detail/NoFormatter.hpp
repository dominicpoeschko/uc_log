#pragma once

// The texts of the compile errors for a log argument that cannot be formatted: a pointer, and a type without a
// formatter with what gives it one in this build. Built only where the error is (normalizeLogArgument, uc_log.hpp):
// clang reads the text of an assertion that holds, too.

#include <string>
#include <string_view>
#include <type_traits>

namespace uc_log { namespace Detail {
    // T as the compiler spells it; `auto` keeps gcc from explaining std::string_view behind it
    template<typename T>
    constexpr auto typeNameOf() {
        std::string_view name{__PRETTY_FUNCTION__};
        name.remove_prefix(name.find("T = ") + 4);
        name.remove_suffix(1);
        return name;
    }

    // A pointer that is not logged, whatever formatter there is: every one but void*
    template<typename T>
    constexpr bool refusedPointer
      = std::is_pointer_v<T> && !std::is_same_v<T, void*> && !std::is_same_v<T, void const*>;

    template<typename T>
    constexpr std::string_view refusedPointerText() {
        if(std::is_same_v<T, char*> || std::is_same_v<T, char const*>) {
            return "char pointers cannot be logged: the length is not safely knowable from "
                   "a pointer - log the literal or array itself, or state the contract by "
                   "wrapping it in std::string_view";
        }
        return "typed pointers cannot be logged: log the pointee, cast to void* to log the "
               "address, or wrap a buffer in std::span or std::string_view";
    }

    // `Reflect`: whether this build formats structs by their members (UC_LOG_USE_AGLIO). glaze reads the members only of
    // a type with linkage. The text says so for every struct: clang's name of one in a function does not show it.
    template<typename T,
             bool Reflect>
    constexpr std::string noFormatterText() {
        if(refusedPointer<T>) { return std::string{refusedPointerText<T>()}; }
        std::string const name{typeNameOf<T>()};
        std::string       text = name + " has no remote_fmt::formatter, so it cannot be logged: ";
        if(!Reflect && std::is_class_v<T> && std::is_aggregate_v<T>) {
            text += "set LOG_REFLECTED_STRUCTS ON in kvasir_executable_variants() "
                    "(UC_LOG_USE_AGLIO=1), which logs a struct by its members if it is declared "
                    "outside functions and unnamed namespaces, or ";
        }
        return text + "specialize remote_fmt::formatter<" + name + ">";
    }
}}   // namespace uc_log::Detail
