#pragma once

// A probe in a list, as the window shows and names it - the debugger page (PrinterPages.hpp) and the question for a
// probe's name (Questions.hpp) alike: how a probe of either kind is written in a row, by what name one is asked for,
// and which one a name means.

#include "uc_log/printer/ProbeInUse.hpp"
#include "uc_log/printer/TargetPort.hpp"
#include "uc_log/probe/Usb.hpp"

#include <cstdint>
#include <expected>
#include <fmt/format.h>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uc_log::printer {

/// A probe's serial number as the probe itself shows it: a Kvasir probe's in 8 hexadecimal digits (--usb_probe takes
/// that form, and a search), a J-Link's in decimal.
inline std::string serialText(std::uint32_t serial,
                              bool          kvasir) {
    return kvasir ? fmt::format("{:08X}", serial) : fmt::format("{}", serial);
}

/// A probe of the list as the one chosen, by its serial number - or by its name where a search's answer did not tell
/// the serial number (a probe of another version). A J-Link on the network is reached as one on USB is:
/// its DLL looks for the serial number on both.
inline ProbePick pickOf(TargetPort::Probe const& probe) {
    return {.backend = probe.kvasir ? Backend::probe : Backend::jlink,
            .by      = probe.kvasir && !probe.onUsb ? ConnectBy::search : ConnectBy::usb,
            .name    = probe.kvasir && !probe.onUsb && probe.serialNumber == 0
                       ? probe.nickName
                       : serialText(probe.serialNumber, probe.kvasir)};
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

/// Whether `now` is `probe`: its kind, the way it is reached by, and a name of it.
inline bool chosen(ProbePick const&         now,
                   TargetPort::Probe const& probe) {
    auto const its = pickOf(probe);
    return now.backend == its.backend && now.by == its.by && asksFor(now.name, probe);
}

/// What stands for no name: the only probe the way reaches.
inline std::string_view anyProbeText(Backend   backend,
                                     ConnectBy way) {
    if(backend == Backend::jlink) { return "the only J-Link on USB"; }
    return way == ConnectBy::usb ? "the only Kvasir probe on USB"
                                 : "the only Kvasir probe that answers a search";
}

/// A probe of the list in a row: "J-Link 123 \"left\"", "Kvasir probe at 192.0.2.7 00C0FFEE \"bench\"".
inline std::string rowText(TargetPort::Probe const& probe) {
    auto text
      = fmt::format("{} {}",
                    probe.product.empty() ? nameOf(probe.kvasir ? Backend::probe : Backend::jlink)
                                          : std::string_view{probe.product},
                    serialText(probe.serialNumber, probe.kvasir));
    if(!probe.nickName.empty()) { text += fmt::format(" \"{}\"", probe.nickName); }
    return text;
}

/// Where the probe of a row is.
inline std::string_view whereText(TargetPort::Probe const& probe) {
    return probe.onUsb ? "on USB" : "on the network";
}

/// The probe `text` names, typed or chosen from the list (a row's own text, rowText): one of `probes`, the way it was
/// chosen by (`now`) first where a name fits several. A name none of them has: tried `now`'s way - the probe may answer
/// later -, a Kvasir probe on USB by its serial number alone. Empty: the only one there. The error: why it is no name.
inline std::expected<ProbePick,
                     std::string>
probeNamed(std::string_view                      text,
           std::vector<TargetPort::Probe> const& probes,
           ProbePick const&                      now) {
    std::optional<ProbePick> found;
    for(auto const& p : probes) {
        auto pick = pickOf(p);
        if(text == rowText(p)) { return pick; }
        if(!asksFor(text, p)) { continue; }
        bool const sameWay = pick.backend == now.backend && pick.by == now.by;
        if(!found || sameWay) { found = pick; }
    }
    if(found) { return *found; }
    // (from an address the way back to a name is each kind's usual one)
    auto const by = now.by != ConnectBy::address  ? now.by
                  : now.backend == Backend::probe ? ConnectBy::search
                                                  : ConnectBy::usb;
    if(now.backend == Backend::probe && by == ConnectBy::usb && !text.empty()
       && !uc_log::probe::usb::serialOf(text))
    {
        return std::unexpected{
          fmt::format("no probe of the list, and not a serial number (8 hexadecimal digits): {:?}",
                      text)};
    }
    return ProbePick{.backend = now.backend, .by = by, .name = std::string{text}};
}

}   // namespace uc_log::printer
