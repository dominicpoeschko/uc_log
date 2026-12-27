// Argument forms the UC_LOG macros must reject; one per UC_LOG_FAIL_CASE, each a hard compile
// error (the static_assert in normalizeLogArgument), so CMakeLists.txt builds every case as its
// own excluded target (uc_log_add_fail_test: the build must fail with the case's own text). The backend stubs match
// log_macro_tests.cpp so that the only thing failing to compile is the argument under test, and case 0 is the control
// that must build: it proves the stubs and includes are sound. Keep both lists in step. UC_LOG_USE_AGLIO comes from
// CMakeLists.txt per case. Case 4 must build too: with -Wshadow an error, a scope environment and a backend that
// counts its losses (RecordFrame::reportLost instantiated), nothing the macros or the frame declare shadows a name.
// So must case 5: a formatter of one's own, for a type and for a range of a type that has none. The cases of a missing
// formatter are built with the catalog too (log_macro_catalog): the arguments then go another way, as in a firmware.
#if UC_LOG_FAIL_CASE == 4
    #pragma GCC diagnostic error "-Wshadow"
#endif
#include "uc_log/uc_log.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <tuple>

#if UC_LOG_FAIL_CASE == 4
namespace test {
struct Counting {};
}   // namespace test
#endif

namespace uc_log {

template<>
struct ComBackend<Tag::User> {
    static void write(std::span<std::byte const>) {}
};

template<>
struct LogClock<Tag::User> {
    static constexpr std::chrono::milliseconds now() { return std::chrono::milliseconds{0}; }
};

#if UC_LOG_FAIL_CASE == 4
template<>
struct ComBackend<::test::Counting> {
    struct Mark {
        std::uint32_t pending;
    };

    static void write(std::span<std::byte const>) {}

    static void noteRecord() {}

    static Mark lossMark() { return Mark{1}; }

    static void lossSettle(Mark) {}
};

template<>
struct LogClock<::test::Counting> {
    static constexpr std::chrono::milliseconds now() { return std::chrono::milliseconds{0}; }
};
#endif

}   // namespace uc_log

#if UC_LOG_FAIL_CASE == 4
namespace counted_scope {
UC_LOG_ENV(::uc_log::setting::Backend<::test::Counting>,
           ::uc_log::setting::MinLevel<::uc_log::LogLevel::info>);

inline void log(int value) {
    UC_LOG_W("{}", value);
    UC_LOG_AT(::uc_log::LogLevel::error, 12, "caller.cpp", "{} {}", value, value);
    {
        UC_LOG_SCOPE_MIN_LEVEL(warn);
        UC_LOG_E("inner {}", value);
    }
}
}   // namespace counted_scope
#endif

#if UC_LOG_FAIL_CASE == 3 || UC_LOG_FAIL_CASE == 5 || UC_LOG_FAIL_CASE == 7
// at namespace scope: glaze reflects only a type with linkage
struct Reflected {
    int a;
    int b;
};
#endif

#if UC_LOG_FAIL_CASE == 5
struct Celsius {
    int degrees;
};

template<>
struct remote_fmt::formatter<Celsius> {
    template<typename Printer>
    constexpr auto format(Celsius const& value,
                          Printer&       printer) const {
        using namespace sc::literals;
        return format_to(printer.out(), "{} C"_sc, value.degrees);
    }
};

// remote_fmt's own formatter of a range asks for one of its elements; this one does not
template<>
struct remote_fmt::formatter<std::array<Reflected, 2>> {
    template<typename Printer>
    constexpr auto format(std::array<Reflected,
                                     2> const& value,
                          Printer&             printer) const {
        using namespace sc::literals;
        return format_to(printer.out(), "{}/{}"_sc, value[0].a, value[1].a);
    }
};
#endif

#if UC_LOG_FAIL_CASE == 6
// no aggregate: nothing reflects it
class Opaque {
public:
    explicit Opaque(int value) : value_{value} {}

    int value() const { return value_; }

private:
    int value_;
};
#endif

#if UC_LOG_FAIL_CASE == 8
// an aggregate the aglio formatter leaves out, as for a type that is to have a formatter of its own
struct LeftOut {
    int a;
};

template<>
inline constexpr bool aglio::formatAsStruct<LeftOut> = false;
#endif

#if UC_LOG_FAIL_CASE == 9
namespace {
struct Unnamed {
    int a;
};
}   // namespace
#endif

#if UC_LOG_FAIL_CASE == 10
// formatted by its members where aglio is on, and by the formatter below: neither is the more special one
struct Twice {
    int celsius;
};

template<typename T>
    requires requires(T const& value) { value.celsius; }
struct remote_fmt::formatter<T> {
    template<typename Printer>
    constexpr auto format(T const& value,
                          Printer& printer) const {
        using namespace sc::literals;
        return format_to(printer.out(), "{} C"_sc, value.celsius);
    }
};
#endif

void failCase();

void failCase() {
#if UC_LOG_FAIL_CASE == 0
    // the control: a loggable argument
    int value = 42;
    UC_LOG_I("{}", value);

#elif UC_LOG_FAIL_CASE == 1
    // a pointer has no loggable value
    int value = 42;
    UC_LOG_I("{}", &value);

#elif UC_LOG_FAIL_CASE == 2
    // a char pointer's length is only knowable via strlen, and a missing nul terminator is
    // undefined behaviour; std::string_view is the caller stating the contract
    char const* name = "runtime string";
    UC_LOG_I("{}", name);

#elif UC_LOG_FAIL_CASE == 3
    // a reflectable struct where the image has no aglio formatter (UC_LOG_USE_AGLIO=0, LOG_REFLECTED_STRUCTS OFF): the
    // error names the switch. With UC_LOG_USE_AGLIO=1 the same line is the control log_macro_accepts_reflected
    // (CMakeLists.txt).
    Reflected const value{1, 2};
    UC_LOG_I("{}", value);

#elif UC_LOG_FAIL_CASE == 4
    counted_scope::log(42);

#elif UC_LOG_FAIL_CASE == 5
    // a formatter of one's own is all a type needs, whatever a formatter of remote_fmt's would have asked for
    UC_LOG_I("{} {}", Celsius{21}, std::array<Reflected, 2>{});

#elif UC_LOG_FAIL_CASE == 6
    // no switch gives this one a formatter: the error names the specialization alone
    Opaque const value{1};
    UC_LOG_I("{} {}", value.value(), value);

#elif UC_LOG_FAIL_CASE == 7
    // inside what remote_fmt itself formats: the error names the type that lacks a formatter, not what it is in
    std::optional<std::array<std::tuple<int, Reflected>, 2>> const value{};
    UC_LOG_I("{}", value);

#elif UC_LOG_FAIL_CASE == 8
    // the image formats structs by their members, but not this one: no word of a switch that is on already
    LeftOut const value{1};
    UC_LOG_I("{}", value);

#elif UC_LOG_FAIL_CASE == 9
    // the switch alone does not help this one: glaze reflects only a type with linkage, and the error says so
    Unnamed const value{1};
    UC_LOG_I("{}", value);

#elif UC_LOG_FAIL_CASE == 10
    // two formatters are not none: the compiler's own error names both
    Twice const value{1};
    UC_LOG_I("{}", value);

#elif UC_LOG_FAIL_CASE == 11
    // a table of names: what a char pointer alone is refused for holds for its elements
    std::array<char const*, 2> const names{"a", "b"};
    UC_LOG_I("{}", names);

#elif UC_LOG_FAIL_CASE == 12
    std::optional<int*> const value{};
    UC_LOG_I("{}", value);

#else
    #error "unknown UC_LOG_FAIL_CASE"
#endif
}

int main() {}
