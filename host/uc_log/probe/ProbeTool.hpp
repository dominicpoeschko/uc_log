#pragma once
// uc_log_probe_tool, the program's whole work (host/probe_tool.cpp is its main): one thing done through a Kvasir debug
// probe and the program ends - what JLinkExe with a command file is for a J-Link. A firmware tree's flash_<target>,
// reset and connect targets run it when no printer serves the target; by hand it needs no tree.
//
//   uc_log_probe_tool <command> [options]
//
//   list                    the probes a search on the network finds and the ones on USB (--ask A[:PORT]: this
//                           address is asked too - a probe no question to the group reaches)
//   status                  the probe: serial number, build, uptime, sessions, what target it has attached; why its
//                           run began, and how it does (StatusText.hpp: its loops' turns a second, its stacks, the
//                           faults of its debug wires)
//   attach                  the target attached and looked at: DPIDR, CPUID, SWCLK, whether the core runs. Nothing on
//                           the target changes
//   halt                    the core halted where it is, and left halted when the program ends
//   go                      a halted core let run
//   reset [--line]          the target reset, and it runs; --line: one pulse of its reset line, held 20 ms or
//                           --low MILLISECONDS (1 to 1000, the most a probe holds it: the target in reset that long,
//                           the probe answering nobody meanwhile). A RAM image (--ram_image) is loaded again and started.
//                           --debug_reset: the whole chip reset over the two debug wires, where no reset line is wired;
//                           --rescue: the same, and the chip stays in its boot ROM - for an image that breaks the chip
//                           at every boot: flash another one behind it
//   flash                   --hex_file written (reset before, as the chip's pre-reset writes ask; reset after, and the
//                           image runs); a RAM image loaded and started. A download that fails is tried again, three
//                           times in all
//   verify                  --hex_file against the flash: exit 0 where the flash holds it (a CRC-32 of every sector
//                           and the target's SHA-256 of all of them), else 1 and how much differs. The sectors the
//                           file touches count whole, as flash writes them: 0xFF where the file has nothing. Nothing
//                           is written; the target starts again behind it
//   erase ADDRESS BYTES     that range of the flash erased, whole sectors of it, and proven blank; reset before and
//   erase --all             after. --all: the whole flash. Neither a range nor --all: refused
//   dump ADDRESS BYTES FILE the target's memory into FILE, whose name says how: .bin or .hex (Intel HEX, at ADDRESS).
//                           Flash is read as a flashing addresses it: past the address translation of an image that
//                           runs from a partition, and past the cache
//   read ADDRESS BYTES      the target's memory, as hexadecimal bytes
//   write ADDRESS WORD...   32-bit words written from ADDRESS on
//
// Which probe, as uc_log_printer takes it: --usb_probe any|SERIAL (on USB), --host ADDRESS[:PORT] (on the network),
// --probe NAME|SERIAL (the one a search finds by that), none of them: the only one a search finds.
// The target, as uc_log_printer takes it: --device, --speed (kHz, the most SWCLK may have; without it the probe's
// own most), --debug_key_file, --pre_reset_command "w4 ADDRESS VALUE" (as often as there are), --hex_file, --map_file,
// --ram_image.
// --args_file FILE: all of these from a firmware target's <target>.printer_args (one argument a line); what stands in
// it of a printer's other options is passed over, a file named in it without a directory is beside it. The file's way
// to the probe counts only if the file says `--backend probe` - else it is a J-Link's, and the command line says which
// probe (or `--backend probe`: the one a search finds). What the command line says goes before the file.
// --json: list and status as one JSON object.
// --help: the command line, alone.
//
// Exit codes:
//   0  done
//   1  not done: the probe was reached and the target or the request failed
//   2  the command line is wrong; nothing was asked of a probe
//   3  no probe: none found, not reached, held by another program on USB, or one of another protocol
//
// A template of the transport's connector, as the transport is: the program runs it on TCP, UDP and USB
// (TcpConnector), a test on a fake probe.
#include "jlink/JLink.hpp"   // JLink::MemoryWrite, JLink::parseCommand: a pre-reset command's text
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/MapSymbols.hpp"
#include "uc_log/printer/RamImage.hpp"
#include "uc_log/probe/Client.hpp"
#include "uc_log/probe/Finder.hpp"
#include "uc_log/probe/FlashJobs.hpp"
#include "uc_log/probe/HostAndPort.hpp"
#include "uc_log/probe/ProbeFlash.hpp"
#include "uc_log/probe/ProbeTransport.hpp"
#include "uc_log/probe/StatusText.hpp"
#include "uc_log/probe/UsbChannel.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <functional>
#include <iterator>
#include <mp-units/systems/si.h>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uc_log::probe::tool {

enum class Exit : int { done = 0, failed = 1, usage = 2, noProbe = 3 };

inline constexpr std::string_view clientName{"uc_log_probe_tool"};

/// How often a download is tried, and how long the chip is left to boot between two tries (the printer's reader:
/// RttReader.hpp flashAttempts, retryBootTime).
inline constexpr unsigned                  flashAttempts{3};
inline constexpr std::chrono::milliseconds retryBootTime{500};

/// What SWCLK may have at most when no --speed is given, in kHz: more than any probe has - a probe takes the cap or
/// its own most, whichever is less.
inline constexpr std::uint32_t speedMost{100'000};
/// reset --line --low: the longest hold a probe takes (a longer one it refuses as a bad request).
inline constexpr std::chrono::milliseconds lineLowMost{1000};
/// reset --line without --low: as long as a printer holds it (ProbeTransport::pulseResetPin).
inline constexpr std::chrono::milliseconds lineLowDefault{20};
/// status: between the two looks at the probe's counts that give its rates.
inline constexpr std::chrono::milliseconds ratesOver{250};

enum class Command : std::uint8_t {
    list,
    status,
    attach,
    halt,
    go,
    reset,
    flash,
    verify,
    erase,
    dump,
    read,
    write
};

/// A command line, taken apart.
struct Request {
    Command                                  command{};
    std::string                              host{};       // the probe on the network
    std::optional<std::string>               usbProbe{};   // on USB: "any" or its serial number
    std::string                              probe{};      // a search's: its name or serial number
    std::string                              device{};
    std::uint32_t                            speed{speedMost};
    std::string                              hexFile{};
    std::string                              mapFile{};
    std::string                              debugKeyFile{};
    std::vector<JLink::MemoryWrite>          preReset{};
    std::vector<AskAt>                       ask{};   // list: asked beside the group
    bool                                     ramImage{};
    bool                                     line{};
    std::optional<std::chrono::milliseconds> low{};   // reset --line: how long the line is held
    std::optional<ResetKind>                 overWires{};   // reset --debug_reset, --rescue
    bool                                     json{};
    std::optional<MemoryRange>               range{};     // read, dump, erase; nullopt: erase --all
    std::string                              file{};      // dump
    std::uint32_t                            address{};   // write
    std::vector<std::uint32_t>               words{};     // write
};

namespace Detail {

    /// A number as a command line has it: decimal, or hexadecimal behind "0x".
    inline std::optional<std::uint32_t> number(std::string_view text) {
        int base = 10;
        if(text.starts_with("0x") || text.starts_with("0X")) {
            text.remove_prefix(2);
            base = 16;
        }
        std::uint32_t     value{};
        auto const* const last  = std::to_address(text.end());
        auto const [end, error] = std::from_chars(std::to_address(text.begin()), last, value, base);
        if(text.empty() || error != std::errc{} || end != last) { return std::nullopt; }
        return value;
    }

    enum class Kind : std::uint8_t { value, flag };

    /// The options this program takes: each with one value, or alone.
    inline std::optional<Kind> kindOf(std::string_view option) {
        static constexpr std::array<std::string_view, 12> values{"--args_file",
                                                                 "--low",
                                                                 "--host",
                                                                 "--usb_probe",
                                                                 "--probe",
                                                                 "--backend",
                                                                 "--device",
                                                                 "--speed",
                                                                 "--hex_file",
                                                                 "--map_file",
                                                                 "--debug_key_file",
                                                                 "--pre_reset_command"};
        static constexpr std::array<std::string_view, 6>  flags{"--ram_image",
                                                                "--line",
                                                                "--debug_reset",
                                                                "--rescue",
                                                                "--all",
                                                                "--json"};
        if(std::ranges::contains(values, option) || option == "--ask") { return Kind::value; }
        if(std::ranges::contains(flags, option)) { return Kind::flag; }
        return std::nullopt;
    }

    struct Given {
        std::string option;
        std::string value;   // empty for a flag
    };

    /// The options of a <target>.printer_args that this program takes, in the file's order: an option it does not
    /// know is passed over with the lines behind it that are no option (its values).
    inline std::expected<std::vector<Given>,
                         std::string>
    fromFile(std::string const& path) {
        std::ifstream in{path};
        if(!in) { return std::unexpected{fmt::format("--args_file: cannot open {:?}", path)}; }
        std::vector<std::string> lines;
        for(std::string line; std::getline(in, line);) { lines.push_back(line); }
        auto const         beside = std::filesystem::path{path}.parent_path();
        std::vector<Given> out;
        for(std::size_t i = 0; i != lines.size(); ++i) {
            auto const& option = lines[i];
            auto const  kind   = kindOf(option);
            // what only a command line has: the file's own name, a list's question, an output's form
            if(!kind || option == "--args_file" || option == "--ask" || option == "--line"
               || option == "--debug_reset" || option == "--rescue" || option == "--low"
               || option == "--all" || option == "--json")
            {
                continue;
            }
            if(*kind == Kind::flag) {
                out.push_back(Given{.option = option, .value = {}});
                continue;
            }
            if(i + 1 == lines.size()) {
                return std::unexpected{fmt::format("{}: {} without its value", path, option)};
            }
            auto value = lines[++i];
            if((option == "--hex_file" || option == "--map_file" || option == "--debug_key_file")
               && std::filesystem::path{value}.is_relative())
            {
                value = (beside / value).string();
            }
            out.push_back(Given{.option = option, .value = std::move(value)});
        }
        return out;
    }

    inline bool isWhere(std::string_view option) {
        return option == "--host" || option == "--usb_probe" || option == "--probe"
            || option == "--backend";
    }

}   // namespace Detail

inline constexpr std::string_view usage{
  "uc_log_probe_tool <command> [options]\n"
  "  list [--ask ADDRESS[:PORT]]... [--json]   the probes on the network and on USB\n"
  "  status [--json]                           the probe itself\n"
  "  attach | halt | go                        the target looked at, its core halted, let run\n"
  "  reset [--line [--low MILLISECONDS] | --debug_reset | --rescue]\n"
  "                                            the target reset, and it runs\n"
  "  flash | verify                            --hex_file written, or compared with the flash\n"
  "  erase ADDRESS BYTES | erase --all         a range of the flash, or all of it\n"
  "  dump ADDRESS BYTES FILE                   memory into FILE.bin or FILE.hex\n"
  "  read ADDRESS BYTES | write ADDRESS WORD...\n"
  "which probe:  --usb_probe any|SERIAL | --host ADDRESS[:PORT] | --probe NAME|SERIAL\n"
  "which target: --device NAME [--speed KHZ] [--debug_key_file FILE] [--hex_file FILE]\n"
  "              [--pre_reset_command \"w4 ADDRESS VALUE\"]... [--map_file FILE --ram_image]\n"
  "both from a firmware tree: --args_file <target>.printer_args"};
/// Behind what is wrong with a command line.
inline constexpr std::string_view seeUsage{"uc_log_probe_tool --help: the command line"};

/// `args` (without the program's name) as a Request; else what is wrong with them.
inline std::expected<Request,
                     std::string>
parse(std::span<std::string const> args) {
    using Detail::Given;
    using Detail::Kind;
    if(args.empty()) { return std::unexpected{std::string{"no command"}}; }
    static constexpr std::array<std::pair<std::string_view, Command>, 12> commands{
      {{"list", Command::list},
       {"status", Command::status},
       {"attach", Command::attach},
       {"halt", Command::halt},
       {"go", Command::go},
       {"reset", Command::reset},
       {"flash", Command::flash},
       {"verify", Command::verify},
       {"erase", Command::erase},
       {"dump", Command::dump},
       {"read", Command::read},
       {"write", Command::write}}
    };
    auto const* const command = std::ranges::find(commands,
                                                  std::string_view{args[0]},
                                                  [](auto const& c) { return c.first; });
    if(command == commands.end()) {
        return std::unexpected{fmt::format("{:?} is no command", args[0])};
    }
    Request request{.command = command->second};

    std::vector<Given>         typed;
    std::vector<std::string>   positional;
    std::optional<std::string> argsFile;
    for(std::size_t i = 1; i != args.size(); ++i) {
        auto const& arg = args[i];
        if(!arg.starts_with("--")) {
            positional.push_back(arg);
            continue;
        }
        auto const kind = Detail::kindOf(arg);
        if(!kind) { return std::unexpected{fmt::format("{} is no option of this program", arg)}; }
        if(*kind == Kind::flag) {
            typed.push_back(Given{.option = arg, .value = {}});
            continue;
        }
        if(i + 1 == args.size()) { return std::unexpected{fmt::format("{} needs a value", arg)}; }
        if(arg == "--args_file") {
            argsFile = args[++i];
        } else {
            typed.push_back(Given{.option = arg, .value = args[++i]});
        }
    }

    std::vector<Given> filed;
    if(argsFile) {
        auto read = Detail::fromFile(*argsFile);
        if(!read) { return std::unexpected{read.error()}; }
        filed = std::move(*read);
    }
    auto const has = [](std::vector<Given> const& in, auto const& what) {
        return std::ranges::any_of(in, [&](Given const& g) { return what(g); });
    };
    auto const where = [](Given const& g) { return Detail::isWhere(g.option); };
    auto const probeBackend
      = [](Given const& g) { return g.option == "--backend" && g.value == "probe"; };
    // the file's way to a probe: only where the file's target is on one, and the command line names none
    bool const fileIsProbe = has(filed, probeBackend);
    if(has(typed, where) || !fileIsProbe) { std::erase_if(filed, where); }
    if(has(typed, [](Given const& g) { return g.option == "--pre_reset_command"; })) {
        std::erase_if(filed, [](Given const& g) { return g.option == "--pre_reset_command"; });
    }
    bool const needsProbe = request.command != Command::list;
    if(needsProbe && argsFile && !fileIsProbe && !has(typed, where)) {
        return std::unexpected{
          fmt::format("{} is a target on a J-Link (no `--backend probe` in it): say which Kvasir "
                      "probe - --usb_probe, --host, --probe, or `--backend probe` for the one a "
                      "search finds",
                      *argsFile)};
    }

    bool               wholeFlash{};
    std::vector<Given> all{std::move(filed)};
    all.insert(all.end(), typed.begin(), typed.end());
    for(auto const& [option, value] : all) {
        if(option == "--host") {
            request.host = value;
        } else if(option == "--usb_probe") {
            if(!value.empty() && value != "any" && !usb::serialOf(value)) {
                return std::unexpected{
                  fmt::format("--usb_probe is 'any' or a probe's serial number, eight hexadecimal "
                              "digits, not {:?}",
                              value)};
            }
            if(value.empty()) {
                request.usbProbe.reset();
            } else {
                request.usbProbe = value;
            }
        } else if(option == "--probe") {
            request.probe = value;
        } else if(option == "--backend") {
            if(value != "probe") {
                return std::unexpected{fmt::format(
                  "--backend {}: this program reaches a target through a Kvasir probe only",
                  value)};
            }
        } else if(option == "--device") {
            request.device = value;
        } else if(option == "--speed") {
            auto const speed = Detail::number(value);
            if(!speed || *speed == 0) {
                return std::unexpected{fmt::format("--speed {:?} is no clock in kHz", value)};
            }
            request.speed = *speed;
        } else if(option == "--hex_file") {
            request.hexFile = value;
        } else if(option == "--map_file") {
            request.mapFile = value;
        } else if(option == "--debug_key_file") {
            request.debugKeyFile = value;
        } else if(option == "--pre_reset_command") {
            try {
                request.preReset.push_back(JLink::parseCommand(value));
            } catch(std::exception const& e) { return std::unexpected{std::string{e.what()}}; }
        } else if(option == "--ask") {
            auto const at = hostAndPort(value);
            if(!at) {
                return std::unexpected{fmt::format("--ask {:?} is no address[:port]", value)};
            }
            request.ask.push_back(
              AskAt{.address = at->host, .port = at->port.value_or(slook::defaultPort)});
        } else if(option == "--ram_image") {
            request.ramImage = true;
        } else if(option == "--line") {
            request.line = true;
        } else if(option == "--debug_reset") {
            request.overWires = ResetKind::debug;
        } else if(option == "--rescue") {
            request.overWires = ResetKind::rescue;
        } else if(option == "--low") {
            auto const ms = Detail::number(value);
            if(!ms || *ms == 0 || std::chrono::milliseconds{*ms} > lineLowMost) {
                return std::unexpected{
                  fmt::format("--low {:?}: 1 to {} ms", value, lineLowMost.count())};
            }
            request.low = std::chrono::milliseconds{*ms};
        } else if(option == "--all") {
            wholeFlash = true;
        } else if(option == "--json") {
            request.json = true;
        }
    }
    if(wholeFlash && request.command != Command::erase) {
        return std::unexpected{fmt::format("{}: --all is erase's, the whole flash", args[0])};
    }

    auto const positionals = [&](std::size_t      least,
                                 std::size_t      most,
                                 std::string_view what) -> std::optional<std::string> {
        if(positional.size() >= least && positional.size() <= most) { return std::nullopt; }
        return positional.size() > most
               ? fmt::format("{}: {:?} is too much", args[0], positional[most])
               : fmt::format("{}: {}", args[0], what);
    };
    // ADDRESS and BYTES, the first two
    auto const range = [&]() -> std::expected<MemoryRange, std::string> {
        auto const address = Detail::number(positional[0]);
        auto const bytes   = Detail::number(positional[1]);
        if(!address || !bytes || *bytes == 0) {
            return std::unexpected{
              fmt::format("{}: ADDRESS and BYTES are numbers, BYTES not 0", args[0])};
        }
        MemoryRange const asked{.address = *address, .bytes = *bytes};
        if(asked.end() > std::uint64_t{1} << 32U) {
            return std::unexpected{
              fmt::format("{}: {} bytes from {:#010x} go beyond the last address",
                          args[0],
                          asked.bytes,
                          asked.address)};
        }
        return asked;
    };
    switch(request.command) {
    case Command::read:
    case Command::dump:
        {
            bool const        toFile = request.command == Command::dump;
            std::size_t const count  = toFile ? 3 : 2;
            if(auto wrong = positionals(count,
                                        count,
                                        toFile ? "ADDRESS, BYTES and FILE" : "ADDRESS and BYTES"))
            {
                return std::unexpected{*wrong};
            }
            auto const asked = range();
            if(!asked) { return std::unexpected{asked.error()}; }
            request.range = *asked;
            if(!toFile) { break; }
            request.file = positional[2];
            if(!dumpFormOf(request.file)) {
                return std::unexpected{
                  fmt::format("dump: {:?} is neither a .bin nor a .hex: the name says how the "
                              "memory is written",
                              request.file)};
            }
        }
        break;
    case Command::erase:
        {
            static constexpr std::string_view which{
              "which range? ADDRESS and BYTES (whole sectors of the flash), or --all for the whole "
              "flash"};
            std::size_t const count = wholeFlash ? 0 : 2;
            if(auto wrong = positionals(count, count, which)) { return std::unexpected{*wrong}; }
            if(wholeFlash) { break; }
            auto const asked = range();
            if(!asked) { return std::unexpected{asked.error()}; }
            request.range = *asked;
        }
        break;
    case Command::write:
        {
            if(auto wrong = positionals(2, positional.size() + 2, "ADDRESS and the words to write"))
            {
                return std::unexpected{*wrong};
            }
            auto const address = Detail::number(positional[0]);
            if(!address) {
                return std::unexpected{fmt::format("write: {:?} is no address", positional[0])};
            }
            request.address = *address;
            for(auto const& word : std::span{positional}.subspan(1)) {
                auto const value = Detail::number(word);
                if(!value) { return std::unexpected{fmt::format("write: {:?} is no word", word)}; }
                request.words.push_back(*value);
            }
        }
        break;
    case Command::list:
    case Command::status:
    case Command::attach:
    case Command::halt:
    case Command::go:
    case Command::reset:
    case Command::flash:
    case Command::verify:
        if(!positional.empty()) {
            return std::unexpected{fmt::format("{}: {:?} is too much", args[0], positional[0])};
        }
        break;
    }

    bool const target = request.command != Command::list && request.command != Command::status;
    if(target && request.device.empty()) {
        return std::unexpected{fmt::format(
          "{}: which chip? --device (the J-Link device name of the target, as a printer gets it), "
          "or --args_file",
          args[0])};
    }
    if(request.low && (request.command != Command::reset || !request.line || request.ramImage)) {
        return std::unexpected{
          fmt::format("{}: --low needs --line (a reset of a flash image)", args[0])};
    }
    if(request.overWires && (request.command != Command::reset || request.line || request.ramImage))
    {
        return std::unexpected{fmt::format(
          "{}: --debug_reset and --rescue are a reset's of a flash image, in place of --line",
          args[0])};
    }
    bool const loads = request.command == Command::flash
                    || (request.command == Command::reset && request.ramImage);
    if((loads || request.command == Command::verify) && request.hexFile.empty()) {
        return std::unexpected{fmt::format("{}: --hex_file, the image", args[0])};
    }
    if(request.command == Command::verify && request.ramImage) {
        return std::unexpected{std::string{"verify: a RAM image is not in the flash"}};
    }
    if(loads && request.ramImage && request.mapFile.empty()) {
        return std::unexpected{
          fmt::format("{}: --map_file, where a RAM image's vector table is taken from", args[0])};
    }
    return request;
}

namespace Detail {

    /// `text` as a JSON string.
    inline std::string quoted(std::string_view text) {
        std::string out{"\""};
        for(char const c : text) {
            if(c == '"' || c == '\\') {
                out += '\\';
                out += c;
            } else if(static_cast<unsigned char>(c) < 0x20) {
                out
                  += fmt::format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(c)));
            } else {
                out += c;
            }
        }
        out += '"';
        return out;
    }

    inline std::string seconds(ProbeTime uptime) {
        return fmt::format("{} s",
                           std::chrono::duration_cast<std::chrono::seconds>(uptime).count());
    }

}   // namespace Detail

/// The program: `args` are its arguments without its name, `say` gets every line of its result, `sayError` every line
/// about what went wrong. Returns its exit code.
template<typename Connector>
Exit run(std::span<std::string const>                 args,
         std::function<void(std::string_view)> const& say,
         std::function<void(std::string_view)> const& sayError) {
    using Transport = BasicProbeTransport<Connector>;
    using Clock     = uc_log::printer::Clock;
    namespace si    = mp_units::si;

    if(args.size() == 1 && args[0] == "--help") {
        say(usage);
        return Exit::done;
    }
    auto const parsed = parse(args);
    if(!parsed) {
        sayError(parsed.error());
        sayError(seeUsage);
        return Exit::usage;
    }
    auto const& request = *parsed;

    typename Transport::Connection connection{};
    connection.client       = std::string{clientName};
    connection.debugKeyFile = request.debugKeyFile;
    if(request.usbProbe) {
        connection.onUsb = true;
        connection.probe = *request.usbProbe == "any" ? std::string{} : *request.usbProbe;
    } else {
        connection.host  = request.host;
        connection.probe = request.probe;
    }

    if(request.command == Command::list) {
        auto const  found = Transport::search(request.ask);
        std::string json;
        for(auto const& f : found) {
            auto const info = f.info.value_or(discovery::ProbeInfo{});
            if(request.json) {
                json += fmt::format(
                  "{}{{\"on\":\"net\",\"serial\":\"{}\",\"name\":{},\"address\":{},"
                  "\"control_port\":{},\"stream_port\":{},\"page_port\":{},\"sessions\":{},"
                  "\"build\":{},\"same_protocol\":{}}}",
                  json.empty() ? "" : ",",
                  f.serialText(),
                  Detail::quoted(f.name),
                  Detail::quoted(f.address),
                  f.controlPort,
                  info.streamPort,
                  info.pagePort,
                  info.sessions,
                  Detail::quoted(info.build.view()),
                  !f.otherSchema());
            } else if(!f.info) {
                say(fmt::format(
                  "net {} at {} (control {}) - another version of the probe protocol than this "
                  "program's, its serial number and build not known",
                  f.name,
                  f.address,
                  f.controlPort));
            } else {
                say(fmt::format("net {} {} at {} (control {}, stream {}): {} session{}, {}{}",
                                f.serialText(),
                                f.name,
                                f.address,
                                f.controlPort,
                                info.streamPort,
                                info.sessions,
                                info.sessions == 1 ? "" : "s",
                                info.build.view(),
                                f.otherSchema()
                                  ? " - another version of the probe protocol than this program's"
                                  : ""));
            }
        }
        std::size_t onUsb{};
        if constexpr(requires { Connector::usbProbes(); }) {
            for(auto const& p : Connector::usbProbes()) {
                ++onUsb;
                if(request.json) {
                    json += fmt::format(
                      "{}{{\"on\":\"usb\",\"serial\":\"{:08X}\",\"where\":{},"
                      "\"product\":{}}}",
                      json.empty() ? "" : ",",
                      p.serial,
                      Detail::quoted(p.where),
                      Detail::quoted(p.product));
                } else {
                    say(fmt::format("usb {:08X} {} at {}", p.serial, p.product, p.where));
                }
            }
        }
        if(request.json) {
            say(fmt::format("{{\"probes\":[{}]}}", json));
        } else if(found.empty() && onUsb == 0) {
            say("no Kvasir probe answered on the network, none on USB");
        }
        return Exit::done;
    }

    if(request.command == Command::status) {
        try {
            auto       client = Transport::connectProbe(connection);
            auto const start  = client.welcome().start;
            auto const before = client.call(HostWire::Health{});
            Clock::sleep_for(ratesOver);
            auto const health = client.call(HostWire::Health{});
            auto const status = client.call(HostWire::Status{});
            auto const speed  = status.speed.numerical_value_in(si::kilo<si::hertz>);
            if(request.json) {
                say(fmt::format(
                  "{{\"serial\":\"{:08X}\",\"build\":{},\"schema\":\"{:#018x}\","
                  "\"uptime_s\":{},\"sessions\":{},\"attached\":{},\"dpidr\":\"{:#010x}\","
                  "\"swclk_khz\":{},{}}}",
                  status.serial,
                  Detail::quoted(status.build),
                  schemaHash,   // the probe's too: one of another schema answers no Status
                  std::chrono::duration_cast<std::chrono::seconds>(status.uptime).count(),
                  status.sessions,
                  status.attached,
                  status.dpidr,
                  speed,
                  selfJson(start, status.counters, health, before)));
            } else {
                say(fmt::format(
                  "Kvasir probe {:08X} ({}): up {}, {} session{} (this one counted), {}",
                  status.serial,
                  std::string_view{status.build},
                  Detail::seconds(status.uptime),
                  status.sessions,
                  status.sessions == 1 ? "" : "s",
                  status.attached ? fmt::format("a target attached (DPIDR {:#010x}, SWCLK {} kHz)",
                                                status.dpidr,
                                                speed)
                                  : std::string{"no target attached"}));
                say(fmt::format("  its run began after {}", startText(start)));
                for(auto const& line : healthLines(health, before)) { say("  " + line); }
                say("  " + countersText(status.counters));
            }
            return Exit::done;
        } catch(LinkError const& e) {
            sayError(e.what());
            return Exit::noProbe;
        } catch(std::exception const& e) {
            sayError(e.what());
            return Exit::failed;
        }
    }

    // a RAM image's start: from the files, before anything is asked of a probe
    std::optional<JLink::RamImageStart> ramStart;
    bool const loads = request.command == Command::flash || request.command == Command::reset;
    if(request.ramImage && loads) {
        auto const start
          = uc_log::printer::ramImageStart(uc_log::printer::MapSnapshot::load(request.mapFile),
                                           request.hexFile);
        if(!start) {
            sayError(start.error());
            return Exit::failed;
        }
        ramStart = *start;
    }

    // the target, attached: a transport - one a try of a download, since a connection that failed is dead
    auto const attached = [&]() {
        auto transport
          = std::make_unique<Transport>(request.device, request.speed, connection, say, sayError);
        transport->setPreResetCommands(request.preReset);
        return transport;
    };
    // a reset of the whole chip attaches nothing: it is what frees a target no attach gets through to
    if(request.command == Command::reset && (request.line || request.overWires) && !ramStart) {
        try {
            auto const kind = request.overWires.value_or(ResetKind::line);
            Transport::resetChip(connection, kind, request.low.value_or(lineLowDefault));
            say(kind == ResetKind::line    ? "target reset through its reset line"
                : kind == ResetKind::debug ? "target reset over the debug wires"
                                           : "target reset into its boot ROM (rescue): it stays "
                                             "there until it is flashed or reset");
            return Exit::done;
        } catch(LinkError const& e) {
            sayError(e.what());
            return Exit::noProbe;
        } catch(std::exception const& e) {
            sayError(e.what());
            return Exit::failed;
        }
    }
    std::unique_ptr<Transport> transport;
    try {
        transport = attached();
    } catch(LinkError const& e) {
        sayError(e.what());
        return Exit::noProbe;
    } catch(std::exception const& e) {
        sayError(e.what());
        return Exit::failed;
    }

    try {
        switch(request.command) {
        case Command::attach:
            say(transport->isHalted() ? "the core is halted" : "the core runs");
            break;
        case Command::halt:
            transport->halt();
            say(fmt::format("the core is halted at {:#010x}",
                            transport->readRegister(Transport::CoreRegister::pc)));
            break;
        case Command::go:
            transport->go();
            say("the core runs");
            break;
        case Command::reset:
            if(ramStart) {
                if(request.line) { transport->setResetType(2); }
                transport->flashRamImage(request.hexFile, *ramStart);
            } else {
                transport->resetTarget();
                say("target reset");
            }
            break;
        case Command::flash:
            for(unsigned attempt = 1;; ++attempt) {
                try {
                    if(!transport) { transport = attached(); }
                    if(ramStart) {
                        // no reset behind it: that would boot the flash, not the image
                        transport->flashRamImage(request.hexFile, *ramStart);
                    } else {
                        transport->resetTarget();
                        transport->flash(request.hexFile);
                        transport->resetTarget();
                        say("target reset: the image runs");
                    }
                    break;
                } catch(std::exception const& e) {
                    if(attempt == flashAttempts) { throw; }
                    sayError(fmt::format("download attempt {} of {} failed: {}",
                                         attempt,
                                         flashAttempts,
                                         e.what()));
                    // the chip boots once more before the next one; a connection that failed is not used again
                    try {
                        if(!ramStart && transport) {
                            transport->resetTarget();
                            transport->go();
                        }
                    } catch(std::exception const&) { transport.reset(); }
                    Clock::sleep_for(retryBootTime);
                }
            }
            break;
        case Command::verify:
            {
                auto const image = readImage(request.hexFile);
                if(!image) { throw std::runtime_error{image.error()}; }
                transport->resetTarget();
                auto const compared
                  = compareFlash(transport->client(), transport->beginFlashing(), *image);
                if(!compared) {
                    throw std::runtime_error{
                      fmt::format("{} not compared: {}", request.hexFile, compared.error())};
                }
                if(compared->differing != 0) {
                    throw std::runtime_error{fmt::format(
                      "the flash does not hold {}: {} of its {} sectors differ, between {:#010x} "
                      "and {:#010x}",
                      request.hexFile,
                      compared->differing,
                      compared->sectors,
                      compared->first,
                      compared->end)};
                }
                say(
                  fmt::format("the flash holds {}: {} sectors, by the target's SHA-256; the target "
                              "started again",
                              request.hexFile,
                              compared->sectors));
            }
            break;
        case Command::erase:
            {
                transport->resetTarget();
                auto const begun = transport->beginFlashing();
                auto const range = eraseRange(begun, request.range);
                if(!range) {
                    endFlashing(transport->client(), begun);
                    // the flashing it takes to ask the probe reset the target
                    throw std::runtime_error{
                      fmt::format("nothing erased, the target started again: {}", range.error())};
                }
                auto const outcome = eraseFlash(transport->client(), begun, *range);
                if(outcome.failure) {
                    throw std::runtime_error{fmt::format("erasing: {}", *outcome.failure)};
                }
                transport->resetTarget();
                say(
                  fmt::format("the flash is blank from {:#010x} to {:#010x}: {} of {} sectors "
                              "erased; target reset",
                              range->address,
                              range->end(),
                              outcome.ended.value_or(HostWire::FlashEnded{}).programmed,
                              range->bytes / begun.sector));
            }
            break;
        case Command::dump:
            {
                auto const             range  = request.range.value_or(MemoryRange{});
                auto const             target = targetOf(request.device);
                std::vector<std::byte> data(range.bytes);
                transport->readMemory(target ? dumpReadsAt(target->chip, range) : range.address,
                                      data);
                if(auto const written = writeDump(request.file, range.address, data); !written) {
                    throw std::runtime_error{written.error()};
                }
                say(fmt::format("{} bytes from {:#010x} written to {}",
                                range.bytes,
                                range.address,
                                request.file));
            }
            break;
        case Command::read:
            {
                auto const             range = request.range.value_or(MemoryRange{});
                std::vector<std::byte> data(range.bytes);
                transport->readMemory(range.address, data);
                for(std::size_t at = 0; at < data.size(); at += 16) {
                    std::string line
                      = fmt::format("{:#010x}:", range.address + static_cast<std::uint32_t>(at));
                    for(auto const b :
                        std::span{data}.subspan(at, std::min<std::size_t>(16, data.size() - at)))
                    {
                        line += fmt::format(" {:02x}", std::to_integer<unsigned>(b));
                    }
                    say(line);
                }
            }
            break;
        case Command::write:
            for(std::size_t i = 0; i != request.words.size(); ++i) {
                transport->writeWord(request.address + static_cast<std::uint32_t>(4 * i),
                                     request.words[i]);
            }
            say(fmt::format("{} word{} written from {:#010x}",
                            request.words.size(),
                            request.words.size() == 1 ? "" : "s",
                            request.address));
            break;
        case Command::list:
        case Command::status: break;
        }
    } catch(std::exception const& e) {
        sayError(e.what());
        return Exit::failed;
    }
    return Exit::done;
}

}   // namespace uc_log::probe::tool
