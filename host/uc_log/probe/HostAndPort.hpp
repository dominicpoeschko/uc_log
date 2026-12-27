#pragma once
// A probe's address as a person writes it: `host`, `host:port`, an IPv6 address whole (`2001:db8::7`: more colons
// than one, so no port can stand behind them), or an IPv6 address in brackets with or without a port
// (`[2001:db8::7]:4100`, `[::1]` - RFC 3986 3.2.2's IP-literal). One reading for the printer's --host and the probe's
// tools.
#include <arpa/inet.h>
#include <array>
#include <charconv>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace uc_log::probe {

struct HostAndPort {
    std::string                  host{};   // without brackets: what a resolver takes
    std::optional<std::uint16_t> port{};   // none written
    bool                         operator==(HostAndPort const&) const = default;
};

namespace Detail {
    // 1..65535, digits only
    [[nodiscard]] inline std::optional<std::uint16_t> portOf(std::string_view text) {
        std::uint32_t     value{};
        auto const* const last  = std::to_address(text.end());
        auto const [end, error] = std::from_chars(std::to_address(text.begin()), last, value);
        if(text.empty() || error != std::errc{} || end != last || value == 0 || value > 0xFFFFU) {
            return std::nullopt;
        }
        return static_cast<std::uint16_t>(value);
    }

    // an IPv6 address, a zone (`%eth0`, RFC 6874) behind it allowed: a host:port with a colon too many is none
    [[nodiscard]] inline bool isIpv6(std::string_view text) {
        auto const                    address = text.substr(0, text.find('%'));
        std::string const             terminated{address};
        std::array<unsigned char, 16> bytes{};
        return text.find('%') != text.size() - 1
            && inet_pton(AF_INET6, terminated.c_str(), bytes.data()) == 1;
    }
}   // namespace Detail

/// nullopt: no host, a bracket not closed or holding no IPv6 address, anything behind the closing bracket but
/// `:port`, a colon with no port (1..65535) behind it, more colons than one that are no IPv6 address.
/// Wherever the number of colons decides: IPv6's own form decides, not a guess.
[[nodiscard]] inline std::optional<HostAndPort> hostAndPort(std::string_view text) {
    if(text.starts_with('[')) {
        auto const close = text.find(']');
        if(close == std::string_view::npos || !Detail::isIpv6(text.substr(1, close - 1))) {
            return std::nullopt;
        }
        HostAndPort found{.host = std::string{text.substr(1, close - 1)}, .port = std::nullopt};
        auto const  rest = text.substr(close + 1);
        if(rest.empty()) { return found; }
        if(!rest.starts_with(':')) { return std::nullopt; }
        found.port = Detail::portOf(rest.substr(1));
        if(!found.port) { return std::nullopt; }
        return found;
    }
    auto const colon = text.find(':');
    if(colon == std::string_view::npos) {
        if(text.empty()) { return std::nullopt; }
        return HostAndPort{.host = std::string{text}, .port = std::nullopt};
    }
    if(text.find(':', colon + 1) != std::string_view::npos) {
        if(!Detail::isIpv6(text)) { return std::nullopt; }
        return HostAndPort{.host = std::string{text}, .port = std::nullopt};   // IPv6, taken whole
    }
    if(colon == 0) { return std::nullopt; }
    auto const port = Detail::portOf(text.substr(colon + 1));
    if(!port) { return std::nullopt; }
    return HostAndPort{.host = std::string{text.substr(0, colon)}, .port = port};
}

}   // namespace uc_log::probe
