#pragma once
// An RP2350 debug key as a person writes it into a file: the key's 128 bits as one hexadecimal number, the most
// significant digit first - 32 digits, "0x" in front or not, white space anywhere between them. The number's bits
// 15:0 are OTP row KEYn_0, bits 127:112 row KEYn_7 (RP2350 datasheet, OTP_DATA KEY1_0 ... KEY6_7), which is the order of
// uc_log::probe::DebugKey (Wire.hpp). The standard library alone: the printer's options check a file with it at start,
// the probe transport reads the file at every connection.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace uc_log::probe {

/// The key in `text`; nullopt: it is not 32 hexadecimal digits (and white space). The digits are never part of a
/// message: a caller says why a key was refused, never what it held.
constexpr std::optional<std::array<std::uint16_t,
                                   8>>
parseDebugKey(std::string_view text) {
    constexpr std::size_t digits{32};
    auto const            isSpace = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
    };
    std::size_t begin{};
    while(begin != text.size() && isSpace(text[begin])) { ++begin; }
    text = text.substr(begin);
    if(text.starts_with("0x") || text.starts_with("0X")) { text = text.substr(2); }

    std::array<std::uint16_t, 8> key{};
    std::size_t                  seen{};
    for(char const c : text) {
        if(isSpace(c)) { continue; }
        unsigned nibble{};
        if(c >= '0' && c <= '9') {
            nibble = static_cast<unsigned>(c - '0');
        } else if(c >= 'a' && c <= 'f') {
            nibble = static_cast<unsigned>(c - 'a') + 10U;
        } else if(c >= 'A' && c <= 'F') {
            nibble = static_cast<unsigned>(c - 'A') + 10U;
        } else {
            return std::nullopt;
        }
        if(seen == digits) { return std::nullopt; }
        // digit `seen` from the left holds bits 127 - 4 * seen down to 124 - 4 * seen
        std::size_t const low = (digits - 1 - seen) * 4;
        auto&             row = key[low / 16];
        row                   = static_cast<std::uint16_t>(row | (nibble << (low % 16)));
        ++seen;
    }
    if(seen != digits) { return std::nullopt; }
    return key;
}

}   // namespace uc_log::probe
