// printer/Options.hpp: a firmware tree's .printer_args line (cmake/RttJlink.cmake's printer_option_table) parses,
// the signatures are read, a malformed one is refused, and the defaults are the documented ones.
#include "uc_log/printer/Options.hpp"

#include "support/Check.hpp"
#include "uc_log/printer/BackendNotes.hpp"
#include "uc_log/probe/UsbPort.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

std::optional<uc_log::printer::PrinterOptions> parse(std::vector<std::string> args) {
    args.insert(args.begin(), "uc_log_printer");
    std::vector<char*> argv;
    argv.reserve(args.size());
    for(auto& a : args) { argv.push_back(a.data()); }
    return uc_log::printer::parseOptions(static_cast<int>(argv.size()), argv.data());
}

// the shape of an RP2350 tree's <target>.printer_args, one argument per line there
std::vector<std::string> printerArgs() {
    return {"--device",
            "RP2350_M33_0",
            "--speed",
            "100000",
            "--map_file",
            "app_debug.map",
            "--hex_file",
            "app_debug_flash.hex",
            "--string_constants_file",
            "app_debug_string_constants.json",
            "--probe",
            "probe a",
            "--pre_reset_command",
            "w4 0x4001A004 0x01000000",
            "--pre_reset_command",
            "w4 0x4001B004 0x01000000",
            "--flash_uncached_offset",
            "0x04000000",
            "--stall_signature",
            "0x400d0000,0x3,0x3",
            "--stall_recovery",
            "w4 0x400d801c 0x00000000",
            "--flash_ready_signature",
            "0x400d0000,0x5,0x0",
            "--build_command",
            "true",
            "--log_dir",
            "log"};
}

void firmwareTreeLine() {
    auto const o = parse(printerArgs());
    CHECK(o.has_value(), "parses");
    if(!o) { return; }
    CHECK(o->device == "RP2350_M33_0" && o->speed == 100000 && o->probe == "probe a"
            && o->mapFile == "app_debug.map" && o->logDir == "log",
          "the plain options");
    CHECK(o->preResetCommands.size() == 2 && o->preResetCommands[0].address == 0x4001'A004U
            && o->preResetCommands[0].value == 0x0100'0000U,
          "the pre-reset writes");
    CHECK(o->flashUncachedOffset == 0x0400'0000U, "the uncached offset, in hex");
    CHECK(o->stallSignature && o->stallSignature->conditions.size() == 1
            && o->stallSignature->conditions[0].address == 0x400d'0000U
            && o->stallSignature->conditions[0].mask == 3
            && o->stallSignature->recovery.size() == 1,
          "the stall signature and its recovery");
    CHECK(o->flashReady.size() == 1 && o->flashReady[0].mask == 5, "the flash-ready signature");
}

void defaults() {
    auto const o = parse(printerArgs());
    if(!o) { return; }
    CHECK(o->unixTransport && o->controlSocket == "auto" && o->controlPort == 34565
            && o->duplexBasePort == 34600 && o->controlHistoryMb == 128,
          "control socket defaults");
    CHECK(!o->disableUi && !o->ramImage && o->host.empty() && !o->parkSignature && !o->flashWindow
            && !o->rttViaDll && o->stallFirstStep == 1 && o->uiFrameInterval.count() == 0
            && !o->uiStats,
          "the rest off");
}

void malformed() {
    auto args = printerArgs();
    args.insert(args.end(), {"--stall_signature", "0x400d0000,0x3"});
    CHECK(!parse(args), "a stall signature of two words is refused");
    args = printerArgs();
    args.insert(args.end(), {"--park_signature", "1,2,x"});
    CHECK(!parse(args), "a word that is no hex number is refused");
    args = printerArgs();
    args.insert(args.end(), {"--flash_window", "0x10000000"});
    CHECK(!parse(args), "a flash window without its size is refused");
    args = printerArgs();
    args.insert(args.end(), {"--flash_window", "0x10000000,0x400000,0x1"});
    CHECK(!parse(args), "a flash window with a word too many is refused, not cut short");
    args = printerArgs();
    args.insert(args.end(), {"--flash_uncached_offset", "0x3000000,0x1"});
    CHECK(!parse(args), "an offset with a second word is refused");
    // recovery lines without a stall signature would undo nothing: refused, well-formed or not
    args = {"--device",
            "RP2350_M33_0",
            "--speed",
            "100000",
            "--map_file",
            "a.map",
            "--hex_file",
            "a.hex",
            "--string_constants_file",
            "a.json",
            "--build_command",
            "true",
            "--log_dir",
            "log"};
    CHECK(parse(args).has_value(), "the line without stall options parses");
    auto noSignature = args;
    noSignature.insert(noSignature.end(), {"--stall_recovery", "w4 0x400d801c 0x00000000"});
    CHECK(!parse(noSignature), "a stall recovery without a stall signature is refused");
    noSignature = args;
    noSignature.insert(noSignature.end(), {"--stall_recovery", "w4"});
    CHECK(!parse(noSignature), "a malformed stall recovery without a stall signature is refused");
    noSignature = args;
    noSignature.insert(noSignature.end(),
                       {"--stall_signature", "0x400d0000,0x3,0x3", "--stall_recovery", "w4"});
    CHECK(!parse(noSignature), "a malformed stall recovery with its signature is refused");
    args = printerArgs();
    args.insert(args.end(), {"--park_signature", "0x40000000,0xff,0x1,0x2000,0x5"});
    CHECK(!parse(args), "a park signature of five words is refused");
    args = printerArgs();
    args.insert(args.end(), {"--park_signature", "0x40000000,0xff,0x1,0x2000"});
    auto const park = parse(args);
    CHECK(park && park->parkSignature && park->parkSignature->pc == 0x2000U,
          "a park signature with its pc");
}

// --flash_uncached_offset is a hex word like every address of the command line (it went through std::stoul base 0
// before: "4000000" was decimal there); the other refusals say their option and stop the start.
void offsetAndRefusals() {
    auto args = printerArgs();
    args.insert(args.end(), {"--flash_uncached_offset", "4000000"});
    auto const bare = parse(args);
    CHECK(bare && bare->flashUncachedOffset == 0x0400'0000U, "an offset without 0x is hex");
    args = printerArgs();
    args.insert(args.end(), {"--flash_uncached_offset", "0x1g"});
    CHECK(!parse(args), "an offset that is no hex word is refused");
    args = printerArgs();
    args.insert(args.end(), {"--transport", "udp"});
    CHECK(!parse(args), "a transport other than unix or tcp is refused");
    args = printerArgs();
    args.insert(args.end(), {"--transport", "tcp", "--bind_address", "not-an-address"});
    auto const tcp = parse(args);
    CHECK(!tcp, "a bind address that is none is refused");
    args = printerArgs();
    args.insert(args.end(),
                {"--transport", "tcp", "--bind_address", "0.0.0.0", "--ram_image", "--disable_ui"});
    auto const any = parse(args);
    CHECK(any && !any->unixTransport && any->bindAddress.to_string() == "0.0.0.0" && any->ramImage
            && any->disableUi,
          "tcp on every address, the two flags");
    args = printerArgs();
    args.erase(args.begin(), args.begin() + 2);   // no --device
    CHECK(!parse(args), "a required option left out is refused");
}

// --jlink_script_file: off by default, a file there is taken as it is written, one that is not refuses the start (the
// DLL would fail at every connect, the first and every reconnect)
void jlinkScriptFile() {
    auto const none = parse(printerArgs());
    CHECK(none && none->jlinkScriptFile.empty(), "no script by default");
    auto const path = std::filesystem::temp_directory_path()
                    / ("uc_log_options_" + std::to_string(::getpid()) + ".JLinkScript");
    std::ofstream{path} << "int InitTarget(void) { return 0; }\n";
    auto args = printerArgs();
    args.insert(args.end(), {"--jlink_script_file", path.string()});
    auto const taken = parse(args);
    CHECK(taken && taken->jlinkScriptFile == path.string(), "an existing script is taken");
    std::filesystem::remove(path);
    CHECK(!parse(args), "a script that is not there is refused");
    args = printerArgs();
    args.insert(args.end(), {"--jlink_script_file", ""});
    auto const empty = parse(args);
    CHECK(empty && empty->jlinkScriptFile.empty(), "an empty path is none");
}

// --debug_key_file: off by default; a file that holds a key is taken by its path, one that is not there or holds no key
// refuses the start - by why, never by what the file holds
void debugKeyFile() {
    auto const none = parse(printerArgs());
    CHECK(none && none->debugKeyFile.empty(), "no key by default");
    auto const path = std::filesystem::temp_directory_path()
                    / ("uc_log_options_" + std::to_string(::getpid()) + ".debugkey");
    std::ofstream{path} << "0x0100030205040706 0908 0B0A 0D0C 0F0E\n";
    auto args = printerArgs();
    args.insert(args.end(),
                {"--backend", "probe", "--host", "192.0.2.7", "--debug_key_file", path.string()});
    auto const taken = parse(args);
    CHECK(taken && taken->debugKeyFile == path.string(), "a file with a key is taken");
    std::ofstream{path} << "0x0100030205040706 0908 0B0A 0D0C 0F0E 00\n";
    CHECK(!parse(args), "a file that holds no key is refused");
    std::filesystem::remove(path);
    CHECK(!parse(args), "a file that is not there is refused");
    args = printerArgs();
    args.insert(args.end(), {"--debug_key_file", ""});
    auto const empty = parse(args);
    CHECK(empty && empty->debugKeyFile.empty(), "an empty path is none");
}

// --rtt_via_dll, --stall_first_step, --ui_fps, --ui_stats: the printer's switches, options like every other (it reads
// no environment for them)
void switches() {
    auto args = printerArgs();
    args.insert(args.end(), {"--rtt_via_dll", "--stall_first_step", "3"});
    auto const on = parse(args);
    CHECK(on && on->rttViaDll && on->stallFirstStep == 3 && !on->rttViaPrinter,
          "both switches taken");
    args.emplace_back("--rtt_via_printer");
    auto const byPrinter = parse(args);
    CHECK(byPrinter && byPrinter->rttViaPrinter && !byPrinter->leaveStuck,
          "RTT read by the printer on a probe");
    args.emplace_back("--leave_stuck");
    auto const left = parse(args);
    CHECK(left && left->leaveStuck, "a stuck target left as it is");
    CHECK(on && on->backend == uc_log::printer::Backend::jlink,
          "the J-Link is the backend unless another is named");
    args = printerArgs();
    args.insert(args.end(), {"--backend", "probe", "--host", "192.0.2.7"});
    auto const viaProbe = parse(args);
    CHECK(viaProbe && viaProbe->backend == uc_log::printer::Backend::probe, "--backend probe");
    CHECK(viaProbe && viaProbe->probe.empty(), "--probe of a J-Link means nothing to it");
    args = printerArgs();
    args.insert(args.end(), {"--backend", "probe", "--host", "192.0.2.7", "--probe", "801234567"});
    auto const besideJLink = parse(args);
    CHECK(besideJLink && besideJLink->host == "192.0.2.7" && besideJLink->probe.empty(),
          "nor with the J-Link a tree flashes with named");
    // the probe is at an address or on USB, said either way
    args = printerArgs();
    args.insert(args.end(), {"--backend", "probe", "--probe", "probe-51000001"});
    auto const searched = parse(args);
    CHECK(searched && searched->backend == uc_log::printer::Backend::probe && searched->host.empty()
            && searched->probe == "probe-51000001" && !searched->kvasirOnUsb,
          "a probe without --host: the one a search finds that --probe names, not one on USB");
    args = printerArgs();
    args.insert(args.end(), {"--backend", "probe", "--probe", ""});
    auto const anySearched = parse(args);
    CHECK(anySearched && anySearched->host.empty() && anySearched->probe.empty()
            && !anySearched->kvasirOnUsb,
          "with neither --host nor --usb_probe nor --probe: the only one a search finds");
    CHECK(viaProbe && !viaProbe->kvasirOnUsb && besideJLink && !besideJLink->kvasirOnUsb,
          "at --host: not on USB");
    bool const usb = uc_log::probe::usbBuiltIn();
    for(auto const* named : {"00C0FFEE", "00c0ffee"}) {
        args = printerArgs();
        args.insert(args.end(),
                    {"--backend", "probe", "--usb_probe", named, "--probe", "801234567"});
        auto const onUsb = parse(args);
        CHECK(usb ? onUsb && onUsb->backend == uc_log::printer::Backend::probe
                      && onUsb->host.empty() && onUsb->probe == named && onUsb->kvasirOnUsb
                  : !onUsb,
              "--usb_probe <serial>: that probe on USB, whatever the J-Link's --probe (refused "
              "without USB)");
    }
    args = printerArgs();
    args.insert(args.end(), {"--backend", "probe", "--usb_probe", "any", "--probe", "801234567"});
    auto const any = parse(args);
    CHECK(usb ? any && any->host.empty() && any->probe.empty() && any->kvasirOnUsb : !any,
          "--usb_probe any: the one there is");
    // a tree's JLINK_IP is both --host and the network J-Link it flashes through: beside --usb_probe it is the
    // J-Link's, and the probe is the one on USB
    args = printerArgs();
    args.insert(args.end(),
                {"--backend", "probe", "--usb_probe", "00C0FFEE", "--host", "192.0.2.7"});
    auto const besideNetworkJLink = parse(args);
    CHECK(usb ? besideNetworkJLink && besideNetworkJLink->backend == uc_log::printer::Backend::probe
                  && besideNetworkJLink->host.empty() && besideNetworkJLink->probe == "00C0FFEE"
                  && besideNetworkJLink->kvasirOnUsb
              : !besideNetworkJLink,
          "--usb_probe beside --host: the probe on USB, --host left to the J-Link (refused "
          "without USB)");
    for(auto const* wrong : {"12345", "00C0FFEG", "only"}) {
        args = printerArgs();
        args.insert(args.end(), {"--backend", "probe", "--usb_probe", wrong});
        CHECK(!parse(args), "--usb_probe that is neither 'any' nor a serial number is refused");
    }
    args = printerArgs();
    args.insert(args.end(), {"--usb_probe", "any"});
    CHECK(!parse(args), "--usb_probe without --backend probe is refused");
    args = printerArgs();
    args.insert(args.end(), {"--backend", "usb", "--host", "192.0.2.7"});
    CHECK(!parse(args), "a backend nobody has is refused");
    for(auto const* step : {"0", "4"}) {
        args = printerArgs();
        args.insert(args.end(), {"--stall_first_step", step});
        CHECK(!parse(args), "a step outside 1..3 is refused");
    }
    args = printerArgs();
    args.insert(args.end(), {"--ui_fps", "50", "--ui_stats"});
    auto const window = parse(args);
    CHECK(window && window->uiFrameInterval == std::chrono::milliseconds{20} && window->uiStats,
          "the window's pace as an interval, its report");
    args = printerArgs();
    args.insert(args.end(), {"--ui_fps", "1001"});
    CHECK(!parse(args), "a pace above 1000 frames per second is refused");
}

// the messages of the backend-bound options describe only the backend the printer begins on: a firmware tree that names
// a J-Link script for its flashing and a probe as the printer's backend gets no message about a J-Link running it
void backendNotes() {
    using uc_log::printer::Backend;
    uc_log::printer::PrinterOptions o{};
    CHECK(uc_log::printer::backendOptionNotes(o, Backend::jlink).empty(),
          "no such option: nothing said");
    o.jlinkScriptFile = "unlock.JLinkScript";
    o.debugKeyFile    = "chip.debugkey";
    o.rttViaDll       = true;
    o.rttViaPrinter   = true;
    auto const jlink  = uc_log::printer::backendOptionNotes(o, Backend::jlink);
    CHECK(jlink.size() == 3
            && jlink[0] == "the J-Link runs the script unlock.JLinkScript at every connect"
            && jlink[1].starts_with("--debug_key_file chip.debugkey means nothing to a J-Link")
            && jlink[2].starts_with("--rtt_via_dll: RTT through the J-Link DLL"),
          "on a J-Link: the script and the DLL's RTT are its, the key file is not");
    auto const probe = uc_log::printer::backendOptionNotes(o, Backend::probe);
    CHECK(
      probe.size() == 4
        && probe[0].starts_with(
          "--jlink_script_file unlock.JLinkScript means nothing to a Kvasir probe")
        && probe[1] == "the probe enters the debug key from chip.debugkey at every attach"
        && probe[2].starts_with("--rtt_via_dll means nothing to a Kvasir probe")
        && probe[3].starts_with("--rtt_via_printer: RTT read by the printer through the probe"),
      "on a probe: the key file and the printer's own reading are its, the script and the DLL's "
      "RTT are not");
    CHECK(std::ranges::none_of(probe, [](auto const& n) { return n.contains("the J-Link runs"); })
            && std::ranges::none_of(probe, [](auto const& n) { return n.contains("RTT through"); }),
          "and no message describes a J-Link at work");
}

// a printer built on a machine without SEGGER's library (jlink's JLinkAbsent.cpp)
// what the window starts with: a debugger page that says "a search finds" for a probe on USB would connect to another
// one at a click
void firstConnection() {
    using uc_log::printer::Backend;
    using uc_log::printer::ConnectBy;
    auto const by = [](std::vector<std::string> const& more) {
        auto args = printerArgs();   // names a J-Link: --probe "probe a"
        args.insert(args.end(), more.begin(), more.end());
        auto const o = uc_log::test::need(parse(args), "the options");
        return uc_log::printer::firstConnection(o);
    };
    auto const jlink = by({});
    CHECK(jlink.backend == Backend::jlink && jlink.by == ConnectBy::usb && jlink.host.empty()
            && jlink.probe == "probe a",
          "a J-Link without --host: on USB, by its name");
    auto const jlinkOnNetwork = by({"--host", "192.0.2.5"});
    CHECK(jlinkOnNetwork.by == ConnectBy::address && jlinkOnNetwork.host == "192.0.2.5",
          "a J-Link at --host: at that address");
    auto const probe = by({"--backend", "probe", "--host", "192.0.2.7"});
    CHECK(probe.backend == Backend::probe && probe.by == ConnectBy::address
            && probe.host == "192.0.2.7" && probe.probe.empty(),
          "a Kvasir probe at --host: at that address");
    auto const searched = by({"--backend", "probe"});
    CHECK(searched.by == ConnectBy::search && searched.host.empty() && searched.probe == "probe a",
          "with neither --host nor --usb_probe: by a search");
    if(!uc_log::probe::usbBuiltIn()) { return; }   // --usb_probe is refused (switches)
    auto const onUsb = by({"--backend", "probe", "--usb_probe", "00C0FFEE", "--host", "192.0.2.7"});
    CHECK(onUsb.by == ConnectBy::usb && onUsb.host.empty() && onUsb.probe == "00C0FFEE",
          "--usb_probe: on USB, by its serial number, the --host beside it the J-Link's");
    auto const any = by({"--backend", "probe", "--usb_probe", "any"});
    CHECK(any.by == ConnectBy::usb && any.probe.empty(),
          "--usb_probe any: on USB, the only one there");
}

void noJLinkLibrary() {
    using uc_log::printer::Backend;
    using uc_log::printer::backendMissing;
    auto const                            byDefault = parse(printerArgs());
    uc_log::printer::PrinterOptions const o{uc_log::test::need(byDefault, "the options")};
    CHECK(backendMissing(o.backend, true).empty(),
          "with the library a J-Link is the backend unless another is named");
    auto const why = backendMissing(o.backend, false);
    CHECK(why.contains("built without SEGGER's J-Link library"),
          "without it the printer says why it ends");
    CHECK(why.contains("--backend probe") && why.contains("KVASIR_DEBUG_PROBE")
            && why.contains("install SEGGER's J-Link software"),
          "and names both ways on");
    CHECK(why.contains("RP2350 only"), "with the only chip a Kvasir probe takes");
    CHECK(backendMissing(Backend::probe, false).empty(), "on a Kvasir probe it runs without it");
}
}   // namespace

int main(int    argc,
         char** argv) {
    return uc_log::test::run(argc,
                             argv,
                             {
                               { "firmwareTreeLine",  firmwareTreeLine},
                               {         "defaults",          defaults},
                               {        "malformed",         malformed},
                               {"offsetAndRefusals", offsetAndRefusals},
                               {  "jlinkScriptFile",   jlinkScriptFile},
                               {     "debugKeyFile",      debugKeyFile},
                               {         "switches",          switches},
                               {     "backendNotes",      backendNotes},
                               {   "noJLinkLibrary",    noJLinkLibrary},
                               {  "firstConnection",   firstConnection},
    });
}
