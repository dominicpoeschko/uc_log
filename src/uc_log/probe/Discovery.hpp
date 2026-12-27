#pragma once
// What a Kvasir debug probe says of itself where probes are looked for. Probes are found through slook, the multicast
// service discovery (UDP, slook::defaultGroup and slook::defaultPort): each announces one service, "kvasir-probe." and
// its name, whose port is its control port, and a client asks for every service of that prefix (host/uc_log/probe/
// Finder.hpp). What a list of probes shows and a connection needs beyond a name, an address and a port is the service's
// info: this struct.
//
// It is no part of Wire.hpp's schema hash: a probe and a client built from different texts of Wire.hpp still find each
// other - that is what the hash in here is for. One header for both ends, the standard library alone (no slook, no
// mp-units).

#include "uc_log/probe/Text.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace uc_log::probe::discovery {

/// In front of a probe's name (its host name: its mDNS name without ".local") in the name of its service.
inline constexpr std::string_view servicePrefix{"kvasir-probe."};

/// What finds every probe: slook's pattern of a name's beginning.
inline constexpr std::string_view everyProbe{"kvasir-probe.#"};

/// The longest name a probe has and the longest build stamp it tells (Wire.hpp's Limit::name and Limit::build).
inline constexpr std::size_t nameBytes{32};
inline constexpr std::size_t buildBytes{128};

struct ProbeInfo {
    std::uint64_t
      schemaHash{};   // of its Wire.hpp: a list says "another protocol" before anyone connects
    std::uint32_t    serial{};
    std::uint16_t    streamPort{};
    std::uint16_t    pagePort{};   // its diagnostics page (HTTP); 0: it serves none
    std::uint8_t     sessions{};   // clients connected
    Text<buildBytes> build{};      // its firmware's build stamp
    constexpr bool   operator==(ProbeInfo const&) const = default;
};

}   // namespace uc_log::probe::discovery
