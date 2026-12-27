#pragma once

// A probe in a list, as the window shows and names it - the debugger page (PrinterPages.hpp) and the question for a
// probe's name (Questions.hpp) alike: which of the probes found a way reaches, and by what name one is asked for.

#include "uc_log/printer/ProbeInUse.hpp"
#include "uc_log/printer/TargetPort.hpp"
#include "uc_log/probe/Usb.hpp"

#include <cstdint>
#include <fmt/format.h>
#include <string>
#include <string_view>

namespace uc_log::printer {

/// A probe's serial number as the probe itself shows it: a Kvasir probe's in 8 hexadecimal digits (--usb_probe takes
/// that form, and a search), a J-Link's in decimal.
inline std::string serialText(std::uint32_t serial,
                              bool          kvasir) {
    return kvasir ? fmt::format("{:08X}", serial) : fmt::format("{}", serial);
}

/// Whether a printer on the backend of `kvasir` reaches `probe` by `way`. A J-Link's way is not looked at: one on the
/// network that answered is in the list as well.
inline bool reachedBy(TargetPort::Probe const& probe,
                      bool                     kvasir,
                      ConnectBy                way) {
    return probe.kvasir == kvasir && (!kvasir || probe.onUsb == (way == ConnectBy::usb));
}

/// Whether `name` asks for `probe`: its serial number, or its nickname - but on USB a Kvasir probe has none (what
/// stands there is its place on the bus). A Kvasir probe's serial number in either case of its digits; a search takes it
/// in decimal too.
inline bool asksFor(std::string_view         name,
                    TargetPort::Probe const& probe) {
    if(name.empty()) { return false; }
    if(!probe.kvasir) {
        return name == serialText(probe.serialNumber, false) || name == probe.nickName;
    }
    if(uc_log::probe::usb::serialOf(name) == probe.serialNumber) { return true; }
    return !probe.onUsb
        && (name == probe.nickName || name == serialText(probe.serialNumber, false));
}

/// What stands for no name: the only probe the way reaches.
inline std::string_view anyProbeText(bool      kvasir,
                                     ConnectBy way) {
    if(!kvasir) { return "the only J-Link on USB"; }
    return way == ConnectBy::usb ? "the only Kvasir probe on USB"
                                 : "the only Kvasir probe that answers";
}

}   // namespace uc_log::printer
