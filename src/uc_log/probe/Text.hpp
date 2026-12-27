#pragma once
// A text of at most Most bytes in place - no heap -, for the messages outside Wire.hpp that carry a name or a build stamp
// (Discovery.hpp, Update.hpp): aglio writes it as any range, its count and its bytes, and reads no more than Most.
//
// The standard library alone, every function constexpr: the probe's firmware and the host both compile it.

#include "uc_log/detail/Lifetimebound.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace uc_log::probe {

template<std::size_t Most>
class Text {
public:
    static_assert(Most <= 255,
                  "a text's size is one byte");

    using value_type = char;

    /// `text`, cut to Most.
    static constexpr Text of(std::string_view text) {
        Text out{};
        out.size_ = static_cast<std::uint8_t>(std::min(text.size(), Most));
        std::copy_n(text.begin(), out.size_, out.chars_.begin());
        return out;
    }

    static constexpr std::size_t capacity() { return Most; }

    static constexpr std::size_t max_size() { return Most; }

    [[nodiscard]] constexpr std::size_t size() const { return size_; }

    [[nodiscard]] constexpr bool empty() const { return size_ == 0; }

    /// `n` characters, cut to Most; the ones it grows by are 0.
    constexpr void resize(std::size_t n) {
        auto const to = std::min(n, Most);
        std::fill(
          std::next(chars_.begin(), static_cast<std::ptrdiff_t>(std::min(to, std::size_t{size_}))),
          std::next(chars_.begin(), static_cast<std::ptrdiff_t>(to)),
          char{});
        size_ = static_cast<std::uint8_t>(to);
    }

    [[nodiscard]] constexpr char* data() UC_LOG_LIFETIMEBOUND { return chars_.data(); }

    [[nodiscard]] constexpr char const* data() const UC_LOG_LIFETIMEBOUND { return chars_.data(); }

    [[nodiscard]] constexpr auto begin() UC_LOG_LIFETIMEBOUND { return chars_.begin(); }

    [[nodiscard]] constexpr auto begin() const UC_LOG_LIFETIMEBOUND { return chars_.begin(); }

    [[nodiscard]] constexpr auto end() { return std::next(chars_.begin(), size_); }

    [[nodiscard]] constexpr auto end() const { return std::next(chars_.begin(), size_); }

    [[nodiscard]] constexpr std::string_view view() const { return {chars_.data(), size_}; }

    constexpr bool operator==(Text const& other) const { return view() == other.view(); }

private:
    std::array<char, Most> chars_{};
    std::uint8_t           size_{};
};

}   // namespace uc_log::probe
