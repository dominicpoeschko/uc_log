// uc_log_probe_tool's work (uc_log/probe/ProbeTool.hpp) against the fake probe (support/FakeProbe.hpp): the command
// line and a <target>.printer_args taken apart, and each command as what the probe is asked - the status, an attach
// that changes nothing, the core halted and let run, the resets, a download with its tries, an image compared with the
// flash, a range of the flash erased, memory dumped into a file, a RAM image, memory read and written, a search's list -
// with the exit codes a build's flash_<target> and kvasir_bench go by. Every wait is on the printer's virtual clock.
#include "support/Check.hpp"
#include "support/FakeProbe.hpp"
#include "support/HexFile.hpp"
#include "support/SearchedProbe.hpp"
#include "uc_log/printer/Clock.hpp"
#include "uc_log/printer/HexImage.hpp"
#include "uc_log/printer/Le32.hpp"
#include "uc_log/probe/Discovery.hpp"
#include "uc_log/probe/Finder.hpp"
#include "uc_log/probe/ProbeTool.hpp"
#include "uc_log/probe/UsbPort.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace {

using namespace uc_log::probe;
using tool::Exit;
using uc_log::printer::Clock;
using uc_log::test::countingBytes;
using uc_log::test::HexFile;
using uc_log::test::HexPiece;
using uc_log_test_probe::FakeProbe;

constexpr std::uint32_t ram         = 0x2000'0000;
constexpr std::uint32_t flashAt     = 0x1000'0000;
constexpr std::uint32_t flashBytes  = 0x1'0000;
constexpr std::uint32_t sectorBytes = 0x1000;

// what the connector below reaches, and what it was asked: a bench's
struct Reached {
    FakeProbe*                probe{};
    std::string               host{};
    std::uint16_t             controlPortAsked{};
    std::string               usbAsked{};
    bool                      usbOpened{};
    std::vector<FoundProbe>   answering{};   // the probes that answer a search
    std::vector<AskAt>        asked{};       // where a search asked
    std::vector<UsbProbeInfo> onUsb{};
};

// the fake probe at any address, the probes of a search, the ones on USB
struct FakeConnector {
    static inline Reached* at = nullptr;

    static std::unique_ptr<Channel> control(std::string const& h,
                                            std::uint16_t      port) {
        at->host             = h;
        at->controlPortAsked = port;
        return at->probe->control();
    }

    struct Datagrams final : DatagramPort {
        std::vector<std::vector<std::byte>> queue{};
        std::size_t                         taken{};

        void send(AskAt const&               to,
                  std::span<std::byte const> bytes) override {
            at->asked.push_back(to);
            if(!queue.empty()) { return; }
            for(auto const& f : at->answering) {
                queue.push_back(
                  uc_log_test_probe::answerOf(uc_log_test_probe::serviceOf(f), bytes));
            }
        }

        std::optional<Datagram> receive(std::span<std::byte> into,
                                        Clock::time_point    deadline) override {
            if(taken == queue.size()) {
                Clock::sleep_until(deadline);
                return std::nullopt;
            }
            auto const& bytes = queue[taken];
            std::ranges::copy(bytes, into.begin());
            return Datagram{.from = at->answering[taken++].address, .size = bytes.size()};
        }
    };

    static std::unique_ptr<DatagramPort> datagrams() { return std::make_unique<Datagrams>(); }

    static std::vector<AskAt> searchAt() { return {AskAt{}}; }

    static UsbChannels usb(std::string const& named) {
        at->usbAsked  = named;
        at->usbOpened = true;
        return UsbChannels{.control = at->probe->control(), .stream = at->probe->stream()};
    }

    static std::vector<UsbProbeInfo> usbProbes() { return at->onUsb; }
};

FoundProbe found(std::string_view address,
                 std::uint32_t    serial,
                 std::string_view name,
                 std::uint64_t    hash = schemaHash) {
    return FoundProbe{
      .address     = std::string{address},
      .name        = std::string{name},
      .controlPort = 15373,
      .info        = discovery::ProbeInfo{.schemaHash = hash,
                                 .serial     = serial,
                                 .streamPort = 15374,
                                 .pagePort   = 80,
                                 .sessions   = 1,
                                 .build      = Text<discovery::buildBytes>::of("fake build")}
    };
}

struct Bench {
    FakeProbe                probe{};
    std::vector<std::string> said{};
    std::vector<std::string> errors{};

    Reached reached{.probe = &probe};

    Bench() {
        probe.addRegion(ram, 0x8000);
        probe.addFlash(flashAt, flashBytes, sectorBytes);
        FakeConnector::at = &reached;
    }

    Exit run(std::initializer_list<std::string_view> args) {
        return runAll(std::vector<std::string>{args.begin(), args.end()});
    }

    Exit runAll(std::vector<std::string> const& args) {
        said.clear();
        errors.clear();
        return tool::run<FakeConnector>(
          args,
          [this](std::string_view m) { said.emplace_back(m); },
          [this](std::string_view m) { errors.emplace_back(m); });
    }

    [[nodiscard]] bool saidAny(std::string_view needle) const {
        return std::ranges::any_of(said, [&](auto const& m) { return m.contains(needle); });
    }

    [[nodiscard]] bool erred(std::string_view needle) const {
        return std::ranges::any_of(errors, [&](auto const& m) { return m.contains(needle); });
    }
};

// a text file in the temporary directory, removed with the object
class TextFile {
public:
    TextFile(std::string_view name,
             std::string_view text)
      : path_{std::filesystem::temp_directory_path()
              / fmt::format("uc_log_probe_tool_{}_{}",
                            ::getpid(),
                            name)} {
        std::ofstream{path_} << text;
    }

    ~TextFile() {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
    }

    TextFile(TextFile const&)            = delete;
    TextFile& operator=(TextFile const&) = delete;

    [[nodiscard]] std::string path() const { return path_.string(); }

    [[nodiscard]] std::string directory() const { return path_.parent_path().string(); }

private:
    std::filesystem::path path_;
};

std::expected<tool::Request,
              std::string>
parsed(std::initializer_list<std::string_view> args) {
    std::vector<std::string> const owned{args.begin(), args.end()};
    return tool::parse(owned);
}

void commandLine() {
    Bench bench;
    for(auto const& [args, why] :
        std::initializer_list<std::pair<std::initializer_list<std::string_view>, std::string_view>>{
          {                                                                              {},"no command"                                                                                            },
          {                                                                        {"wipe"},           "is no command"},
          {                                           {"erase", "--device", "RP2350_M33_0"},            "which range?"},
          {                             {"erase", "--device", "RP2350_M33_0", "0x10000000"},            "which range?"},
          {          {"erase", "--device", "RP2350_M33_0", "--all", "0x10000000", "0x1000"},             "is too much"},
          {                        {"erase", "--device", "RP2350_M33_0", "0x10000000", "0"},             "BYTES not 0"},
          {                                               {"erase", "0x10000000", "0x1000"},              "which chip"},
          {                                   {"halt", "--device", "RP2350_M33_0", "--all"},        "--all is erase's"},
          {                                          {"verify", "--device", "RP2350_M33_0"},              "--hex_file"},
          {    {"verify", "--device", "RP2350_M33_0", "--hex_file", "x.hex", "--ram_image"},
           "a RAM image is not in the flash"                                                                          },
          {                        {"dump", "--device", "RP2350_M33_0", "0x10000000", "16"}, "ADDRESS, BYTES and FILE"},
          {               {"dump", "--device", "RP2350_M33_0", "0x10000000", "16", "x.elf"},
           "neither a .bin nor a .hex"                                                                                },
          {               {"dump", "--device", "RP2350_M33_0", "0xFFFFFFF0", "17", "x.bin"},
           "beyond the last address"                                                                                  },
          {                          {"attach", "--device", "RP2350_M33_0", "--frobnicate"},            "is no option"},
          {                                                          {"attach", "--device"},           "needs a value"},
          {                                                                      {"attach"},              "which chip"},
          {                                 {"attach", "--device", "RP2350_M33_0", "extra"},             "is too much"},
          {                                           {"flash", "--device", "RP2350_M33_0"},              "--hex_file"},
          {     {"flash", "--device", "RP2350_M33_0", "--hex_file", "x.hex", "--ram_image"},
           "--map_file"                                                                                               },
          {                        {"reset", "--device", "RP2350_M33_0", "--speed", "fast"},                "no clock"},
          {                    {"reset", "--device", "RP2350_M33_0", "--usb_probe", "1234"},       "eight hexadecimal"},
          {                     {"reset", "--device", "RP2350_M33_0", "--backend", "jlink"},       "Kvasir probe only"},
          {            {"reset", "--device", "RP2350_M33_0", "--pre_reset_command", "halt"},                      "w4"},
          {                              {"read", "--device", "RP2350_M33_0", "0x20000000"},       "ADDRESS and BYTES"},
          {                         {"read", "--device", "RP2350_M33_0", "0x20000000", "0"},             "BYTES not 0"},
          {                    {"read", "--device", "RP2350_M33_0", "0x20000000", "4", "5"},             "is too much"},
          {                             {"write", "--device", "RP2350_M33_0", "0x20000000"},      "the words to write"},
          {                     {"write", "--device", "RP2350_M33_0", "0x20000000", "many"},              "is no word"},
          {                                                          {"list", "--ask", ":"},              "no address"},
          {                           {"reset", "--device", "RP2350_M33_0", "--low", "100"},      "--low needs --line"},
          {                {"reset", "--device", "RP2350_M33_0", "--line", "--low", "1001"},            "1 to 1000 ms"},
          {                     {"reset", "--device", "RP2350_M33_0", "--line", "--rescue"},      "in place of --line"},
          {                         {"attach", "--device", "RP2350_M33_0", "--debug_reset"},      "in place of --line"},
          {                   {"reset", "--device", "RP2350_M33_0", "--line", "--low", "0"},            "1 to 1000 ms"},
          {{"flash", "--device", "RP2350_M33_0", "--hex_file", "x", "--line", "--low", "5"},
           "--low needs --line"                                                                                       }
    })
    {
        auto const exit = bench.run(args);
        CHECKF(exit == Exit::usage && bench.erred(why),
               "a wrong command line (%.*s): exit 2 and why",
               static_cast<int>(why.size()),
               why.data());
    }
    CHECK(bench.probe.clients.empty() && bench.reached.asked.empty(),
          "and no probe was asked anything");
    CHECK(bench.errors.size() == 2 && bench.erred("uc_log_probe_tool --help"),
          "one line says what is wrong, one where the command line is told");
    CHECK(bench.run({"--help"}) == Exit::done && bench.saidAny("erase ADDRESS BYTES | erase --all")
            && bench.errors.empty(),
          "--help: the command line, exit 0");

    auto const request = parsed({"write",
                                 "0x20000010",
                                 "0x11",
                                 "34",
                                 "--device",
                                 "RP2350_M33_1",
                                 "--host",
                                 "192.0.2.7:4100",
                                 "--speed",
                                 "4000",
                                 "--pre_reset_command",
                                 "w4 0x4001A004 0x01000000",
                                 "--debug_key_file",
                                 "key.txt"});
    CHECK(request.has_value(), "a whole command line");
    if(request) {
        CHECK(request->command == tool::Command::write && request->address == 0x2000'0010
                && request->words == (std::vector<std::uint32_t>{0x11, 34}),
              "the command and what stands without an option, hexadecimal or decimal");
        CHECK(request->device == "RP2350_M33_1" && request->host == "192.0.2.7:4100"
                && request->speed == 4000 && request->debugKeyFile == "key.txt"
                && request->preReset
                     == (std::vector{
                       JLink::MemoryWrite{.address = 0x4001'A004, .value = 0x0100'0000}
        }),
              "the options, wherever they stand");
    }
    auto const plain = parsed({"attach", "--device", "RP2350_M33_0"});
    CHECK(plain && plain->speed == tool::speedMost && plain->host.empty() && !plain->usbProbe
            && plain->probe.empty(),
          "no speed: more than a probe has; no way given: the probe a search finds");
}

void argsFile() {
    // what a firmware tree writes for a target on a probe: a printer's options, of which the tool knows some
    TextFile const onProbe{
      "probe.printer_args",
      "--device\nRP2350_M33_0\n--speed\n100000\n--map_file\nblink.map\n--hex_file\n"
      "blink_flash.hex\n--string_constants_file\nblink_string_constants.json\n"
      "--backend\nprobe\n--usb_probe\nany\n--debug_key_file\n/keys/chip.txt\n"
      "--pre_reset_command\nw4 0x4001A004 0x01000000\n--pre_reset_command\n"
      "w4 0x4001B004 0x01000000\n--flash_uncached_offset\n0x04000000\n"
      "--stall_recovery\nw4 0x400d801c 0x00000000\n--ram_image\n--rtt_via_printer\n"};
    auto const request = parsed({"flash", "--args_file", onProbe.path()});
    CHECK(request.has_value(), "a probe target's printer arguments: taken");
    if(request) {
        CHECK(request->device == "RP2350_M33_0" && request->speed == 100'000 && request->ramImage,
              "the chip, the speed, a flag");
        CHECK(request->usbProbe == "any" && request->host.empty(), "the probe: the one on USB");
        CHECK(request->hexFile == onProbe.directory() + "/blink_flash.hex"
                && request->mapFile == onProbe.directory() + "/blink.map"
                && request->debugKeyFile == "/keys/chip.txt",
              "a file without a directory is beside the arguments file, one with its own stays");
        CHECK(request->preReset.size() == 2 && request->preReset[1].address == 0x4001'B004,
              "the pre-reset writes in their order - and not the stall recovery's, an option that "
              "is not "
              "the tool's");
    }
    auto const typed = parsed({"reset",
                               "--args_file",
                               onProbe.path(),
                               "--host",
                               "192.0.2.7",
                               "--pre_reset_command",
                               "w4 0x10 0x1",
                               "--speed",
                               "1000"});
    CHECK(typed && typed->host == "192.0.2.7" && !typed->usbProbe && typed->speed == 1000
            && typed->preReset.size() == 1 && typed->preReset[0].address == 0x10,
          "what the command line says goes before the file: its probe, its speed, its pre-reset "
          "writes");

    // a target on a J-Link: its --probe is the J-Link's
    TextFile const onJlink{
      "jlink.printer_args",
      "--device\nRP2350_M33_0\n--speed\n100000\n--map_file\nblink.map\n--hex_file\n"
      "blink_flash.hex\n--probe\nsome J-Link\n"};
    auto const refused = parsed({"flash", "--args_file", onJlink.path()});
    CHECK(
      !refused && refused.error().contains("is a target on a J-Link"),
      "a J-Link target's arguments and no probe named: refused, never the probe a search finds");
    auto const named = parsed({"flash", "--args_file", onJlink.path(), "--usb_probe", "00C0FFEE"});
    CHECK(named && named->usbProbe == "00C0FFEE" && named->probe.empty()
            && named->device == "RP2350_M33_0",
          "with a probe named: that one, the J-Link's name left out, the target from the file");
    auto const searched = parsed({"flash", "--args_file", onJlink.path(), "--backend", "probe"});
    CHECK(searched && searched->probe.empty() && searched->host.empty() && !searched->usbProbe,
          "`--backend probe` on the command line: the probe a search finds");
    auto const listed = parsed({"list", "--args_file", onJlink.path()});
    CHECK(listed.has_value(), "a list needs no probe named");

    CHECK(!parsed({"flash", "--args_file", onProbe.directory() + "/uc_log_none.printer_args"}),
          "a file that is not there: said");
    TextFile const cut{"cut.printer_args", "--backend\nprobe\n--device\n"};
    CHECK(!parsed({"attach", "--args_file", cut.path()}), "a file that ends in an option: said");
}

void status() {
    Bench bench;
    CHECK(bench.run({"status", "--host", "192.0.2.7"}) == Exit::done, "status: done");
    CHECK(bench.reached.host == "192.0.2.7" && bench.reached.controlPortAsked == controlPort,
          "the probe at the address given, on a probe's control port");
    CHECK(bench.probe.clients == std::vector<std::string>{"uc_log_probe_tool"},
          "it says who it is");
    CHECK(bench.probe.attaches == 0 && bench.probe.statusRequests == 1,
          "no target attached for it: the probe alone is asked");
    CHECKF(!bench.said.empty()
             && bench.said[0]
                  == "Kvasir probe 00C0FFEE (fake build): up 0 s, 1 session (this one counted), no "
                     "target attached",
           "the first line: which probe, how long it runs, its sessions, its target (%s)",
           bench.said.empty() ? "" : bench.said[0].c_str());
    CHECK(bench.probe.healthRequests == 2,
          "its health asked twice: the rates are of the time between");
    CHECK(bench.said.size() == 6, "and how it does");
    CHECK(bench.saidAny("  its run began after a restart it was asked for"), "why it runs");
    CHECK(bench.saidAny("  loops: 50000 turns/s, the network's 20000 turns/s, 0 looks/s"),
          "how fast its loops turn");
    CHECK(bench.saidAny("  debug wires' driver: 0 bursts timed out")
            && bench.saidAny("SWCLK slowed 0 times"),
          "what went wrong on the wires");
    bench.probe.runStart = {.by       = StartedBy::watchdog,
                            .before   = RunEnded::panic,
                            .failures = 1,
                            .core     = 0,
                            .pc       = 0x1000'1234,
                            .code     = 7,
                            .part     = {},
                            .lasted   = {}};
    CHECK(bench.run({"status", "--host", "192.0.2.7"}) == Exit::done
            && bench.saidAny("its run began after a panic in its own firmware (cause 0x00000007 at "
                             "pc 0x10001234 on core 0), started again by its watchdog"),
          "a probe whose firmware panicked: said");

    Client other{bench.probe.control(), "other"};
    other.call(HostWire::Attach{.chip     = Chip::rp2350,
                                .core     = 0,
                                .speedCap = 1000 * mp_units::si::kilo<mp_units::si::hertz>});
    // the fake probe counts every session it ever had: the two status' before, the other client's, this one
    CHECK(bench.run({"status", "--host", "192.0.2.7", "--json"}) == Exit::done, "as JSON: done");
    CHECKF(
      bench.said.size() == 1
        && bench.said[0]
             == R"({"serial":"00C0FFEE","build":"fake build","schema":")"
                  + fmt::format("{:#018x}", schemaHash)
                  + R"(","uptime_s":0,"sessions":4,"attached":true,"dpidr":"0x4c013477",)"
                    R"("swclk_khz":1000,)"
                    R"("started_by":"watchdog","run_before":"panic","failures":1,"failed_core":0,)"
                    R"("failed_pc":"0x10001234","failed_code":"0x00000007","failed_part":"",)"
                    R"("turns_per_s":50000,"net_turns_per_s":20000,"looks_per_s":0,"held_back":0,)"
                    R"("untold":0,"bursts_timed_out":0,"samples_lost":0,"dma_stuck":0,)"
                    R"("slower_steps":0,"stacks":[]})",
      "one object: the wire's schema, another client's session counted, the target it attached, "
      "how it does "
      "(%s)",
      bench.said.empty() ? "" : bench.said[0].c_str());

    CHECK(bench.run({"status", "--usb_probe", "00C0FFEE"}) == Exit::done && bench.reached.usbOpened
            && bench.reached.usbAsked == "00C0FFEE",
          "on USB: the probe of that serial number");
    bench.reached.usbOpened = false;
    CHECK(bench.run({"status", "--usb_probe", "any"}) == Exit::done && bench.reached.usbOpened
            && bench.reached.usbAsked.empty(),
          "on USB, any: the one there is");
}

void noProbe() {
    Bench bench;
    bench.probe.gone = true;
    CHECK(bench.run({"status", "--host", "192.0.2.7"}) == Exit::noProbe && !bench.errors.empty(),
          "nothing answers: exit 3, and why");
    CHECK(bench.run({"attach", "--host", "192.0.2.7", "--device", "RP2350_M33_0"}) == Exit::noProbe,
          "the same for a command on the target");
    bench.probe.gone      = false;
    bench.probe.notAProbe = true;
    CHECK(bench.run({"reset", "--host", "192.0.2.7", "--device", "RP2350_M33_0"}) == Exit::noProbe
            && bench.erred("not a Kvasir probe"),
          "what answers is no probe: exit 3");
    bench.probe.notAProbe = false;

    // a probe of another schema: which one, and the one command that updates it
    bench.probe.hash = schemaHash ^ 1U;
    CHECK(
      bench.run({"flash", "--host", "192.0.2.7", "--device", "RP2350_M33_0", "--hex_file", "x.hex"})
        == Exit::noProbe,
      "a probe of another protocol: exit 3");
    CHECK(bench.erred("update the probe's firmware or this program")
            && bench.erred("`just update host:192.0.2.7`"),
          "the error names the probe as its update takes it");
    CHECK(bench.run({"status", "--host", "192.0.2.7:4100"}) == Exit::noProbe
            && bench.erred("`just update host:192.0.2.7:4100`"),
          "a probe on another port: with it");
    CHECK(bench.run({"status", "--host", "[2001:db8::7]:4100"}) == Exit::noProbe
            && bench.erred("`just update host:[2001:db8::7]:4100`"),
          "an IPv6 address with a port: in brackets");
    CHECK(bench.run({"status", "--usb_probe", "any"}) == Exit::noProbe
            && bench.erred("`just update usb`"),
          "the one on USB");
    CHECK(bench.run({"status", "--usb_probe", "00C0FFEE"}) == Exit::noProbe
            && bench.erred("`just update usb:00C0FFEE`"),
          "one on USB by its serial number");
    bench.probe.hash = schemaHash;

    // a search that finds none, and one that finds two
    CHECK(bench.run({"status"}) == Exit::noProbe && bench.erred("no Kvasir probe answered"),
          "no way given and no probe answers a search: exit 3");
    bench.reached.answering
      = {found("192.0.2.21", 0x5100'0001, "probe-a"), found("192.0.2.22", 0x5100'0002, "probe-b")};
    CHECK(bench.run({"status"}) == Exit::noProbe && bench.erred("2 Kvasir probes answered"),
          "two answer and none is named: exit 3, with their names");
    CHECK(bench.run({"status", "--probe", "probe-b"}) == Exit::done
            && bench.reached.host == "192.0.2.22",
          "named: that one, where its answer came from");

    // the probe reached, the target not: exit 1
    bench.probe.attachFails = Failure::noAnswer;
    CHECK(bench.run({"attach", "--host", "192.0.2.7", "--device", "RP2350_M33_0"}) == Exit::failed
            && bench.erred("nothing answers on the target's debug port"),
          "a target that does not answer: exit 1, the probe was there");
    bench.probe.attachFails.reset();
    CHECK(bench.run({"attach", "--host", "192.0.2.7", "--device", "ATSAMD21G18A"}) == Exit::failed
            && bench.erred("knows no chip"),
          "a chip no probe knows: exit 1");
}

void attach() {
    Bench bench;
    CHECK(
      bench.run({"attach", "--host", "192.0.2.7", "--device", "RP2350_M33_1", "--speed", "4000"})
        == Exit::done,
      "attach: done");
    CHECK(bench.probe.clients == std::vector<std::string>{"uc_log_probe_tool"}
            && bench.probe.lastAttach.chip == Chip::rp2350 && bench.probe.lastAttach.core == 1
            && bench.probe.lastAttach.speedCap == 4000 * mp_units::si::kilo<mp_units::si::hertz>,
          "the chip and core of the device name, the speed as the cap");
    CHECK(bench.said.size() == 2
            && bench.said[0]
                 == "Kvasir probe 00C0FFEE (fake build): DPIDR 0x4c013477, CPUID 0x411fd210, SWCLK "
                    "4000 kHz"
            && bench.said[1] == "the core runs",
          "the probe, the target's ids and clock, and that the core runs");
    CHECK(bench.probe.resets == 0 && bench.probe.wordWrites.empty() && !bench.probe.halted
            && bench.probe.flashBegins == 0,
          "nothing on the target changed");
    bench.probe.halted = true;
    CHECK(bench.run({"attach", "--host", "192.0.2.7", "--device", "RP2350_M33_0"}) == Exit::done
            && bench.said.back() == "the core is halted" && bench.probe.halted,
          "a halted core: said, and left halted");
}

void haltAndGo() {
    Bench bench;
    CHECK(bench.run({"halt", "--host", "192.0.2.7", "--device", "RP2350_M33_0"}) == Exit::done
            && bench.probe.halted,
          "halt: done, and the core is halted behind the program's end");
    CHECKF(bench.said.back()
             == fmt::format("the core is halted at {:#010x}", bench.probe.registers[15]),
           "where: said (%s)",
           bench.said.back().c_str());
    CHECK(bench.probe.resets == 0 && bench.probe.wordWrites.empty(), "nothing else changed");
    CHECK(bench.run({"go", "--host", "192.0.2.7", "--device", "RP2350_M33_0"}) == Exit::done
            && !bench.probe.halted && bench.said.back() == "the core runs"
            && bench.probe.resets == 0,
          "go: it runs on, no reset");
}

void resets() {
    Bench bench;
    CHECK(bench.run({"reset",
                     "--host",
                     "192.0.2.7",
                     "--device",
                     "RP2350_M33_0",
                     "--pre_reset_command",
                     "w4 0x400D8000 0x80000000"})
            == Exit::done,
          "reset: done");
    CHECK(bench.probe.resets == 1 && bench.probe.lastReset.kind == ResetKind::system
            && !bench.probe.lastReset.haltAtVector && !bench.probe.halted,
          "one reset by SYSRESETREQ, and the core runs");
    CHECK(bench.probe.lastReset.before.size() == 1
            && bench.probe.lastReset.before[0].address == 0x400D'8000
            && bench.probe.lastReset.before[0].value == 0x8000'0000,
          "the pre-reset write goes with it");
    CHECK(bench.saidAny("target reset"), "said");

    CHECK(bench.run({"reset", "--host", "192.0.2.7", "--device", "RP2350_M33_0", "--line"})
              == Exit::done
            && bench.probe.resets == 2 && bench.probe.lastReset.kind == ResetKind::line
            && !bench.probe.halted,
          "--line: one pulse of the reset line, the core runs");
    CHECK(bench.saidAny("through its reset line"), "said");
    CHECK(bench.probe.lastReset.low == std::chrono::milliseconds{20},
          "the line held 20 ms by default");

    // the target held in reset by the line for as long as the probe allows it (its Service's lineLowMax): a power
    // state the probe makes by itself, met by a printer that attaches in it
    CHECK(bench.run(
            {"reset", "--host", "192.0.2.7", "--device", "RP2350_M33_0", "--line", "--low", "1000"})
              == Exit::done
            && bench.probe.resets == 3 && bench.probe.lastReset.kind == ResetKind::line
            && bench.probe.lastReset.low == std::chrono::milliseconds{1000},
          "--low: how long the line is held");

    // the two over the debug wires: for a target whose line is not wired, and for an image that breaks the chip
    auto const attachesBefore = bench.probe.attaches;
    CHECK(bench.run({"reset", "--host", "192.0.2.7", "--device", "RP2350_M33_0", "--debug_reset"})
              == Exit::done
            && bench.probe.resets == 4 && bench.probe.lastReset.kind == ResetKind::debug
            && !bench.probe.halted && bench.saidAny("over the debug wires"),
          "--debug_reset: the whole chip, over the two debug wires");
    CHECK(bench.run({"reset", "--host", "192.0.2.7", "--device", "RP2350_M33_0", "--rescue"})
              == Exit::done
            && bench.probe.resets == 5 && bench.probe.lastReset.kind == ResetKind::rescue
            && bench.probe.halted && bench.saidAny("into its boot ROM"),
          "--rescue: the chip stays in its boot ROM");
    CHECK(bench.probe.attaches == attachesBefore, "neither attaches the target");
    bench.probe.lineWired = false;
    CHECK(bench.run({"reset", "--host", "192.0.2.7", "--device", "RP2350_M33_0", "--line"})
              == Exit::failed
            && bench.erred("no reset"),
          "--line on a line that is not wired: failed, and why");

    bench.probe.refuseNext.reset();
    bench.probe.gone        = true;
    auto const resetsBefore = bench.probe.resets;
    CHECK(bench.run({"reset", "--host", "192.0.2.7", "--device", "RP2350_M33_0"}) == Exit::noProbe
            && bench.probe.resets == resetsBefore,
          "no probe: exit 3, nothing reset");
}

void flash() {
    Bench         bench;
    HexFile const image{
      "probe_tool_flash",
      {HexPiece{.address = flashAt + 0x10, .data = countingBytes(16, 1)},
        HexPiece{.address = flashAt + 0x2FF0, .data = countingBytes(32, 0x40)}}
    };
    auto const flashOf = [&](std::uint32_t address, std::size_t n) {
        return std::span<std::byte const>{bench.probe.regions.at(flashAt)}.subspan(address
                                                                                     - flashAt,
                                                                                   n);
    };
    auto const holdsImage = [&] {
        return std::ranges::equal(flashOf(flashAt + 0x10, 16), countingBytes(16, 1))
            && std::ranges::equal(flashOf(flashAt + 0x2FF0, 32), countingBytes(32, 0x40));
    };
    auto const flashIt = [&] {
        return bench.run({"flash",
                          "--host",
                          "192.0.2.7",
                          "--device",
                          "RP2350_M33_0",
                          "--hex_file",
                          image.path(),
                          "--pre_reset_command",
                          "w4 0x400D8000 0x80000000"});
    };

    CHECK(flashIt() == Exit::done, "flash: done");
    CHECK(holdsImage(), "the flash holds the image");
    CHECK(bench.probe.flashBegins == 1 && bench.probe.flashEnds == 1
            && bench.probe.flashProgrammed == 3,
          "one flashing, begun and ended, the three sectors the image touches");
    CHECK(bench.probe.resets == 4 && !bench.probe.lastReset.haltAtVector && !bench.probe.halted,
          "a reset before it, the probe's at its FlashEnd, the one behind it halted at the vector, "
          "and a last "
          "one: the image runs");
    CHECK(bench.probe.lastReset.before.size() == 1, "each with the pre-reset write");
    CHECK(bench.saidAny(": 3 of 3 sectors programmed") && bench.saidAny("the image runs")
            && bench.errors.empty(),
          "said, with the probe's counts");

    // a sector that arrives corrupt twice: the download is tried again (the flash wiped first: an unchanged image
    // sends no sector)
    auto const wipe = [&] { std::ranges::fill(bench.probe.regions.at(flashAt), std::byte{0xFF}); };
    wipe();
    bench.probe.flashRefusals.push_back(
      FakeProbe::FlashRefusal{.sector = flashAt + 0x2000, .stage = FlashStage::staged, .times = 2});
    auto const begin = Clock::now();
    CHECK(flashIt() == Exit::done && holdsImage(),
          "a download that fails once: done by the second");
    CHECK(bench.probe.flashBegins == 3 && bench.erred("download attempt 1 of 3 failed")
            && bench.erred("0x10002000"),
          "the first try's failure is said, with the sector");
    CHECK(Clock::now() - begin >= tool::retryBootTime && !bench.probe.halted,
          "the chip booted once between the two, and the image runs at the end");

    // the connection cut in the middle of one: the next try is a new connection
    wipe();
    bench.probe.cutAtFlashData = flashAt;
    auto const clients         = bench.probe.clients.size();
    CHECK(flashIt() == Exit::done && holdsImage(),
          "a connection that fails in a download: done by the second, on a new connection");
    CHECK(bench.probe.clients.size() == clients + 2, "two connections");

    // an image no try can write: three tries, exit 1
    HexFile const below{"probe_tool_below",
                        {HexPiece{.address = flashAt - 0x100, .data = countingBytes(16, 1)}}};
    auto const    begins = bench.probe.flashBegins;
    CHECK(
      bench.run(
        {"flash", "--host", "192.0.2.7", "--device", "RP2350_M33_0", "--hex_file", below.path()})
        == Exit::failed,
      "an image below the flash: exit 1");
    CHECK(bench.probe.flashBegins == begins + 3 && bench.erred("download attempt 2 of 3 failed")
            && !bench.probe.flashing() && !bench.probe.halted,
          "after three tries, the target left running");
    CHECK(bench.run({"flash",
                     "--host",
                     "192.0.2.7",
                     "--device",
                     "RP2350_M33_0",
                     "--hex_file",
                     "/nowhere/none.hex"})
              == Exit::failed
            && bench.erred("cannot open"),
          "no image file: exit 1, and why");
}

void verify() {
    Bench         bench;
    HexFile const image{
      "probe_tool_verify",
      {HexPiece{.address = flashAt + 0x10, .data = countingBytes(16, 1)},
        HexPiece{.address = flashAt + 0x2FF0, .data = countingBytes(32, 0x40)}}
    };
    auto&      chip     = bench.probe.regions.at(flashAt);
    auto const verifyIt = [&] {
        return bench.run({"verify",
                          "--host",
                          "192.0.2.7",
                          "--device",
                          "RP2350_M33_0",
                          "--hex_file",
                          image.path()});
    };
    auto const blank = chip;
    CHECK(verifyIt() == Exit::failed
            && bench.erred("3 of its 3 sectors differ, between 0x10000000 and 0x10004000"),
          "a blank flash: exit 1, how much differs and where");
    CHECK(chip == blank && bench.probe.flashWrites.empty() && bench.probe.flashVerifies.empty(),
          "nothing written - and no FlashVerify: the end of the planning would erase what differs");
    CHECK(bench.probe.flashEnds == 1 && !bench.probe.flashing() && !bench.probe.halted,
          "the flashing ended, the target runs");

    std::ranges::copy(countingBytes(16, 1), chip.begin() + 0x10);
    std::ranges::copy(countingBytes(32, 0x40), chip.begin() + 0x2FF0);
    auto const holds = chip;
    bench.probe.flashVerifies.clear();
    CHECK(verifyIt() == Exit::done && bench.saidAny("the flash holds"),
          "a flash that holds the image: exit 0");
    CHECK(bench.probe.flashVerifies.size() == 2 && bench.probe.flashVerifies[0].present == 0b1100
            && bench.probe.flashVerifies[1].present == 0b0001,
          "by the target's SHA-256 of every sector, the image's first one last");
    CHECK(chip == holds && bench.probe.flashProgrammed == 0 && !bench.probe.halted,
          "nothing written, the target runs");

    // one byte beside the image's in a sector it touches: that sector differs
    chip[0x2100] = std::byte{0x00};
    CHECK(verifyIt() == Exit::failed
            && bench.erred(": 1 of its 3 sectors differ, between 0x10002000 and 0x10003000"),
          "a byte the file does not cover, in a sector it touches: that sector differs");
    chip[0x2100] = std::byte{0xFF};

    // a CRC-32 that matches and a content that does not: the SHA-256 finds it, and nothing is erased for it
    bench.probe.flashCrcCollides = flashAt + 0x2000;
    chip[0x2FF0]                 = std::byte{0x00};
    auto const collides          = chip;
    CHECK(verifyIt() == Exit::failed && bench.erred("sectors differ") && chip == collides
            && bench.probe.flashProgrammed == 0,
          "a sector only the SHA-256 tells apart: exit 1, nothing written");
    bench.probe.flashCrcCollides.reset();

    // the flash holds the image, and the probe refuses the question: that is no difference
    chip                            = holds;
    bench.probe.flashVerifyBusyMore = 1;
    CHECK(verifyIt() == Exit::failed && bench.erred("the probe cannot do this right now")
            && !bench.erred("differ") && !bench.probe.flashing() && !bench.probe.halted,
          "a FlashVerify refused for another reason: exit 1 with that reason, the target runs");
    CHECK(verifyIt() == Exit::done, "asked again: the flash holds it");

    HexFile const beyond{"probe_tool_verify_beyond",
                         {HexPiece{.address = flashAt + flashBytes, .data = countingBytes(16, 1)}}};
    CHECK(
      bench.run(
        {"verify", "--host", "192.0.2.7", "--device", "RP2350_M33_0", "--hex_file", beyond.path()})
          == Exit::failed
        && bench.erred("beyond the flash's 65536 bytes") && !bench.probe.flashing()
        && !bench.probe.halted,
      "an image beyond the flash: exit 1, why, and the target runs");
    auto const begins = bench.probe.flashBegins;
    CHECK(bench.run({"verify",
                     "--host",
                     "192.0.2.7",
                     "--device",
                     "RP2350_M33_0",
                     "--hex_file",
                     "/nowhere/none.hex"})
              == Exit::failed
            && bench.erred("cannot open") && bench.probe.flashBegins == begins,
          "no file: exit 1, no flashing begun");
}

void erase() {
    Bench      bench;
    auto&      chip  = bench.probe.regions.at(flashAt);
    auto const fresh = [&] { std::ranges::fill(chip, std::byte{0x5A}); };
    auto const blank = [&](std::size_t from, std::size_t to) {
        return std::ranges::all_of(std::span{chip}.subspan(from, to - from),
                                   [](std::byte b) { return b == std::byte{0xFF}; });
    };
    auto const untouched
      = [&] { return std::ranges::all_of(chip, [](std::byte b) { return b == std::byte{0x5A}; }); };
    auto const eraseIt = [&](std::initializer_list<std::string_view> what) {
        std::vector<std::string> args{"erase", "--host", "192.0.2.7", "--device", "RP2350_M33_0"};
        args.insert(args.end(), what.begin(), what.end());
        return bench.runAll(args);
    };
    fresh();
    CHECK(eraseIt({"0x10002000", "0x3000"}) == Exit::done, "erase of a range: done");
    CHECK(blank(0x2000, 0x5000)
            && std::ranges::count(chip, std::byte{0x5A})
                 == static_cast<std::ptrdiff_t>(flashBytes - 0x3000),
          "the range is blank, every other byte as it was");
    CHECK(bench.saidAny("blank from 0x10002000 to 0x10005000: 3 of 3 sectors erased")
            && bench.errors.empty(),
          "said, with what was erased");
    CHECK(bench.probe.flashEnds == 1 && !bench.probe.flashing() && !bench.probe.halted
            && !bench.probe.lastReset.haltAtVector,
          "one flashing, and a reset behind it: the target runs");
    CHECK(eraseIt({"0x10002000", "0x3000"}) == Exit::done && bench.saidAny("0 of 3 sectors erased"),
          "again: blank already, no sector erased");

    fresh();
    for(auto const& [what, why] :
        std::initializer_list<std::pair<std::initializer_list<std::string_view>, std::string_view>>{
          {{"0x10002010", "0x1000"},
           "is not whole sectors of 4096 bytes - the sectors it touches are 0x10002000 0x2000"},
          {   {"0x10002000", "100"},
           "is not whole sectors of 4096 bytes - the sectors it touches are 0x10002000 0x1000"},
          {{"0x1000F000", "0x2000"},                          "beyond the flash's 65536 bytes"},
          {{"0x0FFFF000", "0x1000"},                                "below the target's flash"}
    })
    {
        CHECKF(eraseIt(what) == Exit::failed
                 && bench.erred("nothing erased, the target started again: ") && bench.erred(why)
                 && untouched() && !bench.probe.flashing() && !bench.probe.halted,
               "a range that is not the flash's (%.*s): exit 1, nothing erased, the target runs",
               static_cast<int>(why.size()),
               why.data());
    }

    // the whole flash: of a size the probe knows, not of one it only proved a part of
    bench.probe.flashSizeFrom = FlashSizeFrom::proven;
    CHECK(eraseIt({"--all"}) == Exit::failed && bench.erred("ef 40 16 is not known: name the range")
            && untouched(),
          "--all on a part of unknown size: refused, with the part's id");
    bench.probe.flashSizeFrom = FlashSizeFrom::row;
    CHECK(eraseIt({"--all"}) == Exit::done && blank(0, flashBytes)
            && bench.saidAny("0x10000000 to 0x10010000: 16 of 16 sectors erased"),
          "--all: every sector of the flash");
}

void dump() {
    Bench bench;
    bench.probe.addRegion(0x1C00'0000, flashBytes);
    auto& chip = bench.probe.regions.at(0x1C00'0000);
    std::ranges::copy(countingBytes(40, 0x10), chip.begin() + 0xFFF0 - 0x20);
    std::ranges::copy(countingBytes(40, 0x80), bench.probe.regions.at(ram).begin() + 0x40);
    TextFile const bin{"dump.bin", "what stood in the file before"};
    TextFile const hex{"dump.hex", ""};
    auto const     dumpIt = [&](std::string_view address, std::string const& file) {
        return bench.run(
          {"dump", "--host", "192.0.2.7", "--device", "RP2350_M33_0", address, "40", file});
    };
    auto const contents = [](std::string const& path) {
        std::ifstream in{path, std::ios::binary};
        return std::string{std::istreambuf_iterator<char>{in}, {}};
    };
    auto const textOf = [](std::vector<std::byte> const& bytes) {
        std::string text;
        for(auto const b : bytes) { text += std::to_integer<char>(b); }
        return text;
    };
    CHECK(dumpIt("0x20000040", bin.path()) == Exit::done
            && contents(bin.path()) == textOf(countingBytes(40, 0x80)),
          "RAM into a .bin: its bytes, nothing left of the file before");
    CHECK(bench.saidAny("40 bytes from 0x20000040 written to "), "said");
    CHECK(!bench.probe.halted && bench.probe.resets == 0 && bench.probe.flashBegins == 0,
          "the target runs on");

    // flash: where the image that runs is translated to is not where a flashing writes it
    CHECK(dumpIt("0x1000FFD0", hex.path()) == Exit::done, "flash into a .hex: done");
    std::ifstream in{hex.path()};
    auto const    image = uc_log::printer::parseIntelHex(in);
    CHECK(image && image->size() == 1 && image->front().address == 0x1000'FFD0
            && image->front().data == countingBytes(40, 0x10),
          "read past the address translation, and named by the address a flashing writes it to");

    // over a 64 KiB border: a hex file begins a new extended address there
    bench.probe.addRegion(0x3000'0000, 0x2'0000);
    std::ranges::copy(countingBytes(40, 0x33),
                      bench.probe.regions.at(0x3000'0000).begin() + 0xFFF8);
    CHECK(dumpIt("0x3000FFF8", hex.path()) == Exit::done, "over a 64 KiB border: done");
    std::ifstream again{hex.path()};
    auto const    over = uc_log::printer::parseIntelHex(again);
    CHECK(over && over->size() == 1 && over->front().address == 0x3000'FFF8
            && over->front().data == countingBytes(40, 0x33),
          "the same bytes read back from the file");

    auto const before = contents(bin.path());
    CHECK(dumpIt("0x50000000", bin.path()) == Exit::failed && !bench.errors.empty()
            && contents(bin.path()) == before,
          "memory the target refuses: exit 1, the file as it was");
    CHECK(dumpIt("0x20000040", "/nowhere/none.bin") == Exit::failed && bench.erred("cannot write"),
          "a file that cannot be written: exit 1, and why");
}

void ramImage() {
    Bench                   bench;
    constexpr std::uint32_t table = ram + 0x100;
    std::vector<std::byte>  vectors;
    uc_log::printer::appendLe32(vectors, 0x2000'7F00);
    uc_log::printer::appendLe32(vectors, ram + 0x201);
    HexFile const image{
      "probe_tool_ram",
      {HexPiece{.address = table, .data = vectors},
        HexPiece{.address = ram + 0x1000, .data = countingBytes(5000, 0x11)}}
    };
    TextFile const map{"ram.map",
                       "20000100 20000100        0     1         _LINKER_vectors_start_ = .\n"};
    auto const     started = [&] {
        return bench.probe.word(table) == 0x2000'7F00 && bench.probe.registers[15] == ram + 0x200
            && bench.probe.registers[17] == 0x2000'7F00 && !bench.probe.halted;
    };
    CHECK(bench.run({"flash",
                     "--host",
                     "192.0.2.7",
                     "--device",
                     "RP2350_M33_0",
                     "--ram_image",
                     "--hex_file",
                     image.path(),
                     "--map_file",
                     map.path()})
              == Exit::done
            && started(),
          "flash of a RAM image: loaded, its vector table's stack and entry set, started");
    CHECK(bench.probe.flashBegins == 0 && bench.probe.resets == 1
            && bench.probe.lastReset.haltAtVector,
          "no flash touched, one reset - before the load: one behind it would boot the flash");
    CHECK(bench.saidAny("RAM image started: VTOR 0x20000100"), "said");

    bench.probe.registers[15] = 0;
    CHECK(
      bench.run({"reset",
                 "--host",
                 "192.0.2.7",
                 "--device",
                 "RP2350_M33_0",
                 "--ram_image",
                 "--hex_file",
                 image.path(),
                 "--map_file",
                 map.path(),
                 "--line"})
          == Exit::done
        && started() && bench.probe.lastReset.kind == ResetKind::line,
      "a reset of a RAM image loads it again and starts it; --line: reset through the line first");

    TextFile const empty{"none.map", "nothing\n"};
    auto const     resets = bench.probe.resets;
    CHECK(bench.run({"flash",
                     "--host",
                     "192.0.2.7",
                     "--device",
                     "RP2350_M33_0",
                     "--ram_image",
                     "--hex_file",
                     image.path(),
                     "--map_file",
                     empty.path()})
              == Exit::failed
            && bench.erred("_LINKER_vectors_start_") && bench.probe.resets == resets,
          "a map without the vector table: exit 1 before the probe is asked anything");
}

void memory() {
    Bench bench;
    for(std::uint32_t i = 0; i != 20; ++i) {
        bench.probe.regions.at(ram)[0x40 + i] = static_cast<std::byte>(0xA0 + i);
    }
    CHECK(bench.run({"read", "--host", "192.0.2.7", "--device", "RP2350_M33_0", "0x20000040", "20"})
            == Exit::done,
          "read: done");
    CHECK(bench.said.size() == 3
            && bench.said[1] == "0x20000040: a0 a1 a2 a3 a4 a5 a6 a7 a8 a9 aa ab ac ad ae af"
            && bench.said[2] == "0x20000050: b0 b1 b2 b3",
          "behind the probe's line: the bytes, sixteen a line with their address");
    CHECK(bench.run({"write",
                     "--host",
                     "192.0.2.7",
                     "--device",
                     "RP2350_M33_0",
                     "0x20000100",
                     "0x11223344",
                     "7"})
              == Exit::done
            && bench.probe.word(ram + 0x100) == 0x1122'3344 && bench.probe.word(ram + 0x104) == 7,
          "write: the words, one behind the other");
    CHECK(bench.said.back() == "2 words written from 0x20000100", "said");
    CHECK(bench.run({"read", "--host", "192.0.2.7", "--device", "RP2350_M33_0", "0x50000000", "4"})
              == Exit::failed
            && !bench.errors.empty(),
          "memory the target refuses: exit 1");
}

void list() {
    Bench bench;
    CHECK(bench.run({"list"}) == Exit::done
            && bench.said
                 == std::vector<std::string>{"no Kvasir probe answered on the network, none "
                                             "on USB"},
          "nothing there: said, and done");
    CHECK(bench.reached.asked.size() == 1 && bench.reached.asked[0].address == "239.255.13.37"
            && bench.reached.asked[0].port == 7331,
          "one question, to slook's group");

    bench.reached.answering = {found("192.0.2.21", 0x5100'0001, "probe-a"),
                               found("192.0.2.22", 0x5100'0002, "probe-b", 0x1234)};
    bench.reached.onUsb     = {
      UsbProbeInfo{.serial = 0x00C0'FFEE, .product = "Kvasir Probe", .where = "bus 3 port 1.4"}
    };
    bench.reached.asked.clear();
    CHECK(bench.run({"list", "--ask", "192.0.2.40", "--ask", "192.0.2.41:4102"}) == Exit::done,
          "list: done");
    CHECK(bench.reached.asked.size() == 3 && bench.reached.asked[1].address == "192.0.2.40"
            && bench.reached.asked[1].port == 7331 && bench.reached.asked[2].address == "192.0.2.41"
            && bench.reached.asked[2].port == 4102,
          "--ask: those addresses are asked too, on slook's port or the one given");
    CHECK(bench.said.size() == 3
            && bench.said[0]
                 == "net 51000001 probe-a at 192.0.2.21 (control 15373, stream 15374): 1 session, fake "
                    "build"
            && bench.said[1]
                 == "net 51000002 probe-b at 192.0.2.22 (control 15373, stream 15374): 1 session, fake "
                    "build - another version of the probe protocol than this program's"
            && bench.said[2] == "usb 00C0FFEE Kvasir Probe at bus 3 port 1.4",
          "the probes that answered, one of another protocol said so, and the one on USB");
    CHECK(bench.probe.clients.empty(), "none of them connected to");

    CHECK(
      bench.run({"list", "--json"}) == Exit::done && bench.said.size() == 1
        && bench.said[0]
             == R"({"probes":[{"on":"net","serial":"51000001","name":"probe-a","address":)"
                R"("192.0.2.21","control_port":15373,"stream_port":15374,"page_port":80,"sessions":1,"build":)"
                R"("fake build","same_protocol":true},{"on":"net","serial":"51000002","name":)"
                R"("probe-b","address":"192.0.2.22","control_port":15373,"stream_port":15374,)"
                R"("page_port":80,"sessions":1,"build":"fake build","same_protocol":false},{"on":"usb","serial":)"
                R"("00C0FFEE","where":"bus 3 port 1.4","product":"Kvasir Probe"}]})",
      "as JSON: one object with all of them");

    // a probe that says of itself what this program does not know
    bench.reached.answering = {
      FoundProbe{.address = "192.0.2.23", .name = "newer", .controlPort = 15373}
    };
    bench.reached.onUsb.clear();
    CHECK(
      bench.run({"list"}) == Exit::done && bench.said.size() == 1
        && bench.said[0].starts_with("net newer at 192.0.2.23 (control 15373) - another version"),
      "listed, where it is, and why no more is said");
    CHECK(bench.run({"list", "--json"}) == Exit::done && bench.said.size() == 1
            && bench.said[0].contains(R"("serial":"","name":"newer","address":"192.0.2.23")")
            && bench.said[0].contains(R"("same_protocol":false)"),
          "as JSON: no serial number, another protocol");
}

}   // namespace

int main(int    argc,
         char** argv) {
    uc_log::printer::VirtualTime const virtualTime;
    return uc_log::test::run(argc,
                             argv,
                             {
                               {"commandLine", commandLine},
                               {   "argsFile",    argsFile},
                               {     "status",      status},
                               {    "noProbe",     noProbe},
                               {     "attach",      attach},
                               {  "haltAndGo",   haltAndGo},
                               {     "resets",      resets},
                               {      "flash",       flash},
                               {     "verify",      verify},
                               {      "erase",       erase},
                               {       "dump",        dump},
                               {   "ramImage",    ramImage},
                               {     "memory",      memory},
                               {       "list",        list},
    });
}
