#pragma once

// The debug probe a printer reaches its target through, as every front end and the control protocol say it: which
// backend it has, how a probe is chosen, and what is known of the one it is connected to. Std only: this header is in
// every translation unit of the window.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace uc_log::printer {

/// How the printer reaches its target (--backend).
enum class Backend : std::uint8_t {
    jlink,   // a SEGGER J-Link, through its DLL
    probe    // a Kvasir debug probe, over the network or on USB
};

/// What a person calls a probe of that kind, as its transport does (toolName).
constexpr std::string_view nameOf(Backend backend) {
    return backend == Backend::probe ? "Kvasir probe" : "J-Link";
}

/// How the probe is chosen: the one on USB, the one a search on the network finds (a Kvasir probe's way alone), or
/// the one at an address.
enum class ConnectBy : std::uint8_t { usb, search, address };

/// The probe a person chose: its kind, the way to it and its name there ("": the only one).
struct ProbePick {
    Backend     backend{Backend::jlink};
    ConnectBy   by{ConnectBy::usb};
    std::string name{};

    bool operator==(ProbePick const&) const = default;
};

/// The way to a probe.
enum class ProbeWay : std::uint8_t { usb, network };

/// A clock's rate in whole kilohertz: the unit is the type's, as a duration's is. No mp-units quantity: that costs
/// every translation unit of the window seconds to compile; what speaks to a probe has the quantity and makes this
/// one of it (uc_log/probe/ProbeTransport.hpp).
struct Kilohertz {
    std::uint32_t count{};
    bool          operator==(Kilohertz const&) const = default;
};

/// The probe of the printer's last connection, as the transport tells it.
struct ProbeInUse {
    Backend       backend{Backend::jlink};
    std::uint32_t serial{};
    /// nullopt: not known (a J-Link named by --probe: its DLL looks for it on USB and on the network)
    std::optional<ProbeWay> way{};
    std::string build{};   // a Kvasir probe's firmware; empty: a J-Link, which tells none
    /// SWCLK as the probe has it now (it goes slower where the wire damages data); nullopt: a J-Link tells none
    std::optional<Kilohertz> swclk{};
    bool                     operator==(ProbeInUse const&) const = default;
};

}   // namespace uc_log::printer
