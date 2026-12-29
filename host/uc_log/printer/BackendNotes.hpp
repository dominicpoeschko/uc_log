#pragma once

// What the printer says about the options that belong to one backend only, whenever it begins on one:
// --jlink_script_file and --rtt_via_dll are the J-Link's, --debug_key_file the probe's (Options.cpp's --backend help).
// An option given to the other backend is said to mean nothing there, so the messages never describe a tool that is not
// used. And why a printer cannot start on its backend at all.

#include "uc_log/printer/Options.hpp"
#include "uc_log/printer/ReaderPort.hpp"

#include <fmt/format.h>
#include <string>
#include <string_view>
#include <vector>

namespace uc_log::printer {

/// The tool messages for `o`'s backend-bound options on `backend`, in the order of the options. A file is said by its
/// path, never by what it holds (a script or key file can carry a debug key).
inline std::vector<std::string> backendOptionNotes(PrinterOptions const& o,
                                                   Backend               backend) {
    bool const               probe = backend == Backend::probe;
    std::vector<std::string> notes;
    if(!o.jlinkScriptFile.empty()) {
        notes.push_back(
          probe ? fmt::format("--jlink_script_file {} means nothing to a Kvasir probe: it runs no "
                              "J-Link script",
                              o.jlinkScriptFile)
                : fmt::format("the J-Link runs the script {} at every connect", o.jlinkScriptFile));
    }
    if(!o.debugKeyFile.empty()) {
        notes.push_back(
          probe
            ? fmt::format("the probe enters the debug key from {} at every attach", o.debugKeyFile)
            : fmt::format(
                "--debug_key_file {} means nothing to a J-Link: a J-Link script enters a key",
                o.debugKeyFile));
    }
    // --rtt_via_dll: the max-throughput mode, with its known weaknesses (a session end drops the DLL's unread bytes
    // unannounced; an unannounced reset can replay); see --help
    if(o.rttViaDll) {
        notes.emplace_back(
          probe ? "--rtt_via_dll means nothing to a Kvasir probe: it has no J-Link DLL"
                : "--rtt_via_dll: RTT through the J-Link DLL (max throughput; a stop or reset can "
                  "drop or repeat lines without a message)");
    }
    if(o.rttViaPrinter && probe) {
        notes.emplace_back(
          "--rtt_via_printer: RTT read by the printer through the probe, access by access (the "
          "probe's own reader is not used)");
    }
    return notes;
}

/// Why this printer cannot take `backend`, empty when it can: a J-Link needs SEGGER's library, which `jlinkBuiltIn`
/// (JLink::builtIn) says is in the program. A printer built without it is one for a Kvasir probe.
inline std::string_view backendMissing(Backend backend,
                                       bool    jlinkBuiltIn) {
    if(jlinkBuiltIn || backend != Backend::jlink) { return {}; }
    return "this printer is built without SEGGER's J-Link library (libjlinkarm was not found when "
           "it was configured), so it cannot use a J-Link. A Kvasir debug probe (RP2350 only) "
           "needs none: --backend probe (a Kvasir tree: configure it with "
           "-DKVASIR_DEBUG_PROBE=usb, or where the probe is). For a J-Link install SEGGER's J-Link "
           "software and build the printer again";
}

}   // namespace uc_log::printer
